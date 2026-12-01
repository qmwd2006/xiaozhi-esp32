#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "mqtt_control.h"
#include "mqtt_protocol.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>
#include <limits>

#define TAG "Application"

namespace {
constexpr int kOtaCheckIntervalSeconds = 300;
}  // namespace

Application::Application() : notify_player_(audio_service_), music_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
}

Application::~Application() {
    notify_player_.Stop();
    if (mqtt_control_ != nullptr) {
        mqtt_control_->Stop();
    }
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    audio_service_.SetCallbacks(callbacks);

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
    // Registration is complete here, so this is the only place the whole inventory exists.
    // It is logged because a server that accepts a bounded number of tools drops the rest
    // quietly: the only sign on this device was an alert at boot and a sad face, which is
    // easy to see and hard to connect to a tool list.
    mcp_server.LogToolInventory();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT |
        MAIN_EVENT_PENDING_MUSIC_RETRY;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
            }
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
                music_player_.OnPlaybackDrained();
            }
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                bool sent = protocol_ && protocol_->SendAudio(std::move(packet));
                if (sent) {
                    audio_send_failures_ = 0;
                } else {
                    // Drop the remaining packets. Leaving them in the queue would
                    // stall the Opus codec task (it waits for queue space), which in
                    // turn deadlocks the whole audio input pipeline, as no new
                    // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    HandleAudioSendFailure();
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();
            // 空闲时按间隔检查 OTA，便于远程推送固件（无需手动重启）。
            PeriodicOtaCheck();

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
            }
        }
        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        if (bits & MAIN_EVENT_PENDING_MUSIC_RETRY) {
            // 定时重试：待播请求不必等下一次状态变化（避免打断后命令长时间不执行）。
            if (pending_music_url_.empty()) {
                DisarmPendingMusicRetry();
            } else {
                TryStartPendingMusic();
            }
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    // 网络恢复后立即允许一次 OTA 检查，无需等待退避。
    next_ota_check_seconds_ = 0;
    ota_retry_backoff_seconds_ = 0;
    audio_send_failures_ = 0;
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleAudioSendFailure() {
    // 发送失败通常意味着链路已坏（典型表现：TLS 发送超时、对端不响应）。
    // 若不熔断，每帧音频都会重试并阻塞主循环，最终把设备拖死。
    audio_send_failures_++;
    if (audio_send_failures_ < kMaxConsecutiveAudioSendFailures) {
        return;
    }
    ESP_LOGE(TAG, "Audio send failed %d times in a row, closing channel",
             audio_send_failures_);
    audio_send_failures_ = 0;
    if (music_player_.IsBusy()) {
        StopMusic();
    }
    audio_service_.ResetDecoder();
    if (protocol_ != nullptr) {
        protocol_->CloseAudioChannel();
    }
    if (GetDeviceState() != kDeviceStateIdle) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }
    if (music_player_.IsBusy()) {
        StopMusic();
    }
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    // Protocol start may have already raised MAIN_EVENT_ERROR. Do not replace
    // that alert with the "ready" UI/sound — the main loop can process both
    // events back-to-back because the activation task is lower priority.
    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
    if (!has_error) {
        auto display = Board::GetInstance().GetDisplay();
        std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
    }

    // Release OTA object after activation is complete
    ota_.reset();
    // 启动时已检查过版本，首次定时检查延后一个周期。
    next_ota_check_seconds_ =
        esp_timer_get_time() / 1000000 + kOtaCheckIntervalSeconds;
    auto& board = Board::GetInstance();
    DowngradeToLowPower();

    if (!has_error) {
        Schedule([this]() {
            // Play the success sound to indicate the device is ready
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        DowngradeToLowPower();
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    // "robot_2" is declared only by a board shipping its own pack: esp-vocat maps it to
    // neutral.eaf, and the rgb-matrix display special-cases the string. None of the shared
    // esp_emote_assets packs (320_240, 360_360, 1024_600) declares it, so on every board that
    // uses one this call fails, logs two errors and leaves whatever face was already up.
    // Fall back to an emotion all three packs do declare.
    if (!display->SetEmotion("robot_2")) {
        display->SetEmotion("neutral");
    }
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10;  // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        auto check = ota_->CheckVersion();
        if (!check) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            const auto& err = check.error();
            char error_message[160];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "%s", err.ToString().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "%s", err.Message());
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "%s", err.Message());
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay,
                     retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2;  // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10;  // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;  // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::ForceOtaCheck() {
    ESP_LOGI(TAG, "Force OTA check requested");
    Schedule([this]() { RunOtaCheck(/*force=*/true); });
}

void Application::PeriodicOtaCheck() {
    // 只在空闲态且无音频播放时检查，避免打断对话/播放。
    if (GetDeviceState() != kDeviceStateIdle || music_player_.IsBusy() ||
        notify_player_.IsBusy()) {
        return;
    }
    RunOtaCheck(/*force=*/false);
}

void Application::RunOtaCheck(bool force) {
    if (ota_upgrade_started_ || ota_check_in_progress_) {
        return;
    }
    if (!force && GetDeviceState() != kDeviceStateIdle) {
        return;
    }
    const int64_t now = esp_timer_get_time() / 1000000;
    if (!force && now < next_ota_check_seconds_) {
        return;
    }
    // 先占位，防止重复创建检查任务；真正的状态更新在任务完成后的主任务回调里。
    ota_check_in_progress_ = true;
    if (xTaskCreate(&Application::OtaCheckTaskEntry, "ota_check", 8192, this, 2, nullptr) !=
        pdPASS) {
        ESP_LOGE(TAG, "Failed to create OTA check task");
        ota_check_in_progress_ = false;
    }
}

void Application::OtaCheckTaskEntry(void* arg) {
    static_cast<Application*>(arg)->RunOtaCheckTask();
    vTaskDelete(nullptr);
}

void Application::RunOtaCheckTask() {
    // 使用局部 Ota 对象，避免与激活流程共享状态，也不依赖 ota_ 是否已释放。
    Ota ota;
    auto check = ota.CheckVersion();
    if (!check) {
        ESP_LOGW(TAG, "Periodic OTA check failed: %s", check.error().ToString().c_str());
        Schedule([this]() {
            ota_check_in_progress_ = false;
            if (ota_retry_backoff_seconds_ == 0) {
                ota_retry_backoff_seconds_ = 60;
            } else {
                ota_retry_backoff_seconds_ = std::min(ota_retry_backoff_seconds_ * 2, 3600);
            }
            next_ota_check_seconds_ = esp_timer_get_time() / 1000000 + ota_retry_backoff_seconds_;
            ESP_LOGW(TAG, "Next OTA check in %d s", ota_retry_backoff_seconds_);
        });
        return;
    }

    const bool has_new_version = ota.HasNewVersion();
    const std::string url = ota.GetFirmwareUrl();
    const std::string version = ota.GetFirmwareVersion();
    if (has_new_version) {
        ESP_LOGI(TAG, "Periodic OTA: new firmware %s available", version.c_str());
    }

    // 所有成员状态都在主任务更新，避免与主循环竞争。
    Schedule([this, has_new_version, url, version]() {
        ota_check_in_progress_ = false;
        ota_retry_backoff_seconds_ = 0;
        next_ota_check_seconds_ =
            esp_timer_get_time() / 1000000 + kOtaCheckIntervalSeconds;
        if (!has_new_version) {
            return;
        }
        // 检查期间用户可能开始对话/播放，避免此时打断。
        if (GetDeviceState() != kDeviceStateIdle || music_player_.IsBusy() ||
            notify_player_.IsBusy()) {
            ESP_LOGI(TAG, "Skip OTA upgrade: device is busy");
            return;
        }
        ota_upgrade_started_ = true;
        ota_upgrade_url_ = url;
        ota_upgrade_version_ = version;
        // 升级流程会播放提示音并通过 Schedule 更新进度，必须在独立任务执行，
        // 否则进度回调无法在主循环里运行。
        if (xTaskCreate(&Application::OtaUpgradeTaskEntry, "ota_upgrade", 8192, this, 3,
                        nullptr) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create OTA upgrade task");
            ota_upgrade_started_ = false;
        }
    });
}

void Application::OtaUpgradeTaskEntry(void* arg) {
    auto* app = static_cast<Application*>(arg);
    const bool success = app->UpgradeFirmware(app->ota_upgrade_url_, app->ota_upgrade_version_);
    // 成功后 UpgradeFirmware 已重启，不会返回 true；失败时恢复允许再次尝试。
    app->Schedule([app, success]() {
        app->ota_upgrade_started_ = false;
        app->ota_upgrade_url_.clear();
        app->ota_upgrade_version_.clear();
        app->ota_retry_backoff_seconds_ = 0;
        app->next_ota_check_seconds_ =
            esp_timer_get_time() / 1000000 + kOtaCheckIntervalSeconds;
        if (!success) {
            ESP_LOGW(TAG, "Periodic OTA upgrade failed");
            // 升级失败时 UpgradeFirmware 不会复位状态，需回到空闲态，
            // 否则设备会卡在 Upgrading，后续定时检查也不会再触发。
            app->SetDeviceState(kDeviceStateIdle);
            app->DismissAlert();
        }
    });
    vTaskDelete(nullptr);
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() { DismissAlert(); });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (GetDeviceState() == kDeviceStateSpeaking) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });

    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol_->OnAudioChannelClosed([this, &board]() {
        DowngradeToLowPower();
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
        });
    });

    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
        if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles)]() mutable {
                StartNotification(std::move(url), std::move(subtitles));
            });
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                return;
            }
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this]() {
                    aborted_ = false;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (standby_pending_) {
                            // 已请求待机：道别语播完后强制回到 Idle，而不是自动聆听。
                            standby_pending_ = false;
                            if (protocol_ != nullptr && protocol_->IsAudioChannelOpened()) {
                                protocol_->CloseAudioChannel();
                            }
                            SetDeviceState(kDeviceStateIdle);
                            DowngradeToLowPower();
                            ESP_LOGI(TAG, "Standby entered after farewell TTS");
                        } else if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp]() {
                        display->AddTextGlyphs(glyphs, bpp);
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "listen") == 0) {
            // 服务端主动结束收音（realtime 长时间无有效语音）：回 idle，不回发 stop
            auto state = cJSON_GetObjectItem(root, "state");
            if (cJSON_IsString(state) && strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateListening) {
                        ESP_LOGI(TAG, "Server requested listen stop");
                        SetDeviceState(kDeviceStateIdle);
                    }
                });
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    display->AddTextGlyphs(glyphs, bpp);
                    display->SetChatMessage("user", message.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            CJsonStringUniquePtr root_json(cJSON_PrintUnformatted(root));
            ESP_LOGI(TAG, "Received custom message: %s", root_json ? root_json.get() : "");
            if (cJSON_IsObject(payload)) {
                CJsonStringUniquePtr payload_json(cJSON_PrintUnformatted(payload));
                if (payload_json) {
                    Schedule(
                        [this, display, payload_str = std::string(payload_json.get())]() {
                            display->SetChatMessage("system", payload_str.c_str());
                        });
                }
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    protocol_->Start();

    // 独立控制 WebSocket（ctl_ws 段）：配置在 OTA 阶段写入 Settings，
    // 这里不能依赖 ota_ 指针——激活完成后 ota_ 已被 reset，判断会永远为假。
    // StartFromSettings 自己会检查 enabled/endpoint，未配置就直接返回 false。
    ctl_channel_ = std::make_unique<CtlChannel>();
    if (!ctl_channel_->StartFromSettings()) {
        ctl_channel_.reset();
    } else {
        ESP_LOGI(TAG, "ctl_ws channel started");
    }

    // 旁路 MQTT 控制通道：仅在 OTA 下发可选 "mqtt_control" 段时启用，
    // 与语音协议（protocol_）互相独立，用于 idle 状态下的远程触达。
    if (ota_ != nullptr && ota_->HasMqttControlConfig()) {
        mqtt_control_ = std::make_unique<MqttControl>();
        if (!mqtt_control_->Start()) {
            ESP_LOGW(TAG, "mqtt_control start failed");
        }
    }
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() {
    // 无参版本保持旧语义（手动停止模式），供各板物理按键使用。
    has_pending_listening_mode_ = false;
    xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING);
}

void Application::StartListening(ListeningMode mode) {
    pending_listening_mode_ = mode;
    has_pending_listening_mode_ = true;
    xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING);
}

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error)
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    // 带参 StartListening(mode) 指定的模式优先；否则用旧的手动停止语义。
    const ListeningMode mode = has_pending_listening_mode_ ? pending_listening_mode_
                                                            : kListeningModeManualStop;
    has_pending_listening_mode_ = false;

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(mode);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening) {
            protocol_->SendStartListening(GetDefaultListeningMode());
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    // Must run in the main task with the device in idle state
    audio_service_.EncodeWakeWord();

    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error), and
            // wake word detection is re-enabled by the idle state handler.
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}


