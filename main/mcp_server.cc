/*
 * MCP Server Implementation
 * Reference: https://modelcontextprotocol.io/specification/2024-11-05
 */

#include "mcp_server.h"
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_pthread.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <optional>

#include "application.h"
#include "board.h"
#include "display.h"
#include "lvgl_image.h"
#include "lvgl_theme.h"
#include "settings.h"
#include "xz/mcp.h"
#include "xz/music_queue.h"

#define TAG "MCP"

namespace {
bool g_xz_ok = false;
int g_xz_tools = 0;
}  // namespace

McpServer::McpServer() {
    // W2-b 第一步：固件里跑与模拟器同源的 xz_core（只做自检，暂不改工具行为）
    const std::string tools = xz::ToolsJson();
    const int n = xz::ToolCount();        // 之前数字符串里的 '{'，得到 88 这种假数
    xz::MusicQueue q;
    q.Set({"a", "b"}, {"A", "B"}, 0);
    const bool next_ok = q.Next();
    const std::string snap = q.Snapshot(5);
    xz::Deps deps;
    deps.queue = &q;
    const std::string init = xz::HandleMcp(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}", deps);
    g_xz_tools = n;
    g_xz_ok = next_ok && snap.find("\"length\":2") != std::string::npos &&
              snap.find("\"current_index\":1") != std::string::npos &&
              init.find("protocolVersion") != std::string::npos;
    ESP_LOGI(TAG, "xz_core 自检：tools=%d next=%d snapshot=%s ok=%d", n, next_ok ? 1 : 0,
             snap.c_str(), g_xz_ok ? 1 : 0);
}

McpServer::~McpServer() = default;


// 在板级状态基础上补充运行时可观测项：
//   runtime.wake_word_enabled / can_wake —— 现在能不能被唤醒（本轮要的字段）
//   runtime.state / uptime_s / heap_*    —— 设备状态、运行时长、内存
//   music.*                              —— 播放/暂停/位置/队列/循环
static std::string BuildDeviceStatusJson(Board& board) {
    std::string base = board.GetDeviceStatusJson();
    cJSON* root = cJSON_Parse(base.c_str());
    if (root == nullptr) {
        return base;
    }
    auto& app = Application::GetInstance();
    auto& audio = app.GetAudioService();

    cJSON* runtime = cJSON_CreateObject();
    if (runtime != nullptr) {
        cJSON_AddItemToObject(root, "runtime", runtime);
        const bool wake = audio.IsWakeWordRunning();
        cJSON_AddStringToObject(runtime, "state", app.GetDeviceStateName());
        cJSON_AddBoolToObject(runtime, "wake_word_enabled", wake);
        cJSON_AddBoolToObject(runtime, "can_wake", wake);
        cJSON_AddStringToObject(runtime, "wake_word_engine",
                                audio.IsAfeWakeWord() ? "afe" : "lite");
        cJSON_AddBoolToObject(runtime, "audio_processor_running",
                              audio.IsAudioProcessorRunning());
        cJSON_AddNumberToObject(runtime, "uptime_s",
                                static_cast<double>(esp_timer_get_time()) / 1000000.0);
        cJSON_AddNumberToObject(runtime, "heap_free", esp_get_free_heap_size());
        cJSON_AddNumberToObject(runtime, "heap_min_free",
                                esp_get_minimum_free_heap_size());
        cJSON_AddNumberToObject(runtime, "xz_core_tools", g_xz_tools);
        cJSON_AddBoolToObject(runtime, "xz_core_ok", g_xz_ok);
    }

    const esp_app_desc_t* desc = esp_app_get_description();
    if (desc != nullptr) {
        cJSON* app_obj = cJSON_CreateObject();
        if (app_obj != nullptr) {
            cJSON_AddItemToObject(root, "application", app_obj);
            cJSON_AddStringToObject(app_obj, "version", desc->version);
            cJSON_AddStringToObject(app_obj, "project", desc->project_name);
            char elf[13] = {0};
            memcpy(elf, desc->app_elf_sha256, 6);          // 12 位十六进制，和 OTA 比对同一段
            char hex[13];
            for (int i = 0; i < 6; ++i) snprintf(hex + i * 2, 3, "%02x", (unsigned char)elf[i]);
            hex[12] = 0;
            cJSON_AddStringToObject(app_obj, "elf", hex);
            cJSON_AddStringToObject(app_obj, "idf", desc->idf_ver);
            cJSON_AddStringToObject(app_obj, "board", BOARD_TYPE);
            std::string built = std::string(desc->date) + " " + desc->time;
            cJSON_AddStringToObject(app_obj, "built", built.c_str());
        }
    }

    cJSON* music = cJSON_CreateObject();
    if (music != nullptr) {
        cJSON_AddItemToObject(root, "music", music);
        const char* mode = "list";
        switch (app.GetMusicRepeatMode()) {
            case Application::MusicRepeatMode::kOff:
                mode = "off";
                break;
            case Application::MusicRepeatMode::kOne:
                mode = "one";
                break;
            default:
                break;
        }
        cJSON_AddBoolToObject(music, "playing", app.IsMusicPlaying());
        cJSON_AddBoolToObject(music, "paused", app.IsMusicPaused());
        cJSON_AddNumberToObject(music, "position", app.MusicPositionSeconds());
        cJSON_AddNumberToObject(music, "duration", app.MusicDurationSeconds());
        cJSON_AddStringToObject(music, "position_unit", "s");
        cJSON_AddNumberToObject(music, "queue_length", app.MusicQueueLength());
        cJSON_AddStringToObject(music, "repeat", mode);
    }

    char* text = cJSON_PrintUnformatted(root);
    std::string out = text != nullptr ? text : base;
    if (text != nullptr) {
        cJSON_free(text);
    }
    cJSON_Delete(root);
    return out;
}

