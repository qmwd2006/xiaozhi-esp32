#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_timer.h>

#include <string>
#include <mutex>
#include <deque>
#include <memory>
#include <functional>
#include <cstdint>
#include <vector>

#include "protocol.h"
#include "ota.h"
#include "audio_service.h"
#include "device_state.h"
#include "xz/state_machine.h"
#include "device_state_machine.h"
#include "notify/notify_player.h"
#include "music/music_player.h"
#include "ctl_channel.h"

// Main event bits
#define MAIN_EVENT_SCHEDULE             (1 << 0)
#define MAIN_EVENT_SEND_AUDIO           (1 << 1)
#define MAIN_EVENT_WAKE_WORD_DETECTED   (1 << 2)
#define MAIN_EVENT_VAD_CHANGE           (1 << 3)
#define MAIN_EVENT_ERROR                (1 << 4)
#define MAIN_EVENT_ACTIVATION_DONE      (1 << 5)
#define MAIN_EVENT_CLOCK_TICK           (1 << 6)
#define MAIN_EVENT_NETWORK_CONNECTED    (1 << 7)
#define MAIN_EVENT_NETWORK_DISCONNECTED (1 << 8)
#define MAIN_EVENT_TOGGLE_CHAT          (1 << 9)
#define MAIN_EVENT_START_LISTENING      (1 << 10)
#define MAIN_EVENT_STOP_LISTENING       (1 << 11)
#define MAIN_EVENT_STATE_CHANGED        (1 << 12)
#define MAIN_EVENT_PLAYBACK_DRAINED     (1 << 13)
#define MAIN_EVENT_STARTUP_HINT_TIMEOUT (1 << 14)
#define MAIN_EVENT_PENDING_MUSIC_RETRY  (1 << 15)

enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
    kAecOnServerSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    /**
     * Initialize the application
     * This sets up display, audio, network callbacks, etc.
     * Network connection starts asynchronously.
     */
    void Initialize();

    /**
     * Run the main event loop
     * This function runs in the main task and never returns.
     * It handles all events including network, state changes, and user interactions.
     */
    void Run();

    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }
    
    /**
     * Request state transition
     * Returns true if transition was successful
     */
    bool SetDeviceState(DeviceState state);

    /**
     * Schedule a callback to be executed in the main task
     */
    void Schedule(std::function<void()>&& callback);

    /**
     * Alert with status, message, emotion and optional sound
     */
    void Alert(const char* status, const char* message, const char* emotion = "", const std::string_view& sound = "");
    void DismissAlert();

    void AbortSpeaking(AbortReason reason);

    /**
     * Toggle chat state (event-based, thread-safe)
     * Sends MAIN_EVENT_TOGGLE_CHAT to be handled in Run()
     */
    void ToggleChatState();

    /**
     * Start listening (event-based, thread-safe)
     * Sends MAIN_EVENT_START_LISTENING to be handled in Run()
     */
    void StartListening();

    /**
     * Start listening with an explicit mode (event-based, thread-safe).
     * Used by the MQTT control channel to emulate wake-word listening.
     */
    void StartListening(ListeningMode mode);

    // Default listening mode for this device (realtime when AEC is on).
    ListeningMode GetDefaultListeningMode() const;

    /**
     * Stop listening (event-based, thread-safe)
     * Sends MAIN_EVENT_STOP_LISTENING to be handled in Run()
     */
    void StopListening();

    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    bool UpgradeFirmware(const std::string& url, const std::string& version = "");
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
    void PlaySound(const std::string_view& sound);
    AudioService& GetAudioService() { return audio_service_; }

    // 播放一个音频直链（MP3），用于设备端音乐播放。仅当设备空闲时可用。
    // 若当前正在播放，则把 URL 追加到播放队列，当前曲目结束后自动续播。
    bool StartMusic(std::string audio_url);
    void StopMusic();
    // 跳过当前曲目，立即播放队列中的下一首。
    void NextMusic();
    // 返回上一首（依据播放历史）。若没有历史则忽略。
    void PrevMusic();
    // 暂停/恢复当前曲目（保留进度）。
    void PauseMusic();
    void ResumeMusic();
    // 跳转到指定秒数。
    bool SeekMusic(int seconds);
    // 立即播放（插入列表首部并播放，标题可选）。
    bool PlayMusicNow(std::string audio_url, std::string title = "");
    // 把 URL 追加到播放队列（不立即打断当前曲目）。
    bool EnqueueMusic(std::string audio_url, std::string title = "");
    // 整体替换播放列表（换行分隔的 URL 串；titles 同序换行分隔，可空）。
    bool SetMusicQueue(const std::string& newline_separated,
                       const std::string& titles = "", int start_index = 0);
    // 清空播放列表（停止播放并清除队列）。
    void ClearMusicQueue();
    // 丢掉 keep_from 之前的已播项（队列保持定长窗口用）
    bool TrimMusicQueue(int keep_from);
    // 结束交互并进入待机：停止音乐、关闭音频通道、强制回到 Idle（仅唤醒词可再次激活）。
    void EnterStandby();
    // 当前播放曲目 URL（可能为空）。
    std::string GetCurrentMusicUrl() const { return current_music_url_; }
    // 当前播放曲目标题：优先用 MP3 的 ID3 标签，取不到才用下发时给的字符串。
    std::string GetCurrentMusicTitle() const;
    // 当前播放曲目歌手（ID3 里读到才有，否则空）。
    std::string GetCurrentMusicArtist() const;
    // 快进/快退（秒，可为负）。
    bool SkipMusic(int delta_seconds);
    bool IsMusicPlaying() const;
    bool IsMusicPaused() const;
    // 当前播放位置/总时长（秒）。
    int MusicPositionSeconds() const;
    int MusicDurationSeconds() const;
    // 当前播放队列中剩余（含正在播放）的曲目数。
    int MusicQueueLength() const;
    // 播放列表中第 index 首（0 起，越界取模）
    bool PlayMusicIndex(int index);
    // 队列快照 JSON：{"items":[{"index","title","url"}],"current_index","length","repeat"}
    std::string MusicQueueJson(int limit = 20) const;
    // 诊断：设备状态机状态名（idle/listening/speaking/connecting...）。
    const char* GetDeviceStateName() const;
    // 诊断：是否有因非 Idle 状态而延迟的待播请求。
    bool HasPendingMusic() const { return !pending_music_url_.empty(); }
    // 诊断：音乐 worker 是否忙（HTTP/解码未退出）。
    bool IsMusicBusy() const { return music_player_.IsBusy(); }

    // 循环模式，对齐小米音箱的「单曲循环 / 列表循环 / 顺序播放」。
    enum class MusicRepeatMode { kOff = 0, kList = 1, kOne = 2 };
    void SetMusicRepeatMode(MusicRepeatMode mode);
    MusicRepeatMode GetMusicRepeatMode() const { return music_repeat_mode_; }
    
    /**
     * Reset protocol resources (thread-safe)
     * Can be called from any task to release resources allocated after network connected
     * This includes closing audio channel, resetting protocol and ota objects
     */
    void ResetProtocol();

    // 立即触发一次 OTA 检查（调试用，通过 MCP self.ota_check 调用）。
    // 线程安全：内部通过 Schedule 切回主任务执行。
    void ForceOtaCheck();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::unique_ptr<Protocol> protocol_;
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    esp_timer_handle_t startup_wake_word_hint_timer_ = nullptr;
    esp_timer_handle_t pending_music_retry_timer_ = nullptr;
    DeviceStateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    // MQTT 显式指定的聆听模式（带参 StartListening 使用），否则回退 manual。
    ListeningMode pending_listening_mode_ = kListeningModeAutoStop;
    bool has_pending_listening_mode_ = false;
    AecMode aec_mode_ = kAecOff;
    std::string last_error_message_;
    std::string startup_wake_word_hint_message_;
    AudioService audio_service_;
    NotifyPlayer notify_player_;
    uint32_t notification_playback_id_ = 0;
    MusicPlayer music_player_;
    uint32_t music_playback_id_ = 0;
    // 播放列表（持久，索引式循环；不会被播放消费掉）。
    std::deque<std::string> music_queue_;
    // 与 music_queue_ 一一对应的曲目标题（可为空串表示未知），供 LLM 回答“正在播放什么”。
    std::deque<std::string> music_titles_;
    // 当前曲目在 music_queue_ 中的索引；-1 表示无当前曲。
    int music_index_ = -1;
    // 解析单曲标题：优先用显式标题参数，否则从 URL 兜底推一个可读名字。
    static std::string ResolveMusicTitle(const std::string& url, const std::string& explicit_title);
    // 播放历史（已播曲目 URL，最近的在队尾），用于「上一曲」。
    std::deque<std::string> music_history_;
    // 正在播放的曲目 URL（用于状态与续播）。
    std::string current_music_url_;
    // 正在播放的曲目标题（可为空）。
    std::string current_music_title_;
    // 播放历史上限，避免无限增长。
    static constexpr size_t kMusicHistoryMax = 20;
    // 因对话（聆听/TTS）打断而自动停止；回到空闲时从记录位置续播。
    bool music_paused_by_dialog_ = false;
    // 打断时记录的位置与曲目，用于回到空闲后续播。
    int music_resume_position_ = 0;
    std::string music_resume_url_;
    // 等待设备回到 Idle 后再播放的曲目（Speaking 期间收到播放请求时使用）。
    std::string pending_music_url_;
    // 防止 TryStartPendingMusic 在状态切换回调里递归触发。
    bool starting_pending_music_ = false;
    // 用户显式暂停（self.music.pause）；此标记存在时不自动恢复。
    bool music_user_paused_ = false;
    // 用户显式停止：worker 退出回调不得据此续播/循环（stop 只停当前曲、保留列表）。
    bool music_user_stopped_ = false;
    // 与 xz_core 同源的状态机（音乐让路/续播、上行策略都由它裁决）；这里只执行 action。
    xz::DeviceStateMachine xz_sm_;
    bool xz_uplink_ = false;               // 当前状态下是否应该上传麦克风（核心给）
    DeviceState xz_prev_state_ = kDeviceStateUnknown;
    // 已请求进入待机：等正在播报的道别 TTS 结束时（tts stop）强制回到 Idle 而非 Listening。
    bool standby_pending_ = false;
    // 循环模式：kOff 播完队列即停；kList 队列循环；kOne 单曲循环。
    // 默认整队循环（列表常驻）。
    MusicRepeatMode music_repeat_mode_ = MusicRepeatMode::kList;
    // 最近一次自然播完的曲目 URL（单曲循环时重新入队）。
    std::string finished_music_url_;
    std::unique_ptr<Ota> ota_;
    std::unique_ptr<class MqttControl> mqtt_control_;
    std::unique_ptr<CtlChannel> ctl_channel_;

    std::function<void(const std::string&)> mcp_broadcast_callback_;

    bool has_server_time_ = false;
    bool startup_completed_ = false;
    bool pending_startup_wake_word_hint_ = false;
    bool aborted_ = false;
    bool assets_version_checked_ = false;
    bool play_popup_on_listening_ = false;  // Flag to play popup sound after state changes to listening
    bool pending_listening_start_ = false;  // Waiting for playback to drain before starting listening (auto mode)
    // 连续音频发送失败计数：达到阈值后关闭音频通道，避免链路坏死拖垮主循环。
    int audio_send_failures_ = 0;
    static constexpr int kMaxConsecutiveAudioSendFailures = 3;
    int clock_ticks_ = 0;
    TaskHandle_t activation_task_handle_ = nullptr;


    // Event handlers
    void HandleStateChangedEvent();
    void HandleToggleChatEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void HandleNetworkConnectedEvent();
    void HandleAudioSendFailure();
    // 设备处于 Speaking/Listening 时先记录待播地址，回到 Idle 后再真正开始，
    // 避免音乐刚起播就被状态切换打断（TTS 播报“正在播放…”的常见场景）。
    void TryStartPendingMusic();
    // 待播请求存在时启用/停用周期重试定时器（避免依赖状态变化）。
    void ArmPendingMusicRetry();
    void DisarmPendingMusicRetry();
    void HandleNetworkDisconnectedEvent();
    void HandleActivationDoneEvent();
    void HandleWakeWordDetectedEvent();
    void ContinueOpenAudioChannel(ListeningMode mode);
    void BeginWakeWordInvoke(const std::string& wake_word);
    void ContinueWakeWordInvoke(const std::string& wake_word);
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void ShowStartupWakeWordHint();
    void HideStartupWakeWordHint();
    void StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles);
    void StopNotification();
    // 降低 WiFi 省电等级到 LOW_POWER；但存在旁路 MQTT 控制通道时保持
    // PERFORMANCE，否则 idle 的 WiFi 省电会造成 MQTT 大量丢包/失联。
    void DowngradeToLowPower();
    void HandleNotificationFinished(uint32_t playback_id, bool success);
    void HandleMusicFinished(uint32_t playback_id, bool success);
    // 播放列表中第 index 首（索引式循环，不消费列表）。返回是否成功起播。
    bool StartMusicAt(int index);
    // 列表播完/停止时的收尾（清屏、回低功耗）。
    void SetMusicIdleCleanup();
    // 实际启动指定 URL 的播放（主任务线程调用）。返回是否启动成功。
    bool StartMusicNow(const std::string& url);

    // Activation task (runs in background)
    void ActivationTask();

    // Helper methods
    void CheckAssetsVersion();
    void CheckNewVersion();
    // 定时检查 OTA（空闲态下），用于远程推送固件更新。
    void PeriodicOtaCheck();
    // 决定是否发起一次检查；force=true 时忽略空闲态与间隔限制。
    void RunOtaCheck(bool force);
    // 独立任务入口：在后台执行 HTTP 检查，避免阻塞主事件循环。
    static void OtaCheckTaskEntry(void* arg);
    void RunOtaCheckTask();
    // 独立任务入口：执行固件下载与写入，避免阻塞主事件循环。
    static void OtaUpgradeTaskEntry(void* arg);
    // 记录已开始升级，避免重复触发。
    bool ota_upgrade_started_ = false;
    // 是否有检查任务正在运行，避免并发请求。
    bool ota_check_in_progress_ = false;
    // 待升级的固件信息（由主任务写入，升级任务读取）。
    std::string ota_upgrade_url_;
    std::string ota_upgrade_version_;
    // 下次允许检查的时间戳（秒，单调时钟）。
    int64_t next_ota_check_seconds_ = 0;
    // 失败后的退避秒数，失败后退避翻倍。
    int ota_retry_backoff_seconds_ = 0;
    void InitializeProtocol();
    void ShowActivationCode(const std::string& code, const std::string& message);
    void SetListeningMode(ListeningMode mode);
    
    // State change handler called by state machine
    void OnStateChanged(DeviceState old_state, DeviceState new_state);
};


class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() {
        vTaskPrioritySet(NULL, original_priority_);
    }

private:
    BaseType_t original_priority_;
};

#endif // _APPLICATION_H_