namespace {
// 状态迁移 → xz_core 事件（规则在 core 里，这里只做翻译）
const char* XzEventFor(DeviceState prev, DeviceState next) {
    switch (next) {
        case kDeviceStateConnecting: return "wake";
        case kDeviceStateSpeaking:   return "tts_start";
        case kDeviceStateListening:
            if (prev == kDeviceStateSpeaking) return "tts_stop";
            if (prev == kDeviceStateConnecting) return "ack_done";
            return "user_start";
        case kDeviceStateIdle:
        default:                     return "idle";
    }
}

const char* XzModeName(ListeningMode mode) {
    switch (mode) {
        case kListeningModeRealtime:   return "realtime";
        case kListeningModeManualStop: return "manual";
        case kListeningModeAutoStop:
        default:                       return "auto";
    }
}
}  // namespace

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;

    // 音乐与上行的规则统一在 xz_core（与 /sim 的 wasm 同一份实现）：
    // 离开 idle → stop 并记位置；回 idle → 续播（用户显式停/暂停则不续）；
    // 上行 = listening 恒传 / speaking 仅 realtime 传。
    // 触发上「先真正 Stop 而不是 Pause」：音乐走独立 HTTP 连接，Pause 会占着连接与
    // 解码器缓冲，叠加麦克风上传会挤占内存与网络（实测 EspSsl send timeout 假死）。
    {
        xz::DeviceEvent ev;
        ev.event = XzEventFor(xz_prev_state_, new_state);
        ev.mode = XzModeName(listening_mode_);
        ev.aec = aec_mode_ != kAecOff;
        ev.music.busy = music_player_.IsBusy() && !music_player_.IsPaused();
        ev.music.paused = music_player_.IsBusy() && music_player_.IsPaused();
        ev.music.user_paused = music_user_paused_;
        ev.music.user_stopped = music_user_stopped_;
        ev.music.pos = music_player_.PositionSeconds();
        ev.music.url = current_music_url_;
        ev.music.index = music_index_;
        ev.music.queue_len = static_cast<int>(music_queue_.size());
        xz::DeviceReply r = xz_sm_.OnEvent(ev);
        xz_prev_state_ = new_state;
        xz_uplink_ = r.uplink;
        music_paused_by_dialog_ = xz_sm_.music_paused_by_dialog();
        music_user_stopped_ = xz_sm_.user_stopped();
        if (r.music_action == "stop") {
            music_resume_position_ = static_cast<int>(r.pos);
            music_resume_url_ = r.url;
            music_player_.Stop();
            audio_service_.ResetDecoder();
            ESP_LOGI(TAG, "Music stopped for dialog at %ds (releasing HTTP)",
                     music_resume_position_);
        }
        // 待播放请求优先（Speaking 期间收到的点歌），它比打断续播更新
        if (!pending_music_url_.empty()) {
            TryStartPendingMusic();
        } else if (r.music_action == "resume" || r.music_action == "play") {
            // 防串音/啸叫：TTS 音频还没放干净就先不起播（音乐与 TTS 叠加会削波、被麦克风收成声反馈）
            if (!audio_service_.IsPlaybackIdle() && !music_player_.IsBusy()) {
                pending_music_url_ = r.url;
                ArmPendingMusicRetry();
                ESP_LOGI(TAG, "Playback busy, defer music start until idle audio drains");
            } else if (StartMusicNow(r.url)) {
                if (r.music_action == "resume" && r.pos > 0) {
                    music_player_.Seek(static_cast<int>(r.pos));
                }
                ESP_LOGI(TAG, "Music started after returning to idle (pos=%d)",
                         static_cast<int>(r.pos));
            }
        } else if (r.music_action == "play_index") {
            if (!audio_service_.IsPlaybackIdle() && !music_player_.IsBusy()) {
                if (r.index >= 0 && r.index < static_cast<int>(music_queue_.size())) {
                    pending_music_url_ = music_queue_[r.index];
                }
                ArmPendingMusicRetry();
                ESP_LOGI(TAG, "Playback busy, defer play_index until idle audio drains");
            } else {
                StartMusicAt(r.index);
            }
        }
    }

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // Keep a just-raised network error visible. SetDeviceState(idle)
            // queues STATE_CHANGED after Alert(), and the idle handler would
            // otherwise wipe the status, emotion, and chat message.
            if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion(
                    "neutral");  // Then set emotion (wechat mode checks child count)
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");

            // Make sure the audio processor is running
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);

            // 是否继续上行由 xz_core 裁决（speaking 仅 realtime 为 true）
            if (!xz_uplink_) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            }
            audio_service_.ResetDecoder();
            break;
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::ShowStartupWakeWordHint() {
    // A coalesced activation/state event can queue another idle UI cleanup.
    // Wait for it before adding the hint, or ClearChatMessages() would erase it.
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        ESP_LOGI(TAG, "Startup wake word hint skipped (state=%d, wake word running=%d, error=%d)",
                 static_cast<int>(state), wake_word_running, !last_error_message_.empty());
        return;
    }

    const auto wake_words = audio_service_.GetWakeWords();
    std::string words;
    for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
        if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
            continue;
        }
        if (!words.empty()) {
            words += " / ";
        }
        words += *it;
    }
    if (words.empty()) {
        ESP_LOGW(TAG, "Startup wake word hint skipped: no available wake words");
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        ESP_LOGE(TAG, "Startup wake word hint skipped: invalid message template");
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    ESP_LOGI(TAG, "Startup wake word hint: %s", message.c_str());
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    // A conversation or alert may have replaced the hint while its timer was running.
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StartListeningAudio() {
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }

    // Send the start listening command
    protocol_->SendStartListening(listening_mode_);
    audio_service_.EnableVoiceProcessing(true);

    ConfigureWakeWordForListening();

    // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    audio_service_.ReleaseWakeWordResources();
    while (audio_service_.PopPacketFromSendQueue()) {
        // Discard microphone audio left over from a previous conversation.
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        DowngradeToLowPower();
        return;
    }

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        });

    if (!started) {
        ESP_LOGE(TAG, "Failed to start notification playback");
        StopNotification();
    }
}

