#include "mic_monitor.h"

#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <vector>

namespace tah {

namespace {

constexpr int kSampleRates[2] = {48000, 16000};
constexpr int kBufferCount = 4;
constexpr double kStallTimeoutSec = 2.5;
constexpr double kReconnectWaitSec = 4.0;
constexpr double kAlertBannerDurationSec = 20.0;

constexpr UINT kDrvQueryDeviceInterface = 0x080C;
constexpr UINT kDrvQueryDeviceInterfaceSize = 0x080D;

std::wstring to_lower_w(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return s;
}

}  // namespace

PcmAnalysis analyze_pcm16_samples(const int16_t* samples, size_t count) {
    PcmAnalysis out;
    if (!samples || count == 0) {
        return out;
    }

    double sum_sq = 0.0;
    size_t clipped = 0;
    size_t pos_run = 0;
    size_t neg_run = 0;
    size_t max_run = 0;

    constexpr int32_t kPos = kClipSampleThreshold;
    constexpr int32_t kNeg = -kClipSampleThreshold;

    for (size_t i = 0; i < count; ++i) {
        int32_t s = samples[i];
        sum_sq += static_cast<double>(s) * static_cast<double>(s);

        if (s >= kPos) {
            ++clipped;
            ++pos_run;
            neg_run = 0;
            if (pos_run > max_run) max_run = pos_run;
        } else if (s <= kNeg) {
            ++clipped;
            ++neg_run;
            pos_run = 0;
            if (neg_run > max_run) max_run = neg_run;
        } else {
            pos_run = 0;
            neg_run = 0;
        }
    }

    double rms = std::sqrt(sum_sq / static_cast<double>(count));
    if (rms <= 0.0) {
        out.rms_dbfs = -120.0;
    } else {
        out.rms_dbfs = 20.0 * std::log10(rms / 32768.0);
    }

    out.clip_ratio = static_cast<double>(clipped) / static_cast<double>(count);
    out.max_plateau_run = max_run;
    out.has_plateau = (max_run >= kClipPlateauMinRun);
    out.is_clipping =
        (out.rms_dbfs > kRmsThresholdDbfs) &&
        ((out.clip_ratio >= kClipRatioThreshold) || out.has_plateau);
    return out;
}

bool is_headset_mic_match(const std::wstring& device_name, const std::wstring& device_interface) {
    std::wstring name_low = to_lower_w(device_name);
    std::wstring iface_low = to_lower_w(device_interface);

    if (name_low.find(L"stealth 600") != std::wstring::npos ||
        name_low.find(L"turtle beach") != std::wstring::npos) {
        return true;
    }
    if (iface_low.find(L"vid_10f5") != std::wstring::npos) {
        return true;
    }
    return false;
}

std::optional<std::pair<UINT, std::wstring>> find_headset_mic_device() {
    UINT count = waveInGetNumDevs();
    for (UINT dev_id = 0; dev_id < count; ++dev_id) {
        WAVEINCAPSW caps = {};
        if (waveInGetDevCapsW(dev_id, &caps, sizeof(caps)) != MMSYSERR_NOERROR) {
            continue;
        }

        std::wstring iface_str;
        DWORD iface_size = 0;
        if (waveInMessage(
                reinterpret_cast<HWAVEIN>(static_cast<uintptr_t>(dev_id)),
                kDrvQueryDeviceInterfaceSize,
                reinterpret_cast<DWORD_PTR>(&iface_size),
                0) == MMSYSERR_NOERROR &&
            iface_size > 2) {
            size_t chars = (iface_size / sizeof(wchar_t)) + 2;
            std::vector<wchar_t> buf(chars, L'\0');
            if (waveInMessage(
                    reinterpret_cast<HWAVEIN>(static_cast<uintptr_t>(dev_id)),
                    kDrvQueryDeviceInterface,
                    reinterpret_cast<DWORD_PTR>(buf.data()),
                    iface_size) == MMSYSERR_NOERROR) {
                iface_str = buf.data();
            }
        }

        std::wstring pname(caps.szPname);
        if (is_headset_mic_match(pname, iface_str)) {
            return std::make_pair(dev_id, pname);
        }
    }
    return std::nullopt;
}

ClippingTracker::ClippingTracker(size_t window_frames, size_t trigger_frames, double cooldown_sec)
    : window_frames_(std::max<size_t>(1, window_frames)),
      trigger_frames_(std::max<size_t>(1, trigger_frames)),
      cooldown_sec_(cooldown_sec) {}

void ClippingTracker::reset() {
    window_.clear();
    clipped_in_window_ = 0;
}

bool ClippingTracker::update(bool is_clipping, double now_sec) {
    window_.push_back(is_clipping);
    if (is_clipping) {
        ++clipped_in_window_;
    }
    while (window_.size() > window_frames_) {
        if (window_.front()) {
            --clipped_in_window_;
        }
        window_.pop_front();
    }

    if (clipped_in_window_ < trigger_frames_) {
        return false;
    }

    if (has_last_alert_ && (now_sec - last_alert_sec_) < cooldown_sec_) {
        return false;
    }

    has_last_alert_ = true;
    last_alert_sec_ = now_sec;
    reset();
    return true;
}

MicClippingMonitor::MicClippingMonitor(
    bool enabled,
    std::function<void(const ClippingEvent&)> on_clipping,
    std::function<void(const MicMonitorStatus&)> on_state_change)
    : enabled_(enabled),
      on_clipping_(std::move(on_clipping)),
      on_state_change_(std::move(on_state_change)),
      state_(enabled ? MicMonitorState::PausedOffline : MicMonitorState::Disabled) {
    InitializeCriticalSection(&lock_);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    capture_idle_event_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);
}