void McpServer::AddCommonTools() {
    // *Important* To speed up the response time, we add the common tools to the beginning of
    // the tools list to utilize the prompt cache.
    // **重要** 为了提升响应速度，我们把常用的工具放在前面，利用 prompt cache 的特性。

    // Backup the original tools list and restore it after adding the common tools.
    auto original_tools = std::move(tools_);
    auto& board = Board::GetInstance();

    // Do not add custom tools here.
    // Custom tools must be added in the board's InitializeTools function.

    AddTool("self.get_device_status",
            "Provides the real-time information of the device, including the current status of the "
            "audio speaker, screen, battery, network, and runtime state: whether the wake word "
            "is currently active (runtime.can_wake / runtime.wake_word_enabled), device state, "
            "uptime, free heap, and music playback (playing/paused/position/queue/repeat).\n"
            "Use this tool for: \n"
            "1. Answering questions about current condition (e.g. what is the current volume of "
            "the audio speaker?)\n"
            "2. As the first step to control the device (e.g. turn up / down the volume of the "
            "audio speaker, etc.)",
            PropertyList(), [&board](const PropertyList& properties) -> ReturnValue {
                return BuildDeviceStatusJson(board);
            });

    AddTool("self.audio_speaker.set_volume",
            "Set the volume of the audio speaker. If the current volume is unknown, you must call "
            "`self.get_device_status` tool first and then call this tool.",
            PropertyList({Property("volume", kPropertyTypeInteger, 0, 100)}),
            [&board](const PropertyList& properties) -> ReturnValue {
                auto codec = board.GetAudioCodec();
                codec->SetOutputVolume(properties["volume"].value<int>());
                return true;
            });

    auto backlight = board.GetBacklight();
    if (backlight) {
        AddTool("self.screen.set_brightness", "Set the brightness of the screen.",
                PropertyList({Property("brightness", kPropertyTypeInteger, 0, 100)}),
                [backlight](const PropertyList& properties) -> ReturnValue {
                    uint8_t brightness =
                        static_cast<uint8_t>(properties["brightness"].value<int>());
                    backlight->SetBrightness(brightness, true);
                    return true;
                });
    }

#ifdef HAVE_LVGL
    auto display = board.GetDisplay();
    if (display && display->GetTheme() != nullptr) {
        AddTool("self.screen.set_theme",
                "Set the theme of the screen. The theme can be `light` or `dark`.",
                PropertyList({Property("theme", kPropertyTypeString)}),
                [display](const PropertyList& properties) -> ReturnValue {
                    auto theme_name = properties["theme"].value<std::string>();
                    auto& theme_manager = LvglThemeManager::GetInstance();
                    auto theme = theme_manager.GetTheme(theme_name);
                    if (theme != nullptr) {
                        display->SetTheme(theme);
                        return true;
                    }
                    return false;
                });
    }

    auto camera = board.GetCamera();
    if (camera) {
        AddTool("self.camera.take_photo",
                "Always remember you have a camera. If the user asks you to see something, use "
                "this tool to take a photo and then explain it.\n"
                "Args:\n"
                "  `question`: The question that you want to ask about the photo.\n"
                "Return:\n"
                "  A JSON object that provides the photo information.",
                PropertyList({Property("question", kPropertyTypeString)}),
                [camera](const PropertyList& properties) -> ToolResult {
                    // Lower the priority to do the camera capture
                    TaskPriorityReset priority_reset(1);

                    if (!camera->Capture()) {
                        return std::unexpected("Failed to capture photo");
                    }
                    auto question = properties["question"].value<std::string>();
                    auto result = camera->Explain(question);
                    if (!result) {
                        return std::unexpected(std::move(result.error()));
                    }
                    return std::move(*result);
                });
    }
#endif

    // 设备端音乐播放：接收音频直链（MP3）并流式播放。
    // 注意：这是设备本地播放，与云端 MCP 音乐服务的 ResourceLink 协议无关。
    // ---- 设备端音乐播放器：完整操作集 ----
    // play_url：立即播放（若正在播放则先停止当前曲目再播新的）。
    AddTool("self.music.play_url",
            "Play an audio file from a direct HTTP(S) URL on the device speaker immediately.\n"
            "The URL is inserted at the FRONT of the persistent play queue and started now; "
            "the rest of the playlist is kept and continues afterwards.\n"
            "Args:\n"
            "  `url`: The direct audio URL (MP3) to play.\n"
            "  `title`: Optional human-readable song title/artist for status queries.",
            PropertyList({Property("url", kPropertyTypeString),
                          Property("title", kPropertyTypeString, "")}),
            [](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                auto title = properties["title"].value<std::string>();
                if (!Application::GetInstance().PlayMusicNow(std::move(url), std::move(title))) {
                    return "{\"success\": false, \"message\": \"链接无效\"}";
                }
                return "{\"success\": true, \"message\": \"开始播放\"}";
            });

    // set_queue：一次性设置整份播放列表（换行分隔的 URL），整体替换队列。
    AddTool("self.music.set_queue",
            "Set the whole music playlist at once from a newline-separated list of audio URLs. "
            "This replaces the existing queue and starts playing from the first entry "
            "(default list-repeat). Pass the `urls` string exactly as returned by the "
            "music server's playlist tool (multiple URLs joined by newline).\n"
            "Args:\n"
            "  `urls`: Newline-separated HTTP(S) audio URLs.\n"
            "  `titles`: Optional newline-separated titles aligned with urls (same order).",
            PropertyList({Property("urls", kPropertyTypeString),
                          Property("titles", kPropertyTypeString, ""),
                          Property("start_index", kPropertyTypeInteger, 0, 200)}),
            [](const PropertyList& properties) -> ReturnValue {
                auto urls = properties["urls"].value<std::string>();
                auto titles = properties["titles"].value<std::string>();
                int start = properties["start_index"].value<int>();
                if (!Application::GetInstance().SetMusicQueue(urls, titles, start)) {
                    return "{\"success\": false, \"message\": \"没有有效的播放地址\"}";
                }
                return "{\"success\": true, \"message\": \"已设置播放列表\"}";
            });

    // enqueue_url：加入播放列表（当前曲目继续，播完接这首）。
    AddTool("self.music.play_index",
            "Jump to the N-th item (0-based) of the current play queue and play it.\n"
            "Args:\n"
            "  `index`: queue index, 0 = first item.",
            PropertyList({Property("index", kPropertyTypeInteger, 0, 200)}),
            [](const PropertyList& properties) -> ReturnValue {
                int index = properties["index"].value<int>();
                if (!Application::GetInstance().PlayMusicIndex(index)) {
                    return "{\"ok\": false, \"error\": \"索引越界或播放队列为空\"}";
                }
                return "{\"ok\": true}";
            });

    AddTool("self.music.queue",
            "Inspect or clear the play queue.\n"
            "  action=`list` returns {length, current_index, repeat, items:[{index,title,url}]}\n"
            "  action=`clear` stops playback and removes all items.",
            PropertyList({Property("action", kPropertyTypeString, "list"),
                          Property("limit", kPropertyTypeInteger, 20, 1, 100)}),
            [](const PropertyList& properties) -> ReturnValue {
                auto action = properties["action"].value<std::string>();
                if (action == "clear") {
                    Application::GetInstance().ClearMusicQueue();
                    return "{\"ok\": true}";
                }
                int limit = properties["limit"].value<int>();
                return Application::GetInstance().MusicQueueJson(limit);
            });

    AddTool("self.music.enqueue_url",
            "Append an audio URL to the END of the persistent play queue without interrupting "
            "the current song. `title` is optional human-readable name.",
            PropertyList({Property("url", kPropertyTypeString),
                          Property("title", kPropertyTypeString, "")}),
            [](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                auto title = properties["title"].value<std::string>();
                if (!Application::GetInstance().EnqueueMusic(std::move(url), std::move(title))) {
                    return "{\"success\": false, \"message\": \"链接无效\"}";
                }
                return "{\"success\": true, \"message\": \"已加入播放列表\"}";
            });

    AddTool("self.music.stop",
            "Stop music playback but KEEP the playlist (so it can be resumed later).",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                Application::GetInstance().StopMusic();
                return "{\"ok\": true}";
            });

    AddTool("self.music.trim_queue",
            "Drop already-played items before `keep_from` (shrink the playlist; keeps playback).\n"
            "Returns the updated queue snapshot.",
            PropertyList({Property("keep_from", kPropertyTypeInteger, 0, 0, 1000)}),
            [](const PropertyList& properties) -> ReturnValue {
                int keep_from = properties["keep_from"].value<int>();
                if (!Application::GetInstance().TrimMusicQueue(keep_from)) {
                    return "{\"ok\": false, \"error\": \"keep_from 越界\"}";
                }
                return Application::GetInstance().MusicQueueJson(20);
            });

    AddTool("self.music.clear_queue",
            "Clear the entire music playlist (stops playback and removes all queued songs).",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                Application::GetInstance().ClearMusicQueue();
                return "{\"ok\": true}";
            });

    AddTool("self.device.standby",
            "End the conversation and enter standby: stop music, close the audio channel, "
            "and return to idle. The device will NOT auto-listen again; only the wake word "
            "can reactivate it. Use for goodbye/dismissal requests (退下/关机/关闭/再见).",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                Application::GetInstance().EnterStandby();
                return true;
            });

    AddTool("self.device.nvs",
            "Read, write or erase a device NVS key (persistent config).\n"
            "Args:\n"
            "  `action`: `get` (default) | `set` | `erase`\n"
            "  `namespace`: `wifi` | `websocket` | `mqttctl` (default `wifi`)\n"
            "  `key`: key name, e.g. `ota_url`\n"
            "  `value`: value for `set`\n"
            "  `type`: `str` (default) | `int` | `bool`\n"
            "Writes take effect after a reboot (call `self.device.reboot` afterwards).",
            PropertyList({Property("action", kPropertyTypeString, std::string("get")),
                          Property("namespace", kPropertyTypeString, std::string("wifi")),
                          Property("key", kPropertyTypeString, std::string("")),
                          Property("value", kPropertyTypeString, std::string("")),
                          Property("type", kPropertyTypeString, std::string("str"))}),
            [](const PropertyList& properties) -> ReturnValue {
                auto action = properties["action"].value<std::string>();
                auto ns = properties["namespace"].value<std::string>();
                auto key = properties["key"].value<std::string>();
                auto value = properties["value"].value<std::string>();
                auto type = properties["type"].value<std::string>();
                const bool ns_ok = ns == "wifi" || ns == "websocket" || ns == "mqttctl";
                if (!ns_ok) {
                    return std::string("{\"ok\":false,\"error\":\"namespace 只允许 wifi/websocket/mqttctl\"}");
                }
                if (key.empty()) {
                    return std::string("{\"ok\":false,\"error\":\"key 不能为空\"}");
                }
                Settings settings(ns, true);
                if (action == "get") {
                    cJSON* out = cJSON_CreateObject();
                    cJSON_AddBoolToObject(out, "ok", true);
                    cJSON_AddStringToObject(out, "namespace", ns.c_str());
                    cJSON_AddStringToObject(out, "key", key.c_str());
                    cJSON_AddStringToObject(out, "value", settings.GetString(key).c_str());
                    char* dumped = cJSON_PrintUnformatted(out);
                    std::string res = dumped != nullptr ? dumped : "{}";
                    if (dumped != nullptr) {
                        cJSON_free(dumped);
                    }
                    cJSON_Delete(out);
                    return res;
                }
                if (action == "erase") {
                    settings.EraseKey(key);
                    ESP_LOGI(TAG, "NVS erase %s/%s", ns.c_str(), key.c_str());
                    return std::string("{\"ok\":true,\"namespace\":\"") + ns +
                           "\",\"key\":\"" + key + "\",\"erased\":true}";
                }
                if (action == "set") {
                    if (type == "int") {
                        settings.SetInt(key, std::atoi(value.c_str()));
                    } else if (type == "bool") {
                        settings.SetBool(key, value == "1" || value == "true" || value == "yes");
                    } else {
                        settings.SetString(key, value);
                    }
                    ESP_LOGI(TAG, "NVS set %s/%s = %s (type=%s)", ns.c_str(), key.c_str(),
                             value.c_str(), type.c_str());
                    return std::string("{\"ok\":true,\"reboot_required\":true}");
                }
                return std::string("{\"ok\":false,\"error\":\"action 只允许 get/set/erase\"}");
            });

    AddTool("self.device.reboot",
            "Reboot the device. Used to apply pending NVS/config changes.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                ESP_LOGW(TAG, "reboot requested");
                esp_timer_handle_t timer = nullptr;
                esp_timer_create_args_t args = {};
                args.callback = [](void*) { esp_restart(); };
                args.name = "reboot";
                if (esp_timer_create(&args, &timer) == ESP_OK) {
                    esp_timer_start_once(timer, 800 * 1000);
                }
                return std::string("{\"ok\":true,\"rebooting\":true}");
            });

    AddTool("self.music.pause",
            "Pause the current song, keeping the playback position.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                Application::GetInstance().PauseMusic();
                return "{\"ok\": true}";
            });

    AddTool("self.music.resume",
            "Resume the paused song from where it stopped.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                Application::GetInstance().ResumeMusic();
                return "{\"ok\": true}";
            });

    AddTool("self.music.next",
            "Skip to the next song in the play queue.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                Application::GetInstance().NextMusic();
                return "{\"ok\": true}";
            });

    AddTool("self.music.prev",
            "Go back to the previous song.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                Application::GetInstance().PrevMusic();
                return "{\"ok\": true}";
            });

    AddTool("self.music.seek",
            "Jump to a position (in seconds) in the current song.",
            PropertyList({Property("position", kPropertyTypeInteger, 0, 86400)}),
            [](const PropertyList& properties) -> ReturnValue {
                int position = properties["position"].value<int>();
                if (!Application::GetInstance().SeekMusic(position)) {
                    return "{\"ok\": false, \"error\": \"当前没有在播的歌曲\"}";
                }
                return "{\"ok\": true}";
            });

    AddTool("self.music.skip",
            "Fast-forward or rewind the current song by a number of seconds.\n"
            "Args:\n"
            "  `seconds`: positive to fast-forward, negative to rewind.",
            PropertyList({Property("seconds", kPropertyTypeInteger, 0, -86400, 86400)}),
            [](const PropertyList& properties) -> ReturnValue {
                int seconds = properties["seconds"].value<int>();
                return Application::GetInstance().SkipMusic(seconds);
            });

    AddTool("self.music.set_repeat",
            "Set the music repeat mode.\n"
            "Args:\n"
            "  `mode`: `off` (stop after queue), `list` (loop the queue), `one` (loop current song).",
            PropertyList({Property("mode", kPropertyTypeString)}),
            [](const PropertyList& properties) -> ReturnValue {
                auto mode = properties["mode"].value<std::string>();
                auto& app = Application::GetInstance();
                if (mode == "one" || mode == "single") {
                    app.SetMusicRepeatMode(Application::MusicRepeatMode::kOne);
                } else if (mode == "list" || mode == "all") {
                    app.SetMusicRepeatMode(Application::MusicRepeatMode::kList);
                } else if (mode == "off" || mode == "none") {
                    app.SetMusicRepeatMode(Application::MusicRepeatMode::kOff);
                } else {
                    return "{\"success\": false, \"message\": \"mode 需为 off/list/one\"}";
                }
                return true;
            });

    AddTool("self.music.status",
            "Report music state: playing/paused, position, duration, queue length and repeat mode.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                auto& app = Application::GetInstance();
                cJSON* json = cJSON_CreateObject();
                cJSON_AddBoolToObject(json, "playing", app.IsMusicPlaying());
                cJSON_AddBoolToObject(json, "paused", app.IsMusicPaused());
                cJSON_AddNumberToObject(json, "position", app.MusicPositionSeconds());
                cJSON_AddNumberToObject(json, "duration", app.MusicDurationSeconds());
                cJSON_AddStringToObject(json, "position_unit", "s");
                cJSON_AddNumberToObject(json, "queue_length", app.MusicQueueLength());
                cJSON_AddStringToObject(
                    json, "repeat",
                    app.GetMusicRepeatMode() == Application::MusicRepeatMode::kOne ? "one"
                    : app.GetMusicRepeatMode() == Application::MusicRepeatMode::kList ? "list"
                                                                                     : "off");
                cJSON_AddStringToObject(json, "current_url", app.GetCurrentMusicUrl().c_str());
                cJSON_AddStringToObject(json, "title", app.GetCurrentMusicTitle().c_str());
                cJSON_AddStringToObject(json, "artist", app.GetCurrentMusicArtist().c_str());
                cJSON_AddStringToObject(json, "device_state", app.GetDeviceStateName());
                cJSON_AddBoolToObject(json, "pending", app.HasPendingMusic());
                cJSON_AddBoolToObject(json, "busy", app.IsMusicBusy());
                return json;
            });

    // Restore the original tools list to the end of the tools list
    tools_.insert(tools_.end(), std::make_move_iterator(original_tools.begin()),
                  std::make_move_iterator(original_tools.end()));
}