void Application::StopNotification() {
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    DowngradeToLowPower();
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::DowngradeToLowPower() {
    if (mqtt_control_ != nullptr) {
        // 旁路 MQTT 控制通道需要 WiFi 保持低延迟、低丢包。进入 LOW_POWER
        // （MAX_MODEM 省电）后实测 ping 达数百毫秒甚至丢包，导致 MQTT
        // 收发失联、远程指令无响应。有旁路通道时保持 PERFORMANCE。
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        return;
    }
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    StopNotification();
}

bool Application::StartMusic(std::string audio_url) {
    // 语义等同 EnqueueMusic：追加到播放队列，若当前空闲则立即开始。
    return EnqueueMusic(std::move(audio_url));
}

void Application::StopMusic() {
    // 用户明确"停止播放"：只停当前曲，保留播放列表与循环模式，之后可继续。
    // （清空列表请用 ClearMusicQueue / self.music.clear_queue。）
    music_user_stopped_ = true;
    // 停止 = 回到开头：保留 current_music_url_（队列和当前曲都在），但位置清零，
    // 之后 resume 从 0 秒开始。要保留位置用 pause，那是另一条语义。
    if (!current_music_url_.empty()) {
        music_resume_url_ = current_music_url_;
        music_resume_position_ = 0;
    }
    // 清掉「刚播完的曲目」，否则单曲循环会把这首重新入队再播。
    finished_music_url_.clear();
    music_paused_by_dialog_ = false;
    music_user_paused_ = false;
    pending_music_url_.clear();
    music_player_.Stop();
    // 核心：待机 = 用户显式停止（之后回 idle 不得续播）
    {
        xz::DeviceEvent ev;
        ev.event = "standby";
        ev.mode = XzModeName(listening_mode_);
        ev.music.busy = false;
        ev.music.user_stopped = true;
        xz_sm_.OnEvent(ev);
        music_user_stopped_ = true;
    }
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    // 回到低功耗；仅在空闲态时生效，避免干扰正在进行的对话状态。
    if (GetDeviceState() == kDeviceStateIdle) {
        DowngradeToLowPower();
    }
    ESP_LOGI(TAG, "Music playback stopped (playlist kept, %u songs)",
             static_cast<unsigned>(music_queue_.size()));
}

void Application::EnterStandby() {
    // 结束交互：停掉音乐（保留列表，之后可再播），关闭音频通道并强制回到 Idle。
    // 回到 Idle 后只会保留唤醒词检测，必须重新唤醒才能再次对话。
    // 若此刻正在播报道别 TTS（Speaking），则先打标记，等 tts stop 时再切 Idle，
    // 避免打断道别语（见 OnIncomingJson 的 tts stop 分支）。
    music_user_stopped_ = true;
    current_music_url_.clear();
    finished_music_url_.clear();
    music_paused_by_dialog_ = false;
    music_user_paused_ = false;
    music_resume_url_.clear();
    music_resume_position_ = 0;
    pending_music_url_.clear();
    music_player_.Stop();
    audio_service_.ResetDecoder();
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", "");

    if (GetDeviceState() == kDeviceStateSpeaking) {
        // 道别语还在播：标记，待 tts stop 时切 Idle。
        standby_pending_ = true;
        ESP_LOGI(TAG, "Standby requested while speaking; will enter Idle after TTS ends");
        return;
    }

    standby_pending_ = false;
    if (protocol_ != nullptr && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    SetDeviceState(kDeviceStateIdle);
    DowngradeToLowPower();
    ESP_LOGI(TAG, "Entered standby (Idle); wake word required to resume");
}

bool Application::TrimMusicQueue(int keep_from) {
    if (keep_from <= 0) return true;
    if (keep_from >= static_cast<int>(music_queue_.size())) return false;   // 不能把当前项也删掉
    music_queue_.erase(music_queue_.begin(), music_queue_.begin() + keep_from);
    if (keep_from <= static_cast<int>(music_titles_.size())) {
        music_titles_.erase(music_titles_.begin(), music_titles_.begin() + keep_from);
    }
    music_index_ -= keep_from;
    if (music_index_ < 0) music_index_ = 0;
    ESP_LOGI(TAG, "Music queue trimmed %d items, %d left (index %d)", keep_from,
             static_cast<int>(music_queue_.size()), music_index_);
    return true;
}

void Application::ClearMusicQueue() {
    Schedule([this]() {
        StopMusic();
        music_queue_.clear();
        music_titles_.clear();
        current_music_title_.clear();
        music_index_ = -1;
        music_history_.clear();
        music_repeat_mode_ = MusicRepeatMode::kList;
        // 清空队列意味着「没有当前曲目」了：把 URL / 续播位置 / 待播也一起复位，
        // 否则 status 还会报上一首的 url、进度、时长（后台看着像没清干净）。
        current_music_url_.clear();
        finished_music_url_.clear();
        pending_music_url_.clear();
        music_resume_url_.clear();
        music_resume_position_ = 0;
        music_user_stopped_ = false;
        music_paused_by_dialog_ = false;
        music_user_paused_ = false;
        ESP_LOGI(TAG, "Music queue cleared");
    });
}

// 播放列表中第 index 首（索引式，不消费队列）。返回是否成功起播。
bool Application::StartMusicAt(int index) {
    if (music_queue_.empty()) {
        return false;
    }
    int n = static_cast<int>(music_queue_.size());
    // 支持循环取模（list 循环时 index 可越界）。
    if (index < 0) {
        index = (index % n + n) % n;
    } else if (index >= n) {
        index %= n;
    }
    // 记录上一首到历史（用于「上一曲」），并做上限裁剪。
    std::string url = music_queue_[index];
    if (music_index_ >= 0 && music_index_ < n &&
        music_queue_[music_index_] != url) {
        music_history_.push_back(music_queue_[music_index_]);
        if (music_history_.size() > kMusicHistoryMax) {
            music_history_.pop_front();
        }
    }
    music_index_ = index;
    current_music_title_ = index < static_cast<int>(music_titles_.size())
                               ? music_titles_[index]
                               : ResolveMusicTitle(url, "");
    return StartMusicNow(url);
}

std::string Application::ResolveMusicTitle(const std::string& url,
                                           const std::string& explicit_title) {
    if (!explicit_title.empty()) {
        return explicit_title;
    }
    // 兜底：从 URL 最后一段去掉扩展名，得到一个可读名字（如 library/BV1xx.mp3 -> BV1xx）。
    size_t slash = url.find_last_of('/');
    std::string name = slash == std::string::npos ? url : url.substr(slash + 1);
    size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        name = name.substr(0, dot);
    }
    return name;
}

bool Application::SetMusicQueue(const std::string& newline_separated,
                                const std::string& titles, int start_index) {
    // 标题与 URL 按行一一对应（缺失或空行视为未知）。
    std::vector<std::string> title_lines;
    {
        size_t p = 0;
        while (p <= titles.size()) {
            size_t nl = titles.find('\n', p);
            size_t e = (nl == std::string::npos) ? titles.size() : nl;
            std::string line = titles.substr(p, e - p);
            size_t b = line.find_first_not_of(" \t\r");
            size_t le = line.find_last_not_of(" \t\r");
            title_lines.push_back(b == std::string::npos ? std::string()
                                                         : line.substr(b, le - b + 1));
            if (nl == std::string::npos) break;
            p = nl + 1;
        }
    }
    // 解析换行分隔的 URL 列表。
    std::deque<std::string> urls;
    std::deque<std::string> url_titles;
    size_t pos = 0;
    while (pos <= newline_separated.size()) {
        size_t nl = newline_separated.find('\n', pos);
        size_t end = (nl == std::string::npos) ? newline_separated.size() : nl;
        std::string line = newline_separated.substr(pos, end - pos);
        // trim 首尾空白与回车
        size_t b = line.find_first_not_of(" \t\r");
        size_t e = line.find_last_not_of(" \t\r");
        if (b != std::string::npos) {
            line = line.substr(b, e - b + 1);
        } else {
            line.clear();
        }
        if (line.rfind("http://", 0) == 0 || line.rfind("https://", 0) == 0) {
            size_t idx = urls.size();
            urls.push_back(std::move(line));
            std::string t = idx < title_lines.size() ? title_lines[idx] : std::string();
            url_titles.push_back(std::move(t));
        }
        if (nl == std::string::npos) {
            break;
        }
        pos = nl + 1;
    }
    if (urls.empty()) {
        ESP_LOGW(TAG, "SetMusicQueue: no valid url");
        return false;
    }
    const int wanted = start_index;
    Schedule([this, urls = std::move(urls), url_titles = std::move(url_titles), wanted]() mutable {
        bool was_busy = music_player_.IsBusy();
        // 整体替换列表（索引式，列表本身不被消费）。
        music_queue_ = std::move(urls);
        music_titles_ = std::move(url_titles);
        music_index_ = -1;
        music_history_.clear();
        finished_music_url_.clear();
        pending_music_url_.clear();
        if (music_repeat_mode_ == MusicRepeatMode::kOff) {
            music_repeat_mode_ = MusicRepeatMode::kList;
        }
        audio_service_.ResetDecoder();
        ESP_LOGI(TAG, "SetMusicQueue: %u urls (busy=%d)",
                 static_cast<unsigned>(music_queue_.size()), was_busy ? 1 : 0);

        const int n = static_cast<int>(music_queue_.size());
        int start = wanted;
        if (start < 0 || start >= n) {
            start = 0;
        }
        if (GetDeviceState() != kDeviceStateIdle) {
            // 对话/播报中：停当前曲，待回 Idle 由待播机制从指定曲起播新列表。
            pending_music_url_ = music_queue_[start];
            music_index_ = start;
            ArmPendingMusicRetry();
            if (music_player_.IsBusy()) {
                music_player_.Stop();
            }
            return;
        }
        // 空闲：从指定曲开始播放。
        if (!StartMusicAt(start)) {
            ESP_LOGE(TAG, "SetMusicQueue: failed to start song %d", start);
        }
    });
    return true;
}

bool Application::EnqueueMusic(std::string audio_url, std::string title) {
    if (audio_url.rfind("http://", 0) != 0 && audio_url.rfind("https://", 0) != 0) {
        ESP_LOGW(TAG, "Invalid music url: %s", audio_url.c_str());
        return false;
    }
    Schedule([this, url = std::move(audio_url), title = std::move(title)]() mutable {
        music_queue_.push_back(std::move(url));
        music_titles_.push_back(std::move(title));
        ESP_LOGI(TAG, "Music enqueued, queue length=%u",
                 static_cast<unsigned>(music_queue_.size()));
        // 若当前空闲且没有正在播放，从新加入的这首开始。
        if (!music_player_.IsBusy() && GetDeviceState() == kDeviceStateIdle) {
            StartMusicAt(static_cast<int>(music_queue_.size()) - 1);
        }
    });
    return true;
}

bool Application::PlayMusicNow(std::string audio_url, std::string title) {
    if (audio_url.rfind("http://", 0) != 0 && audio_url.rfind("https://", 0) != 0) {
        ESP_LOGW(TAG, "Invalid music url: %s", audio_url.c_str());
        return false;
    }
    Schedule([this, url = std::move(audio_url), title = std::move(title)]() mutable {
        // 新语义：把该曲插到播放列表首部并立即播放，其余列表保留（播完继续）。
        // 若已在列表中出现，先移除旧位置避免重复（标题同序维护）。
        for (size_t i = 0; i < music_queue_.size();) {
            if (music_queue_[i] == url) {
                music_queue_.erase(music_queue_.begin() + i);
                if (i < music_titles_.size()) {
                    music_titles_.erase(music_titles_.begin() + i);
                }
            } else {
                ++i;
            }
        }
        music_queue_.push_front(url);
        music_titles_.push_front(title);
        music_index_ = 0;
        pending_music_url_.clear();
        // 丢弃旧曲目残留在播放队列里的 PCM，避免串音。
        audio_service_.ResetDecoder();
        // 唤醒对话期间处于 Speaking 等：记录待播地址，等回到 Idle 再开始。
        if (GetDeviceState() != kDeviceStateIdle) {
            ESP_LOGI(TAG, "Music request deferred until idle (state=%d)",
                     static_cast<int>(GetDeviceState()));
            pending_music_url_ = std::move(url);
            ArmPendingMusicRetry();
            if (music_player_.IsBusy()) {
                music_player_.Stop();
            }
            return;
        }
        // 空闲：立即播放首曲（列表保留）。
        if (!StartMusicAt(0)) {
            ESP_LOGE(TAG, "Failed to start music");
            // 起播失败：不清列表，仅回低功耗。
            if (GetDeviceState() == kDeviceStateIdle) {
                DowngradeToLowPower();
            }
        }
    });
    return true;
}

void Application::ArmPendingMusicRetry() {
    if (pending_music_retry_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_PENDING_MUSIC_RETRY);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "music_retry",
            .skip_unhandled_events = true,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &pending_music_retry_timer_));
    }
    // 已启动则忽略（周期定时器重复启动无害但避免无谓开销）。
    esp_timer_stop(pending_music_retry_timer_);
    ESP_ERROR_CHECK(esp_timer_start_periodic(pending_music_retry_timer_, 250 * 1000));
}