MicClippingMonitor::~MicClippingMonitor() {
    stop();
    if (stop_event_) CloseHandle(stop_event_);
    if (wake_event_) CloseHandle(wake_event_);
    if (capture_idle_event_) CloseHandle(capture_idle_event_);
    DeleteCriticalSection(&lock_);
}

double MicClippingMonitor::monotonic_sec() {
    return static_cast<double>(GetTickCount64()) / 1000.0;
}

std::wstring MicClippingMonitor::state_to_label(MicMonitorState st) {
    switch (st) {
        case MicMonitorState::Disabled: return L"Вимкнено";
        case MicMonitorState::PausedOffline: return L"Пауза (гарнітура Offline)";
        case MicMonitorState::Searching: return L"Пошук мікрофона…";
        case MicMonitorState::Monitoring: return L"Активний";
        case MicMonitorState::Reconnecting: return L"Перепідключення…";
    }
    return L"Вимкнено";
}

void MicClippingMonitor::start() {
    EnterCriticalSection(&lock_);
    if (thread_ != nullptr) {
        LeaveCriticalSection(&lock_);
        return;
    }
    ResetEvent(stop_event_);
    thread_ = CreateThread(nullptr, 0, &thread_proc, this, 0, nullptr);
    LeaveCriticalSection(&lock_);
}

void MicClippingMonitor::stop() {
    SetEvent(stop_event_);
    SetEvent(wake_event_);

    HANDLE th = nullptr;
    EnterCriticalSection(&lock_);
    th = thread_;
    thread_ = nullptr;
    LeaveCriticalSection(&lock_);

    if (th) {
        WaitForSingleObject(th, 3000);
        CloseHandle(th);
    }
}

MicMonitorStatus MicClippingMonitor::set_enabled(bool enabled) {
    EnterCriticalSection(&lock_);
    enabled_ = enabled;
    if (!enabled_) {
        tracker_.reset();
        alert_banner_until_sec_ = 0.0;
        last_rms_dbfs_ = -120.0;
        last_clip_ratio_ = 0.0;
    }
    LeaveCriticalSection(&lock_);
    SetEvent(wake_event_);
    update_idle_state();
    return get_status();
}