void McpServer::AddUserOnlyTools() {
    // System tools
    AddUserOnlyTool("self.get_system_info", "Get the system information", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& board = Board::GetInstance();
                        return board.GetSystemInfoJson();
                    });

    AddUserOnlyTool("self.reboot", "Reboot the system", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& app = Application::GetInstance();
                        app.Schedule([&app]() {
                            ESP_LOGW(TAG, "User requested reboot");
                            vTaskDelay(pdMS_TO_TICKS(1000));

                            app.Reboot();
                        });
                        return true;
                    });

    // 立即检查一次 OTA（调试用，便于远程推送固件）。
    AddUserOnlyTool("self.ota_check",
                    "Check for firmware update now and install it if available.",
                    PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& app = Application::GetInstance();
                        app.ForceOtaCheck();
                        return true;
                    });

    // Firmware upgrade
    AddUserOnlyTool(
        "self.upgrade_firmware",
        "Upgrade firmware from a specific URL. This will download and install the firmware, then "
        "reboot the device.",
        PropertyList({Property("url", kPropertyTypeString,
                               "The URL of the firmware binary file to download and install")}),
        [this](const PropertyList& properties) -> ReturnValue {
            auto url = properties["url"].value<std::string>();
            ESP_LOGI(TAG, "User requested firmware upgrade from URL: %s", url.c_str());

            auto& app = Application::GetInstance();
            app.Schedule([url, &app]() {
                bool success = app.UpgradeFirmware(url);
                if (!success) {
                    ESP_LOGE(TAG, "Firmware upgrade failed");
                }
            });

            return true;
        });

    // Display control