void Application::DisarmPendingMusicRetry() {
    if (pending_music_retry_timer_ != nullptr) {
        esp_timer_stop(pending_music_retry_timer_);
    }
}

void Application::TryStartPendingMusic() {
    if (pending_music_url_.empty() || starting_pending_music_) {
        return;
    }

    const auto state = GetDeviceState();
    if (state == kDeviceStateSpeaking) {
        // TTS 还在播报（“正在播放…”），等它结束。
        return;
    }
    if (state == kDeviceStateListening) {
        // 自动聆听模式下 TTS 结束后会停在 Listening，不会自动回 Idle。
        // 注意：WebSocket 的 CloseAudioChannel() 只是重置传输层，
        // 不会触发 OnAudioChannelClosed 回调，所以这里必须显式切状态，
        // 否则待播请求会永远卡在 Listening。
        // 注意：此处不能因 music_player_.IsBusy() 提前返回——切歌刚 Stop 时
        // worker 异步退出需要时间，若被挡住就永远走不到这里，实测会卡数十秒。
        ESP_LOGI(TAG, "Deferred music: leaving Listening to start playback");
        if (protocol_ != nullptr && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        starting_pending_music_ = true;
        const bool switched = SetDeviceState(kDeviceStateIdle);
        starting_pending_music_ = false;
        if (!switched) {
            return;
        }
        // 状态机是在本调用内同步通知监听器的，那一次回调被防重入标志挡掉了，
        // 这里必须主动再推进一次，否则待播请求会永远停在队列里。
        Schedule([this]() { TryStartPendingMusic(); });
        return;
    }
    if (state != kDeviceStateIdle) {
        return;
    }

    // 仅在真正要起播（Idle）时才等播放器空闲，避免与旧 worker 竞争。
    if (music_player_.IsBusy() || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Pending music waiting: player busy (music=%d notify=%d) state=%s",
                 music_player_.IsBusy() ? 1 : 0, notify_player_.IsBusy() ? 1 : 0,
                 GetDeviceStateName());
        return;
    }

    std::string url = std::move(pending_music_url_);
    pending_music_url_.clear();
    DisarmPendingMusicRetry();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    if (!audio_service_.IsPlaybackIdle() && !music_player_.IsBusy()) {   // 还有 TTS 尾音：再等等
        pending_music_url_ = url;
        ArmPendingMusicRetry();
        ESP_LOGI(TAG, "Deferred music still waiting for playback drain");
        return;
    }
    ESP_LOGI(TAG, "Starting deferred music request");
    if (!StartMusicNow(url)) {
        ESP_LOGE(TAG, "Failed to start deferred music");
        StopMusic();
    }
}