void MicClippingMonitor::set_headset_online(bool online) {
    bool changed = false;
    EnterCriticalSection(&lock_);
    if (headset_online_ != online) {
        headset_online_ = online;
        changed = true;
        if (!online) {
            tracker_.reset();
            alert_banner_until_sec_ = 0.0;
            last_rms_dbfs_ = -120.0;
            last_clip_ratio_ = 0.0;
        }
    }
    LeaveCriticalSection(&lock_);

    if (changed) {
        SetEvent(wake_event_);
        update_idle_state();
    }
}

void MicClippingMonitor::pause_for_reset(double seconds, DWORD wait_closed_ms) {
    double target = monotonic_sec() + std::max(0.5, seconds);
    EnterCriticalSection(&lock_);
    if (target > pause_until_sec_) {
        pause_until_sec_ = target;
    }
    tracker_.reset();
    alert_banner_until_sec_ = 0.0;
    LeaveCriticalSection(&lock_);
    SetEvent(wake_event_);
    set_state(MicMonitorState::Reconnecting);
    if (wait_closed_ms > 0 && capture_idle_event_) {
        WaitForSingleObject(capture_idle_event_, wait_closed_ms);
    }
}

void MicClippingMonitor::clear_alert_banner() {
    EnterCriticalSection(&lock_);
    alert_banner_until_sec_ = 0.0;
    LeaveCriticalSection(&lock_);
}

MicMonitorStatus MicClippingMonitor::get_status() {
    MicMonitorStatus st;
    double now = monotonic_sec();
    EnterCriticalSection(&lock_);
    st.enabled = enabled_;
    st.state = state_;
    st.state_label = state_to_label(state_);
    st.device_name = device_name_;
    st.sample_rate = sample_rate_;
    st.last_clip_at = last_clip_at_;
    st.last_rms_dbfs = std::round(last_rms_dbfs_ * 10.0) / 10.0;
    st.last_clip_ratio_pct = std::round(last_clip_ratio_ * 10000.0) / 100.0;
    st.recent_clipped_frames = tracker_.clipped_count_in_window();
    st.clip_alert_active = enabled_ && (now < alert_banner_until_sec_);
    LeaveCriticalSection(&lock_);
    return st;
}

bool MicClippingMonitor::should_capture() {
    EnterCriticalSection(&lock_);
    bool ok = enabled_ && headset_online_ && (monotonic_sec() >= pause_until_sec_);
    LeaveCriticalSection(&lock_);
    return ok;
}

void MicClippingMonitor::update_idle_state() {
    MicMonitorState target = MicMonitorState::Disabled;
    bool apply = true;
    EnterCriticalSection(&lock_);
    if (!enabled_) {
        target = MicMonitorState::Disabled;
    } else if (monotonic_sec() < pause_until_sec_) {
        target = MicMonitorState::Reconnecting;
    } else if (!headset_online_) {
        target = MicMonitorState::PausedOffline;
    } else {
        apply = false;
    }
    LeaveCriticalSection(&lock_);

    if (apply) {
        set_state(target);
    }
}

void MicClippingMonitor::set_state(
    MicMonitorState new_state, const std::wstring* dev_name, const int* sample_rate) {
    bool changed = false;
    EnterCriticalSection(&lock_);
    if (state_ != new_state) {
        state_ = new_state;
        changed = true;
    }
    if (dev_name && device_name_ != *dev_name) {
        device_name_ = *dev_name;
        changed = true;
    }
    if (sample_rate && sample_rate_ != *sample_rate) {
        sample_rate_ = *sample_rate;
        changed = true;
    }
    LeaveCriticalSection(&lock_);

    if (changed && on_state_change_) {
        on_state_change_(get_status());
    }
}

void MicClippingMonitor::wait_interruptible(double seconds) {
    if (seconds <= 0.0) {
        return;
    }
    DWORD ms = static_cast<DWORD>(seconds * 1000.0);
    HANDLE handles[2] = {stop_event_, wake_event_};
    WaitForMultipleObjects(2, handles, FALSE, ms);
}