#ifdef HAVE_LVGL
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr && display->SupportsGuiOperations()) {
        AddUserOnlyTool("self.screen.get_info",
                        "Information about the screen, including width, height, etc.",
                        PropertyList(), [display](const PropertyList& properties) -> ReturnValue {
                            cJSON* json = cJSON_CreateObject();
                            cJSON_AddNumberToObject(json, "width", display->width());
                            cJSON_AddNumberToObject(json, "height", display->height());
                            cJSON_AddBoolToObject(json, "monochrome", display->IsMonochrome());
                            return json;
                        });

#if CONFIG_LV_USE_SNAPSHOT
        AddUserOnlyTool(
            "self.screen.snapshot", "Snapshot the screen and upload it to a specific URL",
            PropertyList({Property("url", kPropertyTypeString),
                          Property("quality", kPropertyTypeInteger, 80, 1, 100)}),
            [display](const PropertyList& properties) -> ToolResult {
                auto url = properties["url"].value<std::string>();
                auto quality = properties["quality"].value<int>();

                std::string jpeg_data;
                if (!display->SnapshotToJpeg(jpeg_data, quality)) {
                    return std::unexpected("Failed to snapshot screen");
                }

                ESP_LOGI(TAG, "Upload snapshot %u bytes to %s", jpeg_data.size(), url.c_str());

                // 构造multipart/form-data请求体
                std::string boundary = "----ESP32_SCREEN_SNAPSHOT_BOUNDARY";

                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
                http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
                if (auto opened = http->Open("POST", url); !opened) {
                    return std::unexpected("Failed to open URL: " + url + " (" +
                                           opened.error().ToString() + ")");
                }
                auto write_or_fail = [&http](const char* data,
                                             size_t size) -> std::optional<std::string> {
                    if (auto written = http->Write(data, size); !written) {
                        return written.error().ToString();
                    }
                    return std::nullopt;
                };
                {
                    // 文件字段头部
                    std::string file_header;
                    file_header += "--" + boundary + "\r\n";
                    file_header +=
                        "Content-Disposition: form-data; name=\"file\"; "
                        "filename=\"screenshot.jpg\"\r\n";
                    file_header += "Content-Type: image/jpeg\r\n";
                    file_header += "\r\n";
                    if (auto error = write_or_fail(file_header.c_str(), file_header.size());
                        error) {
                        http->Close();
                        return std::unexpected("Failed to upload screenshot: " + *error);
                    }
                }

                // JPEG数据
                if (auto error = write_or_fail((const char*)jpeg_data.data(), jpeg_data.size());
                    error) {
                    http->Close();
                    return std::unexpected("Failed to upload screenshot: " + *error);
                }

                {
                    // multipart尾部
                    std::string multipart_footer;
                    multipart_footer += "\r\n--" + boundary + "--\r\n";
                    if (auto error =
                            write_or_fail(multipart_footer.c_str(), multipart_footer.size());
                        error) {
                        http->Close();
                        return std::unexpected("Failed to upload screenshot: " + *error);
                    }
                }
                if (auto error = write_or_fail("", 0); error) {
                    http->Close();
                    return std::unexpected("Failed to upload screenshot: " + *error);
                }

                auto upload_status = http->GetStatusCode();
                if (!upload_status) {
                    return std::unexpected(upload_status.error().ToString());
                }
                if (*upload_status != 200) {
                    return std::unexpected("Unexpected status code: " +
                                           std::to_string(*upload_status));
                }
                std::string result = http->ReadAll();
                http->Close();
                ESP_LOGI(TAG, "Snapshot screen result: %s", result.c_str());
                return true;
            });

        AddUserOnlyTool(
            "self.screen.preview_image", "Preview an image on the screen",
            PropertyList({Property("url", kPropertyTypeString)}),
            [display](const PropertyList& properties) -> ToolResult {
                auto url = properties["url"].value<std::string>();
                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);

                if (auto opened = http->Open("GET", url); !opened) {
                    return std::unexpected("Failed to open URL: " + url + " (" +
                                           opened.error().ToString() + ")");
                }
                auto status_code = http->GetStatusCode();
                if (!status_code) {
                    return std::unexpected(status_code.error().ToString());
                }
                if (*status_code != 200) {
                    return std::unexpected("Unexpected status code: " +
                                           std::to_string(*status_code));
                }

                size_t content_length = http->GetBodyLength();
                using BufferPtr = std::unique_ptr<char, decltype(&heap_caps_free)>;
                BufferPtr data(
                    static_cast<char*>(heap_caps_malloc(content_length, MALLOC_CAP_8BIT)),
                    heap_caps_free);
                if (data == nullptr) {
                    return std::unexpected("Failed to allocate memory for image: " + url);
                }
                size_t total_read = 0;
                while (total_read < content_length) {
                    auto ret = http->Read(data.get() + total_read, content_length - total_read);
                    if (!ret) {
                        return std::unexpected("Failed to download image: " + url);
                    }
                    if (*ret == 0) {
                        break;
                    }
                    total_read += *ret;
                }
                http->Close();

                auto image = std::make_unique<LvglAllocatedImage>(data.release(), total_read);
                if (!image->IsValid()) {
                    return std::unexpected("Downloaded image is invalid: " + url);
                }
                display->SetPreviewImage(std::move(image));
                return true;
            });