void Application::HandleMusicFinished(uint32_t playback_id, bool success) {
    if (music_playback_id_ != playback_id) {
        return;
    }
    // 用户已显式停止：worker 退出回调不应续播或循环，保持静默（列表保留）。
    if (music_user_stopped_) {
        ESP_LOGI(TAG, "Music finished after user stop, stay idle (playlist kept)");
        return;
    }
    // 因对话（聆听/TTS）打断而 Stop：worker 异步退出的回调不得续播，
    // 否则会与提示音/对话音频混在一起。回到 Idle 时由状态回调从记录位置续播。
    if (music_paused_by_dialog_) {
        ESP_LOGI(TAG, "Music finished due to dialog interrupt, stay silent (will resume on idle)");
        return;
    }
    audio_service_.ResetDecoder();
    current_music_url_.clear();

    ESP_LOGI(TAG, "Music playback %lu %s (index=%d, total=%u)",
             static_cast<unsigned long>(playback_id), success ? "completed" : "failed",
             music_index_, static_cast<unsigned>(music_queue_.size()));

    if (music_queue_.empty()) {
        SetMusicIdleCleanup();
        return;
    }

    // 索引式循环：根据循环模式决定下一首索引，列表本身不变。
    int next_index;
    if (music_repeat_mode_ == MusicRepeatMode::kOne) {
        next_index = music_index_;                         // 单曲循环
    } else if (music_repeat_mode_ == MusicRepeatMode::kList) {
        next_index = music_index_ + 1;                     // 列表循环（越界由 StartMusicAt 取模）
    } else {
        // kOff：顺序播放，到最后即停。
        if (music_index_ + 1 >= static_cast<int>(music_queue_.size())) {
            ESP_LOGI(TAG, "Music queue finished (repeat off)");
            music_index_ = -1;
            SetMusicIdleCleanup();
            return;
        }
        next_index = music_index_ + 1;
    }

    if (music_repeat_mode_ == MusicRepeatMode::kList &&
        music_index_ + 1 >= static_cast<int>(music_queue_.size())) {
        ESP_LOGI(TAG, "Music repeat list: looping back to first (%u songs)",
                 static_cast<unsigned>(music_queue_.size()));
    }
    if (!StartMusicAt(next_index)) {
        ESP_LOGE(TAG, "Failed to start next music");
    }
}

