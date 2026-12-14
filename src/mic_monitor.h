#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace tah {

// DSP clipping detection thresholds (1-to-1 with v1.1.0)
constexpr int16_t kClipSampleThreshold = 31100;
constexpr double kRmsThresholdDbfs = -12.0;
constexpr double kClipRatioThreshold = 0.01;
constexpr double kClipDurationSec = 1.6;
constexpr double kAlertCooldownSec = 45.0;

constexpr wchar_t kClippingAlertTitle[] = L"Виявлено кліпінг мікрофона";
constexpr wchar_t kClippingAlertMessage[] =
    L"Мікрофон гарнітури перевантажений (кліпінг). "
    L"Рекомендовано перезапустити USB-донгл у Turtle Audio Hub.";

struct PcmAnalysis {
    double rms_dbfs = -120.0;
    double clip_ratio = 0.0;
    bool is_clipping = false;
};

enum class MicMonitorState {
    Disabled,
    PausedOffline,
    Searching,
    Monitoring,
    Reconnecting,
};

struct MicMonitorStatus {
    bool enabled = false;
    MicMonitorState state = MicMonitorState::Disabled;
    std::wstring state_label = L"Вимкнено";
    std::wstring device_name;
    int sample_rate = 0;
    std::wstring last_clip_at;
    double last_rms_dbfs = -120.0;
    double last_clip_ratio_pct = 0.0;
};

struct ClippingEvent {
    std::wstring title;
    std::wstring message;
    std::wstring timestamp;
    double rms_dbfs = -120.0;
    double clip_ratio_pct = 0.0;
};

// Pure DSP & matching helpers (exposed for unit tests).
PcmAnalysis analyze_pcm16_samples(const int16_t* samples, size_t count);
bool is_headset_mic_match(const std::wstring& device_name, const std::wstring& device_interface = L"");
std::optional<std::pair<UINT, std::wstring>> find_headset_mic_device();

class ClippingTracker {
public:
    explicit ClippingTracker(
        double required_duration_sec = kClipDurationSec,
        double cooldown_sec = kAlertCooldownSec);

    void reset();
    bool update(bool is_clipping, double chunk_duration_sec, double now_sec);

private:
    double required_duration_sec_;
    double cooldown_sec_;
    double continuous_sec_ = 0.0;
    bool has_last_alert_ = false;
    double last_alert_sec_ = 0.0;
};

class MicClippingMonitor {
public:
    MicClippingMonitor(
        bool enabled,
        std::function<void(const ClippingEvent&)> on_clipping = nullptr,
        std::function<void(const MicMonitorStatus&)> on_state_change = nullptr);
    ~MicClippingMonitor();

    MicClippingMonitor(const MicClippingMonitor&) = delete;
    MicClippingMonitor& operator=(const MicClippingMonitor&) = delete;

    void start();
    void stop();
    MicMonitorStatus set_enabled(bool enabled);
    void set_headset_online(bool online);
    void pause_for_reset(double seconds = 5.0, DWORD wait_closed_ms = 2000);
    MicMonitorStatus get_status();

private:
    static DWORD WINAPI thread_proc(LPVOID param);
    static double monotonic_sec();
    static std::wstring state_to_label(MicMonitorState st);

    void run_loop();
    bool should_capture();
    void update_idle_state();
    void set_state(
        MicMonitorState new_state,
        const std::wstring* dev_name = nullptr,
        const int* sample_rate = nullptr);
    void wait_interruptible(double seconds);
    bool capture_session(UINT dev_id, const std::wstring& dev_name);
    void fire_clipping_alert(double rms_dbfs, double clip_ratio);

    CRITICAL_SECTION lock_;
    HANDLE stop_event_ = nullptr;
    HANDLE wake_event_ = nullptr;
    HANDLE capture_idle_event_ = nullptr;
    HANDLE thread_ = nullptr;

    bool enabled_ = false;
    bool headset_online_ = false;
    double pause_until_sec_ = 0.0;

    std::function<void(const ClippingEvent&)> on_clipping_;
    std::function<void(const MicMonitorStatus&)> on_state_change_;
    ClippingTracker tracker_;

    MicMonitorState state_ = MicMonitorState::Disabled;
    std::wstring device_name_;
    int sample_rate_ = 0;
    std::wstring last_clip_at_;
    double last_rms_dbfs_ = -120.0;
    double last_clip_ratio_ = 0.0;
};

}  // namespace tah