DWORD WINAPI MicClippingMonitor::thread_proc(LPVOID param) {
    static_cast<MicClippingMonitor*>(param)->run_loop();
    return 0;
}

void MicClippingMonitor::run_loop() {
    HANDLE wait_handles[2] = {stop_event_, wake_event_};
    const std::wstring empty_str;
    const int zero_rate = 0;

    while (WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
        EnterCriticalSection(&lock_);
        bool enabled = enabled_;
        bool online = headset_online_;
        double pause_rem = pause_until_sec_ - monotonic_sec();
        LeaveCriticalSection(&lock_);

        if (!enabled) {
            set_state(MicMonitorState::Disabled, &empty_str, &zero_rate);
            WaitForMultipleObjects(2, wait_handles, FALSE, 1000);
            continue;
        }

        if (pause_rem > 0.0) {
            set_state(MicMonitorState::Reconnecting, nullptr, &zero_rate);
            wait_interruptible(pause_rem);
            continue;
        }

        if (!online) {
            set_state(MicMonitorState::PausedOffline, nullptr, &zero_rate);
            WaitForMultipleObjects(2, wait_handles, FALSE, 1000);
            continue;
        }

        auto found = find_headset_mic_device();
        if (!found.has_value()) {
            set_state(MicMonitorState::Searching, &empty_str, &zero_rate);
            wait_interruptible(kReconnectWaitSec);
            continue;
        }

        bool device_failed = capture_session(found->first, found->second);
        if (device_failed &&
            WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0 &&
            should_capture()) {
            set_state(MicMonitorState::Reconnecting, nullptr, &zero_rate);
            wait_interruptible(kReconnectWaitSec);
        }
    }
}