void Application::SetMusicIdleCleanup() {
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    if (GetDeviceState() == kDeviceStateIdle) {
        DowngradeToLowPower();
    }
}

bool Application::StartMusicNow(const std::string& url) {
    current_music_url_ = url;
    finished_music_url_ = url;
    // 若当前索引对得上（StartMusicAt/待播已设好索引），用其标题；否则按 url 在列表中查。
    if (music_index_ >= 0 && music_index_ < static_cast<int>(music_queue_.size()) &&
        music_queue_[music_index_] == url &&
        music_index_ < static_cast<int>(music_titles_.size())) {
        current_music_title_ = music_titles_[music_index_];
    } else {
        std::string found;
        for (size_t i = 0; i < music_queue_.size() && i < music_titles_.size(); ++i) {
            if (music_queue_[i] == url) {
                found = music_titles_[i];
                break;
            }
        }
        current_music_title_ = ResolveMusicTitle(url, found);
    }
    music_user_stopped_ = false;
    music_user_paused_ = false;
    music_paused_by_dialog_ = false;
    // 新的播放请求作废之前的续播位置。
    music_resume_url_.clear();
    music_resume_position_ = 0;

    uint32_t playback_id = ++music_playback_id_;
    if (playback_id == 0) {
        playback_id = ++music_playback_id_;
    }

    bool started = music_player_.Start(
        url, playback_id,
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleMusicFinished(id, success); });
        });
    if (!started) {
        return false;
    }
    // 播放音乐时必须保留唤醒词检测：否则没法用「你好小智」打断音乐
    if (GetDeviceState() == kDeviceStateIdle) {
        audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    }
    ESP_LOGI(TAG, "Music playback started, id=%lu, index=%d, total=%u (wake word kept: %d)",
             static_cast<unsigned long>(playback_id), music_index_,
             static_cast<unsigned>(music_queue_.size()),
             audio_service_.IsAfeWakeWord() ? 1 : 0);
    return true;
}