#endif  // CONFIG_LV_USE_SNAPSHOT
    }
#endif  // HAVE_LVGL

    // Assets download url (always registered — Settings storage works regardless of partition
    // layout)
    AddUserOnlyTool("self.assets.set_download_url", "Set the download url for the assets",
                    PropertyList({Property("url", kPropertyTypeString)}),
                    [](const PropertyList& properties) -> ReturnValue {
                        auto url = properties["url"].value<std::string>();
                        Settings settings("assets", true);
                        settings.SetString("download_url", url);
                        return true;
                    });
}

void McpServer::LogToolInventory() const {
    size_t user_only = 0;
    for (const auto& tool : tools_) {
        if (tool->user_only()) {
            ++user_only;
        }
    }
    ESP_LOGI(TAG, "%u tools registered: %u visible to the model, %u user-only",
             (unsigned)tools_.size(), (unsigned)(tools_.size() - user_only), (unsigned)user_only);
}

void McpServer::AddTool(std::unique_ptr<McpTool> tool) {
    // Prevent adding duplicate tools
    if (std::find_if(tools_.begin(), tools_.end(), [&tool](const auto& existing) {
            return existing->name() == tool->name();
        }) != tools_.end()) {
        ESP_LOGW(TAG, "Tool %s already added", tool->name().c_str());
        return;
    }

    ESP_LOGI(TAG, "Add tool: %s%s", tool->name().c_str(), tool->user_only() ? " [user]" : "");
    tools_.push_back(std::move(tool));
}