bool MicClippingMonitor::capture_session(UINT dev_id, const std::wstring& dev_name) {
    if (capture_idle_event_) {
        ResetEvent(capture_idle_event_);
    }
    struct IdleGuard {
        HANDLE ev;
        ~IdleGuard() {
            if (ev) SetEvent(ev);
        }
    } idle_guard{capture_idle_event_};

    HANDLE h_wave_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!h_wave_event) {
        return true;
    }

    HWAVEIN h_wave_in = nullptr;
    int opened_rate = 0;

    for (int rate : kSampleRates) {
        WAVEFORMATEX wfx = {};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 1;
        wfx.nSamplesPerSec = static_cast<DWORD>(rate);
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = 2;
        wfx.nAvgBytesPerSec = static_cast<DWORD>(rate * 2);
        wfx.cbSize = 0;

        MMRESULT res = waveInOpen(
            &h_wave_in,
            dev_id,
            &wfx,
            reinterpret_cast<DWORD_PTR>(h_wave_event),
            0,
            CALLBACK_EVENT);
        if (res == MMSYSERR_NOERROR && h_wave_in != nullptr) {
            opened_rate = rate;
            break;
        }
    }

    if (!h_wave_in || opened_rate == 0) {
        CloseHandle(h_wave_event);
        return true;
    }

    int samples_per_chunk = std::max(320, (opened_rate * kChunkDurationMs) / 1000);
    DWORD chunk_bytes = static_cast<DWORD>(samples_per_chunk * 2);

    std::vector<std::vector<int16_t>> buffers(kBufferCount);
    std::vector<WAVEHDR> headers(kBufferCount);
    int prepared_count = 0;
    bool init_ok = true;

    for (int i = 0; i < kBufferCount; ++i) {
        buffers[i].resize(static_cast<size_t>(samples_per_chunk), 0);
        WAVEHDR& hdr = headers[i];
        hdr = {};
        hdr.lpData = reinterpret_cast<LPSTR>(buffers[i].data());
        hdr.dwBufferLength = chunk_bytes;
        if (waveInPrepareHeader(h_wave_in, &hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            init_ok = false;
            break;
        }
        ++prepared_count;
        if (waveInAddBuffer(h_wave_in, &hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            init_ok = false;
            break;
        }
    }

    bool device_failed = !init_ok;
    if (init_ok && waveInStart(h_wave_in) != MMSYSERR_NOERROR) {
        device_failed = true;
    }

    if (!device_failed) {
        EnterCriticalSection(&lock_);
        tracker_.reset();
        LeaveCriticalSection(&lock_);
        set_state(MicMonitorState::Monitoring, &dev_name, &opened_rate);

        double last_buf_ts = monotonic_sec();
        HANDLE wait_handles[3] = {h_wave_event, stop_event_, wake_event_};

        while (WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0 && should_capture()) {
            DWORD wait_res = WaitForMultipleObjects(3, wait_handles, FALSE, 450);
            if (WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0 || !should_capture()) {
                break;
            }

            bool processed_any = false;
            if (wait_res == WAIT_OBJECT_0) {
                for (int i = 0; i < kBufferCount; ++i) {
                    WAVEHDR& hdr = headers[i];
                    if ((hdr.dwFlags & WHDR_DONE) == 0) {
                        continue;
                    }
                    processed_any = true;
                    last_buf_ts = monotonic_sec();

                    DWORD recorded = std::min(hdr.dwBytesRecorded, chunk_bytes);
                    size_t sample_count = recorded / 2;
                    if (sample_count > 0) {
                        PcmAnalysis a = analyze_pcm16_samples(buffers[i].data(), sample_count);
                        bool fire_alert = false;

                        EnterCriticalSection(&lock_);
                        last_rms_dbfs_ = a.rms_dbfs;
                        last_clip_ratio_ = a.clip_ratio;
                        fire_alert = tracker_.update(a.is_clipping, monotonic_sec());
                        if (fire_alert) {
                            alert_banner_until_sec_ = monotonic_sec() + kAlertBannerDurationSec;
                        }
                        LeaveCriticalSection(&lock_);

                        if (fire_alert) {
                            fire_clipping_alert(a.rms_dbfs, a.clip_ratio);
                        }
                    }

                    if (WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0 || !should_capture()) {
                        break;
                    }

                    hdr.dwBytesRecorded = 0;
                    hdr.dwFlags &= ~static_cast<DWORD>(WHDR_DONE);
                    if (waveInAddBuffer(h_wave_in, &hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
                        device_failed = true;
                        break;
                    }
                }
            }

            if (device_failed) {
                break;
            }
            if (!processed_any && (monotonic_sec() - last_buf_ts) >= kStallTimeoutSec) {
                device_failed = true;
                break;
            }
        }
    }

    waveInStop(h_wave_in);
    waveInReset(h_wave_in);
    for (int i = 0; i < prepared_count; ++i) {
        waveInUnprepareHeader(h_wave_in, &headers[i], sizeof(WAVEHDR));
    }
    waveInClose(h_wave_in);
    CloseHandle(h_wave_event);
    return device_failed;
}

void MicClippingMonitor::fire_clipping_alert(double rms_dbfs, double clip_ratio) {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t ts_buf[16] = {};
    swprintf(ts_buf, sizeof(ts_buf) / sizeof(ts_buf[0]), L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    std::wstring now_label(ts_buf);

    EnterCriticalSection(&lock_);
    last_clip_at_ = now_label;
    LeaveCriticalSection(&lock_);

    ClippingEvent ev;
    ev.title = kClippingAlertTitle;
    ev.message = kClippingAlertMessage;
    ev.timestamp = now_label;
    ev.rms_dbfs = std::round(rms_dbfs * 10.0) / 10.0;
    ev.clip_ratio_pct = std::round(clip_ratio * 10000.0) / 100.0;

    if (on_clipping_) {
        on_clipping_(ev);
    }
    if (on_state_change_) {
        on_state_change_(get_status());
    }
}

}  // namespace tah