void Application::NextMusic() {
    Schedule([this]() {
        // 用户明确切歌：作废「对话打断后续播」的位置，
        // 否则回到 idle 时会被续播逻辑抢走，表现为「下一首不播放」。
        music_paused_by_dialog_ = false;
        music_resume_url_.clear();
        music_resume_position_ = 0;
        if (music_queue_.empty()) {
            ESP_LOGW(TAG, "NextMusic: playlist empty, nothing to do");
            return;
        }
        if (GetDeviceState() != kDeviceStateIdle) {
            // 对话/播报中：先停掉当前曲目（释放 HTTP），回到空闲态后继续下一首。
            music_index_ = static_cast<int>(music_queue_.size()) > 0
                               ? (music_index_ + 1) % static_cast<int>(music_queue_.size())
                               : -1;
            music_player_.Stop();
            audio_service_.ResetDecoder();
            // 关键：必须登记待播请求并启动重试定时器，否则只能等对话彻底结束
            // 回到 idle 才由状态回调起播（实测会卡在 listening 数十秒）。
            if (music_index_ >= 0 &&
                music_index_ < static_cast<int>(music_queue_.size())) {
                pending_music_url_ = music_queue_[music_index_];
                ArmPendingMusicRetry();
            }
            ESP_LOGI(TAG, "NextMusic deferred until idle, index=%d", music_index_);
            return;
        }
        audio_service_.ResetDecoder();
        // 索引前移（越界由 StartMusicAt 取模，实现列表循环）。
        StartMusicAt(music_index_ + 1);
    });
}

void Application::PrevMusic() {
    Schedule([this]() {
        // 用户明确切歌：作废打断续播状态。
        music_paused_by_dialog_ = false;
        music_resume_url_.clear();
        music_resume_position_ = 0;
        if (music_queue_.empty() || music_index_ < 0) {
            ESP_LOGW(TAG, "PrevMusic: no playlist/current");
            return;
        }
        if (GetDeviceState() != kDeviceStateIdle) {
            // 与 NextMusic 一致：登记待播并启动重试，回到 idle 立即起播。
            const int n = static_cast<int>(music_queue_.size());
            music_index_ = n > 0 ? ((music_index_ - 1) % n + n) % n : -1;
            music_player_.Stop();
            audio_service_.ResetDecoder();
            if (music_index_ >= 0 && music_index_ < n) {
                pending_music_url_ = music_queue_[music_index_];
                ArmPendingMusicRetry();
            }
            ESP_LOGI(TAG, "PrevMusic deferred until idle, index=%d", music_index_);
            return;
        }
        audio_service_.ResetDecoder();
        // 索引后退（越界由 StartMusicAt 取模，循环到末尾）。
        StartMusicAt(music_index_ - 1);
    });
}

bool Application::PlayMusicIndex(int index) {
    if (music_queue_.empty()) {
        return false;
    }
    const int n = static_cast<int>(music_queue_.size());
    if (index < 0 || index >= n) {
        ESP_LOGW(TAG, "PlayMusicIndex: index %d 越界（共 %d 首）", index, n);
        return false;
    }
    Schedule([this, index]() {
        if (!music_player_.IsBusy() && GetDeviceState() == kDeviceStateIdle) {
            StartMusicAt(index);
            return;
        }
        // 对话/播报中：登记待播，回到 idle 再起播
        music_user_stopped_ = false;
        music_index_ = index;
        pending_music_url_ = music_queue_[index];
        ArmPendingMusicRetry();
        if (music_player_.IsBusy()) {
            music_player_.Stop();
        }
    });
    return true;
}