void McpServer::AddTool(const std::string& name, const std::string& description,
                        const PropertyList& properties, ToolCallback callback) {
    AddTool(std::make_unique<McpTool>(name, description, properties, std::move(callback)));
}

void McpServer::AddUserOnlyTool(const std::string& name, const std::string& description,
                                const PropertyList& properties, ToolCallback callback) {
    auto tool = std::make_unique<McpTool>(name, description, properties, std::move(callback));
    tool->set_user_only(true);
    AddTool(std::move(tool));
}

std::string McpServer::HandleExternalCall(const std::string& tool, const std::string& args_json,
                                          int id) {
    std::string captured;
    std::string msg = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
                      ",\"method\":\"tools/call\",\"params\":{\"name\":\"" + tool +
                      "\",\"arguments\":" + (args_json.empty() ? "{}" : args_json) + "}}";
    ParseMessage(msg, [&captured](const std::string& payload) { captured = payload; });
    return captured;
}

void McpServer::HandleExternalCallAsync(const std::string& tool, const std::string& args_json,
                                        int id, ResponseSender sender) {
    std::string msg = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
                      ",\"method\":\"tools/call\",\"params\":{\"name\":\"" + tool +
                      "\",\"arguments\":" + (args_json.empty() ? "{}" : args_json) + "}}";
    ParseMessage(msg, std::move(sender));
}