namespace {

// 最小 JSON 字符串转义（队列标题可能带引号/反斜杠）
std::string JsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

}  // namespace

std::string Application::MusicQueueJson(int limit) const {
    if (limit <= 0) {
        limit = 20;
    }
    int n = static_cast<int>(music_queue_.size());
    std::string out = "{\"length\":" + std::to_string(n) +
                      ",\"current_index\":" + std::to_string(music_index_) +
                      ",\"repeat\":\"" +
                      (music_repeat_mode_ == MusicRepeatMode::kOne ? "one"
                       : music_repeat_mode_ == MusicRepeatMode::kOff ? "off" : "list") +
                      "\",\"items\":[";
    for (int i = 0; i < n && i < limit; ++i) {
        if (i) out += ',';
        std::string title = i < static_cast<int>(music_titles_.size()) ? music_titles_[i] : "";
        // JsonEscape 只做转义、不加引号，这里必须自己补（否则 items 不是合法 JSON，
        // 服务端 json.loads 直接失败，追加队列只能退回逐首下发）
        out += "{\"index\":" + std::to_string(i) + ",\"title\":\"" + JsonEscape(title) +
               "\",\"url\":\"" + JsonEscape(music_queue_[i]) + "\"}";
    }
    out += "]}";
    return out;
}

int Application::MusicQueueLength() const {
    // 列表常驻：长度恒等于播放列表条目数（索引式循环不消费）。
    return static_cast<int>(music_queue_.size());
}

const char* Application::GetDeviceStateName() const {
    return DeviceStateMachine::GetStateName(GetDeviceState());
}

void Application::PauseMusic() {
    music_user_paused_ = true;
    music_paused_by_dialog_ = false;
    music_player_.Pause();
    ESP_LOGI(TAG, "Music paused by user");
}

void Application::ResumeMusic() {
    music_user_paused_ = false;
    // 暂停中：直接恢复即可。
    if (music_player_.IsPaused()) {
        music_player_.Resume();
        ESP_LOGI(TAG, "Music resumed by user (from pause)");
        return;
    }
    // stop 之后：当前曲目已清空但播放列表保留，从停止时的索引重新起播。
    if (!music_player_.IsActive() && !music_queue_.empty() && music_index_ >= 0) {
        Schedule([this]() {
            if (GetDeviceState() != kDeviceStateIdle) {
                // 对话/播报中：登记待播（精确到当前索引那首）并启动重试，
                // 回到 idle/离开 listening 后立即恢复同一首，而不是被状态回调
                // 里的其它续播逻辑抢走导致“接着放却放了别的歌”。
                if (music_index_ >= 0 &&
                    music_index_ < static_cast<int>(music_queue_.size())) {
                    music_user_stopped_ = false;
                    pending_music_url_ = music_queue_[music_index_];
                    ArmPendingMusicRetry();
                }
                return;
            }
            music_user_stopped_ = false;
            audio_service_.ResetDecoder();
            const int resume_pos = music_resume_position_;
            music_resume_position_ = 0;
            ESP_LOGI(TAG, "Music resume after stop: restart at index=%d pos=%d",
                     music_index_, resume_pos);
            if (!StartMusicAt(music_index_)) {
                ESP_LOGE(TAG, "Music resume failed to restart");
                return;
            }
            if (resume_pos > 0) {
                // 起播后跳到停止位置（等解码器拿到码率，稍等再 seek）
                Schedule([this, resume_pos]() {
                    vTaskDelay(pdMS_TO_TICKS(300));
                    if (music_player_.IsActive()) {
                        music_player_.Seek(resume_pos);
                    }
                });
            }
        });
        return;
    }
    ESP_LOGI(TAG, "Music resume ignored (nothing to resume)");
}

bool Application::SeekMusic(int seconds) { return music_player_.Seek(seconds); }

bool Application::SkipMusic(int delta_seconds) {
    int pos = music_player_.PositionSeconds() + delta_seconds;
    if (pos < 0) {
        pos = 0;
    }
    return music_player_.Seek(pos);
}

void Application::SetMusicRepeatMode(MusicRepeatMode mode) {
    music_repeat_mode_ = mode;
    const char* name = mode == MusicRepeatMode::kOne ? "one"
                       : mode == MusicRepeatMode::kList ? "list"
                                                        : "off";
    ESP_LOGI(TAG, "Music repeat mode: %s", name);
}

bool Application::IsMusicPaused() const { return music_player_.IsPaused(); }

int Application::MusicPositionSeconds() const {
    // 队列被清空且没有当前曲目 → 进零；继续保留真实的 stop（url 还在）用于显示续播位置。
    if (music_queue_.empty() && current_music_url_.empty()) {
        return 0;
    }
    return music_player_.PositionSeconds();
}

int Application::MusicDurationSeconds() const {
    if (music_queue_.empty() && current_music_url_.empty()) {
        return 0;
    }
    return music_player_.DurationSeconds();
}

bool Application::IsMusicPlaying() const { return music_player_.IsActive(); }

std::string Application::GetCurrentMusicTitle() const {
    // 队列标题优先：它是服务端下发的、与曲库索引一致的规范名（含 Live/版本后缀）。
    // ID3 只在队列标题缺失时兜底——库里有文件的标签与内容不符（实测《泪桥》标签写《晴天》），
    // 之前 ID3 优先导致后台/语音报的歌名和实际播放的不是一首。
    if (!current_music_title_.empty()) {
        return current_music_title_;
    }
    // 清空队列后 id3 标签还留在 player 里，这里必须挡住，否则仍然报上一首
    if (current_music_url_.empty() && music_queue_.empty()) {
        return "";
    }
    return music_player_.TagTitle();
}

std::string Application::GetCurrentMusicArtist() const {
    // 队列标题是 "歌名 - 歌手" 形式时从中取歌手；否则退回 ID3
    size_t dash = current_music_title_.rfind(" - ");
    if (dash != std::string::npos && dash + 3 < current_music_title_.size()) {
        return current_music_title_.substr(dash + 3);
    }
    if (current_music_url_.empty() && music_queue_.empty()) {
        return "";
    }
    return music_player_.TagArtist();
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        DowngradeToLowPower();  // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::ResetProtocol() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}