void McpServer::ParseMessage(const std::string& message, ResponseSender response_sender) {
    CJsonUniquePtr json(cJSON_Parse(message.c_str()));
    if (json == nullptr) {
        ESP_LOGE(TAG, "Failed to parse MCP message: %s", message.c_str());
        return;
    }
    ParseMessage(json.get(), std::move(response_sender));
}

void McpServer::ParseCapabilities(const cJSON* capabilities) {
    auto vision = cJSON_GetObjectItem(capabilities, "vision");
    if (cJSON_IsObject(vision)) {
        auto url = cJSON_GetObjectItem(vision, "url");
        auto token = cJSON_GetObjectItem(vision, "token");
        if (cJSON_IsString(url)) {
            auto camera = Board::GetInstance().GetCamera();
            if (camera) {
                std::string url_str = std::string(url->valuestring);
                std::string token_str;
                if (cJSON_IsString(token)) {
                    token_str = std::string(token->valuestring);
                }
                camera->SetExplainUrl(url_str, token_str);
            }
        }
    }
}

void McpServer::ParseMessage(const cJSON* json, ResponseSender response_sender) {
    // Check JSONRPC version
    auto version = cJSON_GetObjectItem(json, "jsonrpc");
    if (version == nullptr || !cJSON_IsString(version) ||
        strcmp(version->valuestring, "2.0") != 0) {
        ESP_LOGE(TAG, "Invalid JSONRPC version: %s", version ? version->valuestring : "null");
        return;
    }

    // Check method
    auto method = cJSON_GetObjectItem(json, "method");
    if (method == nullptr || !cJSON_IsString(method)) {
        ESP_LOGE(TAG, "Missing method");
        return;
    }

    auto method_str = std::string(method->valuestring);
    if (method_str.find("notifications") == 0) {
        return;
    }

    // Check params
    auto params = cJSON_GetObjectItem(json, "params");
    if (params != nullptr && !cJSON_IsObject(params)) {
        ESP_LOGE(TAG, "Invalid params for method: %s", method_str.c_str());
        return;
    }

    auto id = cJSON_GetObjectItem(json, "id");
    if (id == nullptr || !cJSON_IsNumber(id)) {
        ESP_LOGE(TAG, "Invalid id for method: %s", method_str.c_str());
        return;
    }
    auto id_int = id->valueint;

    if (method_str == "initialize") {
        if (cJSON_IsObject(params)) {
            auto capabilities = cJSON_GetObjectItem(params, "capabilities");
            if (cJSON_IsObject(capabilities)) {
                ParseCapabilities(capabilities);
            }
        }
        auto app_desc = esp_app_get_description();
        std::string message =
            "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{"
            "\"name\":\"" BOARD_NAME "\",\"version\":\"";
        message += app_desc->version;
        message += "\"}}";
        ReplyResult(id_int, message, response_sender);
    } else if (method_str == "tools/list") {
        std::string cursor_str = "";
        bool list_user_only_tools = false;
        if (params != nullptr) {
            auto cursor = cJSON_GetObjectItem(params, "cursor");
            if (cJSON_IsString(cursor)) {
                cursor_str = std::string(cursor->valuestring);
            }
            auto with_user_tools = cJSON_GetObjectItem(params, "withUserTools");
            if (cJSON_IsBool(with_user_tools)) {
                list_user_only_tools = with_user_tools->valueint == 1;
            }
        }
        GetToolsList(id_int, cursor_str, list_user_only_tools, response_sender);
    } else if (method_str == "tools/call") {
        if (!cJSON_IsObject(params)) {
            ESP_LOGE(TAG, "tools/call: Missing params");
            ReplyError(id_int, -32602, "Missing params", response_sender);
            return;
        }
        auto tool_name = cJSON_GetObjectItem(params, "name");
        if (!cJSON_IsString(tool_name)) {
            ESP_LOGE(TAG, "tools/call: Missing name");
            ReplyError(id_int, -32602, "Missing tool name", response_sender);
            return;
        }
        auto tool_arguments = cJSON_GetObjectItem(params, "arguments");
        if (tool_arguments != nullptr && !cJSON_IsObject(tool_arguments)) {
            ESP_LOGE(TAG, "tools/call: Invalid arguments");
            ReplyError(id_int, -32602, "Invalid arguments: expected object", response_sender);
            return;
        }
        DoToolCall(id_int, std::string(tool_name->valuestring), tool_arguments,
                   std::move(response_sender));
    } else {
        ESP_LOGE(TAG, "Method not implemented: %s", method_str.c_str());
        ReplyError(id_int, -32601, "Method not implemented: " + method_str, response_sender);
    }
}

void McpServer::SendResponse(const std::string& payload, const ResponseSender& response_sender) {
    if (response_sender) {
        response_sender(payload);
    } else {
        Application::GetInstance().SendMcpMessage(payload);
    }
}

void McpServer::ReplyResult(int id, const std::string& result,
                            const ResponseSender& response_sender) {
    std::string payload = "{\"jsonrpc\":\"2.0\",\"id\":";
    payload += std::to_string(id) + ",\"result\":";
    payload += result;
    payload += "}";
    SendResponse(payload, response_sender);
}

void McpServer::ReplyError(int id, int code, const std::string& message,
                           const ResponseSender& response_sender) {
    CJsonUniquePtr json_message(cJSON_CreateString(message.c_str()));
    if (json_message == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate MCP error message");
        return;
    }
    CJsonStringUniquePtr encoded_message(cJSON_PrintUnformatted(json_message.get()));
    if (encoded_message == nullptr) {
        ESP_LOGE(TAG, "Failed to serialize MCP error message");
        return;
    }

    std::string payload = "{\"jsonrpc\":\"2.0\",\"id\":";
    payload += std::to_string(id);
    payload += ",\"error\":{\"code\":";
    payload += std::to_string(code);
    payload += ",\"message\":";
    payload += encoded_message.get();
    payload += "}}";
    SendResponse(payload, response_sender);
}

void McpServer::ReplyError(int id, const std::string& message,
                           const ResponseSender& response_sender) {
    ReplyError(id, -32603, message, response_sender);
}

void McpServer::GetToolsList(int id, const std::string& cursor, bool list_user_only_tools,
                             const ResponseSender& response_sender) {
    const int max_payload_size = 8000;
    std::string json = "{\"tools\":[";

    bool found_cursor = cursor.empty();
    auto it = tools_.begin();
    std::string next_cursor = "";

    while (it != tools_.end()) {
        // 如果我们还没有找到起始位置，继续搜索
        if (!found_cursor) {
            if ((*it)->name() == cursor) {
                found_cursor = true;
            } else {
                ++it;
                continue;
            }
        }

        if (!list_user_only_tools && (*it)->user_only()) {
            ++it;
            continue;
        }

        // 添加tool前检查大小
        std::string tool_json = (*it)->to_json() + ",";
        if (json.length() + tool_json.length() + 30 > max_payload_size) {
            // 如果添加这个tool会超出大小限制，设置next_cursor并退出循环
            next_cursor = (*it)->name();
            break;
        }

        json += tool_json;
        ++it;
    }

    if (json.back() == ',') {
        json.pop_back();
    }

    if (json.back() == '[' && !tools_.empty()) {
        // 如果没有添加任何tool，返回错误
        ESP_LOGE(TAG, "tools/list: Failed to add tool %s because of payload size limit",
                 next_cursor.c_str());
        ReplyError(id, "Failed to add tool " + next_cursor + " because of payload size limit",
                   response_sender);
        return;
    }

    if (next_cursor.empty()) {
        json += "]}";
    } else {
        json += "],\"nextCursor\":\"" + next_cursor + "\"}";
    }

    ReplyResult(id, json, response_sender);
}

void McpServer::DoToolCall(int id, const std::string& tool_name, const cJSON* tool_arguments,
                           ResponseSender response_sender) {
    auto tool_iter = std::find_if(tools_.begin(), tools_.end(), [&tool_name](const auto& tool) {
        return tool->name() == tool_name;
    });

    if (tool_iter == tools_.end()) {
        ESP_LOGE(TAG, "tools/call: Unknown tool: %s", tool_name.c_str());
        ReplyError(id, -32602, "Unknown tool: " + tool_name, response_sender);
        return;
    }

    McpTool* tool = tool_iter->get();
    PropertyList arguments = tool->properties();
    for (auto& argument : arguments) {
        bool found = false;
        std::expected<void, std::string> validation;
        if (cJSON_IsObject(tool_arguments)) {
            auto value = cJSON_GetObjectItem(tool_arguments, argument.name().c_str());
            if (argument.type() == kPropertyTypeBoolean && cJSON_IsBool(value)) {
                validation = argument.set_value<bool>(value->valueint == 1);
                found = true;
            } else if (argument.type() == kPropertyTypeInteger && cJSON_IsNumber(value)) {
                validation = argument.set_value<int>(value->valueint);
                found = true;
            } else if (argument.type() == kPropertyTypeString && cJSON_IsString(value)) {
                validation = argument.set_value<std::string>(value->valuestring);
                found = true;
            } else if (value != nullptr) {
                ESP_LOGE(TAG, "tools/call: Invalid type for argument: %s", argument.name().c_str());
                ReplyError(id, -32602, "Invalid type for argument: " + argument.name(),
                           response_sender);
                return;
            }
        }

        if (found && !validation) {
            ESP_LOGE(TAG, "tools/call: %s", validation.error().c_str());
            ReplyError(id, -32602, validation.error(), response_sender);
            return;
        }

        if (!argument.has_default_value() && !found) {
            ESP_LOGE(TAG, "tools/call: Missing required argument: %s", argument.name().c_str());
            ReplyError(id, -32602, "Missing required argument: " + argument.name(),
                       response_sender);
            return;
        }
    }

    // Use main thread to call the tool
    auto& app = Application::GetInstance();
    app.Schedule([this, id, tool, arguments = std::move(arguments),
                  response_sender = std::move(response_sender)]() {
        auto result = tool->Call(arguments);
        if (!result) {
            ESP_LOGE(TAG, "tools/call: %s", result.error().c_str());
            ReplyError(id, result.error(), response_sender);
            return;
        }
        ReplyResult(id, *result, response_sender);
    });
}
