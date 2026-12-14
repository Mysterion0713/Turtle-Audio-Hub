#include "config.h"
#include "dark_ui.h"
#include "gip_unlocker.h"
#include "hid_client.h"
#include "mic_monitor.h"
#include "tray.h"
#include "usb_tools.h"
#include "../res/resource.h"

#include <windows.h>
#include <commctrl.h>
#include <psapi.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kWindowClassName[] = L"TAH_Light_MainWindow";

constexpr UINT kWmStateUpdated = WM_APP + 10;
constexpr UINT kWmMicStatusUpdated = WM_APP + 11;
constexpr UINT kWmMicClippingAlert = WM_APP + 12;
constexpr UINT kWmActionCompleted = WM_APP + 13;
constexpr UINT kWmShowWindowReq = WM_APP + 14;
constexpr UINT kWmSelfTestDone = WM_APP + 15;
constexpr UINT kWmSelfTestNotify = WM_APP + 16;

constexpr UINT_PTR kTimerDebounceMic = 101;
constexpr UINT_PTR kTimerDebounceTones = 102;
constexpr UINT_PTR kTimerMicTelemetry = 103;
constexpr DWORD kDebounceMs = 200;
constexpr DWORD kMicTelemetryMs = 400;
constexpr ULONGLONG kTrayClickDebounceMs = 180;

constexpr DWORD kPollIntervalOnlineMs = 60000;
constexpr DWORD kPollIntervalReconnectMs = 5000;

enum ControlId : int {
    kCtrlRefreshBtn = 1002,
    kCtrlMicSlider = 1011,
    kCtrlTonesSlider = 1013,
    kCtrlEq1 = 1021,
    kCtrlEq2 = 1022,
    kCtrlEq3 = 1023,
    kCtrlEq4 = 1024,
    kCtrlClipSwitch = 1030,
    kCtrlRestartDongleBtn = 1032,
    kCtrlUsbPowerFixBtn = 1033,
    kCtrlAutostartSwitch = 1040,
};

enum class NoticeKind {
    Info,
    Success,
    Warn,
    Error,
};

struct ActionCompletion {
    bool is_restart = false;
    bool from_tray = false;
    tah::UsbActionResult result;
};

// Per-control hover tracker via Win32 SetWindowSubclass (zero flicker + hand cursor).
struct HoverSubclassState {
    bool hovered = false;
    bool tracking = false;
};

LRESULT CALLBACK hover_ctrl_subclass_proc(
    HWND hwnd,
    UINT msg,
    WPARAM wparam,
    LPARAM lparam,
    UINT_PTR subclass_id,
    DWORD_PTR ref_data) {
    auto* st = reinterpret_cast<HoverSubclassState*>(ref_data);
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_SETCURSOR:
            if (IsWindowEnabled(hwnd)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE:
            if (st && !st->tracking) {
                TRACKMOUSEEVENT tme = {};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
                st->tracking = true;
                if (!st->hovered) {
                    st->hovered = true;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            break;
        case WM_MOUSELEAVE:
            if (st) {
                st->tracking = false;
                if (st->hovered) {
                    st->hovered = false;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            break;
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, &hover_ctrl_subclass_proc, subclass_id);
            delete st;
            break;
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

void attach_hover_subclass(HWND ctrl, UINT_PTR uid, HoverSubclassState** out_ptr) {
    auto* st = new HoverSubclassState();
    if (out_ptr) {
        *out_ptr = st;
    }
    SetWindowSubclass(ctrl, &hover_ctrl_subclass_proc, uid, reinterpret_cast<DWORD_PTR>(st));
}

std::wstring format_short_mic_name(const std::wstring& raw_name) {
    std::wstring low = raw_name;
    for (wchar_t& ch : low) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    if (low.find(L"stealth 600x") != std::wstring::npos) {
        return L"Stealth 600X";
    }
    if (low.find(L"stealth 600") != std::wstring::npos) {
        return L"Stealth 600";
    }
    if (low.find(L"turtle beach") != std::wstring::npos) {
        return L"Turtle Beach";
    }
    std::wstring trimmed = raw_name;
    while (!trimmed.empty() && (trimmed.back() == L' ' || trimmed.back() == L'(' || trimmed.back() == L')')) {
        trimmed.pop_back();
    }
    if (trimmed.size() > 16) {
        trimmed.resize(16);
    }
    return trimmed.empty() ? L"Mic" : trimmed;
}

std::wstring format_mic_telemetry_line(const tah::MicMonitorStatus& st) {
    if (st.clip_alert_active) {
        return L"КЛІПІНГ! Перезапустіть донгл";
    }
    if (st.state == tah::MicMonitorState::Monitoring) {
        std::wstring dev_short = format_short_mic_name(st.device_name);
        int rms_int = static_cast<int>(std::lround(std::max(-99.0, std::min(0.0, st.last_rms_dbfs))));
        wchar_t buf[128] = {};
        swprintf(
            buf,
            sizeof(buf) / sizeof(buf[0]),
            L"Активний (%ls) • %d dBFS | clip %.1f%%",
            dev_short.c_str(),
            rms_int,
            st.last_clip_ratio_pct);
        return buf;
    }
    if (st.state == tah::MicMonitorState::PausedOffline) {
        return L"Пауза (Offline)";
    }
    return st.state_label;
}

std::wstring get_current_desktop_tag() {
    HDESK hdesk = GetThreadDesktop(GetCurrentThreadId());
    if (!hdesk) {
        return L"default";
    }
    DWORD needed = 0;
    GetUserObjectInformationW(hdesk, UOI_NAME, nullptr, 0, &needed);
    if (needed == 0) {
        return L"default";
    }
    std::vector<wchar_t> buf(needed / sizeof(wchar_t) + 2, L'\0');
    if (!GetUserObjectInformationW(hdesk, UOI_NAME, buf.data(), needed, &needed)) {
        return L"default";
    }
    std::wstring clean;
    for (wchar_t ch : std::wstring(buf.data())) {
        if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
            (ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-' || ch == L'.') {
            clean.push_back(ch);
        } else {
            clean.push_back(L'_');
        }
    }
    return clean.empty() ? L"default" : clean;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04X", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

class TahLightApp {
public:
    TahLightApp(HINSTANCE hinst, bool self_test, int self_test_timeout_sec)
        : hinst_(hinst),
          self_test_(self_test),
          self_test_timeout_sec_(self_test_timeout_sec),
          hid_client_([this]() { wake_poller(); }) {
        app_data_dir_ = tah::get_app_data_dir();
        ini_path_ = tah::get_ini_path(app_data_dir_);
        cfg_ = tah::load_config(ini_path_);
        autostart_enabled_ = tah::is_autostart_enabled();
        clip_status_label_ = cfg_.clipping_detector_enabled ? L"Пауза (Offline)" : L"Вимкнено";

        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        wake_poll_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        first_poll_done_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        card_brush_ = CreateSolidBrush(tah::theme::kCardBg);

        mic_monitor_ = std::make_unique<tah::MicClippingMonitor>(
            cfg_.clipping_detector_enabled,
            [this](const tah::ClippingEvent& ev) { on_mic_clipping(ev); },
            [this](const tah::MicMonitorStatus& st) { on_mic_status(st); });
    }

    ~TahLightApp() {
        shutdown();
        if (font_hero_) DeleteObject(font_hero_);
        if (font_title_) DeleteObject(font_title_);
        if (font_ui_) DeleteObject(font_ui_);
        if (font_ui_bold_) DeleteObject(font_ui_bold_);
        if (font_small_) DeleteObject(font_small_);
        if (card_brush_) DeleteObject(card_brush_);
        if (stop_event_) CloseHandle(stop_event_);
        if (wake_poll_event_) CloseHandle(wake_poll_event_);
        if (first_poll_done_) CloseHandle(first_poll_done_);
    }

    int run() {
        wm_taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");

        INITCOMMONCONTROLSEX icc = {};
        icc.dwSize = sizeof(icc);
        icc.dwICC = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
        InitCommonControlsEx(&icc);

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &TahLightApp::wnd_proc;
        wc.hInstance = hinst_;
        wc.hIcon = LoadIconW(hinst_, MAKEINTRESOURCEW(IDI_APP_ICON));
        wc.hIconSm = wc.hIcon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;  // Painted via double-buffered WM_PAINT
        wc.lpszClassName = kWindowClassName;

        if (!RegisterClassExW(&wc)) {
            return 1;
        }

        HDC hdc = GetDC(nullptr);
        dpi_ = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
        if (hdc) ReleaseDC(nullptr, hdc);
        if (dpi_ <= 0) dpi_ = 96;

        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
        RECT rc = {0, 0, sx(388), sx(570)};
        AdjustWindowRectEx(&rc, style, FALSE, 0);

        int win_w = rc.right - rc.left;
        int win_h = rc.bottom - rc.top;
        int screen_w = GetSystemMetrics(SM_CXSCREEN);
        int screen_h = GetSystemMetrics(SM_CYSCREEN);
        int pos_x = std::max(0, (screen_w - win_w) / 2);
        int pos_y = std::max(0, (screen_h - win_h) / 2);

        hwnd_ = CreateWindowExW(
            0,
            kWindowClassName,
            tah::kAppTitle,
            style,
            pos_x,
            pos_y,
            win_w,
            win_h,
            nullptr,
            nullptr,
            hinst_,
            this);
        if (!hwnd_) {
            return 1;
        }

        tah::apply_dark_window_frame(hwnd_);
        tray_.init(hwnd_);
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
        SetTimer(hwnd_, kTimerMicTelemetry, kMicTelemetryMs, nullptr);

        mic_monitor_->start();
        poller_thread_ = CreateThread(nullptr, 0, &TahLightApp::poller_thread_proc, this, 0, nullptr);

        if (self_test_) {
            selftest_thread_ =
                CreateThread(nullptr, 0, &TahLightApp::selftest_thread_proc, this, 0, nullptr);
        }

        MSG msg = {};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(hwnd_, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }

        shutdown();
        return self_test_ ? self_test_exit_code_.load() : static_cast<int>(msg.wParam);
    }

private:
    int sx(int px) const {
        return MulDiv(px, dpi_, 96);
    }

    void wake_poller() {
        if (wake_poll_event_) {
            SetEvent(wake_poll_event_);
        }
    }

    void shutdown() {
        bool expected = false;
        if (!quitting_.compare_exchange_strong(expected, true)) {
            return;
        }
        SetEvent(stop_event_);
        SetEvent(wake_poll_event_);

        if (mic_monitor_) {
            mic_monitor_->stop();
        }
        tray_.shutdown();

        if (poller_thread_) {
            WaitForSingleObject(poller_thread_, 2500);
            CloseHandle(poller_thread_);
            poller_thread_ = nullptr;
        }
        if (selftest_thread_) {
            WaitForSingleObject(selftest_thread_, 2000);
            CloseHandle(selftest_thread_);
            selftest_thread_ = nullptr;
        }
    }

    void create_fonts() {
        font_hero_ = tah::create_segoe_font(26, FW_BOLD, dpi_);
        font_title_ = tah::create_segoe_font(10, FW_SEMIBOLD, dpi_);
        font_ui_ = tah::create_segoe_font(9, FW_NORMAL, dpi_);
        font_ui_bold_ = tah::create_segoe_font(9, FW_SEMIBOLD, dpi_);
        font_small_ = tah::create_segoe_font(8, FW_NORMAL, dpi_);
    }

    HWND make_owner_button(
        const wchar_t* text, int x, int y, int w, int h, int id, HoverSubclassState** hover_slot) {
        HWND btn = CreateWindowExW(
            0,
            L"BUTTON",
            text,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            sx(x),
            sx(y),
            sx(w),
            sx(h),
            hwnd_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            hinst_,
            nullptr);
        if (btn) {
            SendMessageW(btn, WM_SETFONT, reinterpret_cast<WPARAM>(font_ui_bold_), TRUE);
            attach_hover_subclass(btn, static_cast<UINT_PTR>(id), hover_slot);
        }
        return btn;
    }

    void build_all_controls() {
        create_fonts();

        // Card 1: Refresh button (top-right inside Card 1)
        btn_refresh_ = make_owner_button(L"Оновити", 280, 22, 82, 26, kCtrlRefreshBtn, &hov_refresh_);

        // Card 2: Mic Monitor & Tones custom dark trackbars + 2x2 EQ buttons
        sld_mic_ = CreateWindowExW(
            0,
            TRACKBAR_CLASSW,
            L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
            sx(24),
            sx(176),
            sx(340),
            sx(26),
            hwnd_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCtrlMicSlider)),
            hinst_,
            nullptr);
        SendMessageW(sld_mic_, TBM_SETRANGE, TRUE, MAKELPARAM(0, 31));
        SendMessageW(sld_mic_, TBM_SETPOS, TRUE, 16);
        attach_hover_subclass(sld_mic_, kCtrlMicSlider, &hov_mic_slider_);

        sld_tones_ = CreateWindowExW(
            0,
            TRACKBAR_CLASSW,
            L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
            sx(24),
            sx(226),
            sx(340),
            sx(26),
            hwnd_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCtrlTonesSlider)),
            hinst_,
            nullptr);
        SendMessageW(sld_tones_, TBM_SETRANGE, TRUE, MAKELPARAM(0, 15));
        SendMessageW(sld_tones_, TBM_SETPOS, TRUE, 8);
        attach_hover_subclass(sld_tones_, kCtrlTonesSlider, &hov_tones_slider_);

        btn_eq_[0] = make_owner_button(L"1  Signature Sound", 26, 276, 164, 28, kCtrlEq1, &hov_eq_[0]);
        btn_eq_[1] = make_owner_button(L"2  Bass Boost", 198, 276, 164, 28, kCtrlEq2, &hov_eq_[1]);
        btn_eq_[2] = make_owner_button(L"3  Bass + Treble", 26, 310, 164, 28, kCtrlEq3, &hov_eq_[2]);
        btn_eq_[3] = make_owner_button(L"4  Vocal Boost", 198, 310, 164, 28, kCtrlEq4, &hov_eq_[3]);

        // Card 3: Clipping detector pill switch + USB action buttons
        sw_clip_ = make_owner_button(L"", 318, 370, 44, 22, kCtrlClipSwitch, &hov_clip_sw_);
        btn_restart_dongle_ = make_owner_button(
            L"Перезапустити донгл", 26, 404, 336, 28, kCtrlRestartDongleBtn, &hov_restart_);
        btn_usb_fix_ = make_owner_button(
            L"Вимкнути енергозбереження USB (фікс Windows)", 26, 438, 336, 28, kCtrlUsbPowerFixBtn, &hov_usbfix_);

        // Card 4: Autostart pill switch
        sw_autostart_ = make_owner_button(L"", 318, 526, 44, 22, kCtrlAutostartSwitch, &hov_autostart_sw_);

        set_audio_controls_enabled(false);
    }

    void set_audio_controls_enabled(bool enabled) {
        BOOL en = enabled ? TRUE : FALSE;
        EnableWindow(sld_mic_, en);
        EnableWindow(sld_tones_, en);
        for (HWND b : btn_eq_) {
            EnableWindow(b, en);
        }
    }

    void repaint_window() {
        if (hwnd_) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void apply_headset_state_to_ui(const tah::HeadsetState& st) {
        ui_state_ = st;
        bool online = (st.status == tah::HeadsetStatus::Online);

        set_audio_controls_enabled(online);

        ULONGLONG now = GetTickCount64();
        updating_controls_ = true;
        if (online) {
            if (st.mic_monitor.has_value() && now >= mic_interact_until_) {
                display_mic_val_ = *st.mic_monitor;
                SendMessageW(sld_mic_, TBM_SETPOS, TRUE, *st.mic_monitor);
            }
            if (st.tones.has_value() && now >= tones_interact_until_) {
                display_tones_val_ = *st.tones;
                SendMessageW(sld_tones_, TBM_SETPOS, TRUE, *st.tones);
            }
        } else {
            display_mic_val_.reset();
            display_tones_val_.reset();
        }
        updating_controls_ = false;

        for (HWND b : btn_eq_) {
            InvalidateRect(b, nullptr, FALSE);
        }
        InvalidateRect(sld_mic_, nullptr, FALSE);
        InvalidateRect(sld_tones_, nullptr, FALSE);
        repaint_window();

        tray_.update_state(st);
    }

    void set_notice(const std::wstring& msg, NoticeKind kind = NoticeKind::Info) {
        notice_text_ = msg;
        notice_kind_ = kind;
        repaint_window();
    }

    void show_window() {
        if (!hwnd_ || quitting_.load()) return;
        if (IsIconic(hwnd_)) {
            ShowWindow(hwnd_, SW_RESTORE);
        } else {
            ShowWindow(hwnd_, SW_SHOW);
        }
        SetForegroundWindow(hwnd_);
        tah::apply_dark_window_frame(hwnd_);
        SetTimer(hwnd_, kTimerMicTelemetry, kMicTelemetryMs, nullptr);
        refresh_mic_telemetry(true);
        repaint_window();
    }

    void hide_window() {
        if (!hwnd_ || quitting_.load()) return;
        KillTimer(hwnd_, kTimerMicTelemetry);
        ShowWindow(hwnd_, SW_HIDE);
        EmptyWorkingSet(GetCurrentProcess());
    }

    void refresh_mic_telemetry(bool suppress_invalidate = false) {
        if (!mic_monitor_) return;
        auto st = mic_monitor_->get_status();
        std::wstring line = format_mic_telemetry_line(st);
        bool changed = (clip_state_ != st.state) ||
                       (clip_alert_active_ != st.clip_alert_active) ||
                       (clip_status_label_ != line);
        clip_state_ = st.state;
        clip_alert_active_ = st.clip_alert_active;
        clip_status_label_ = std::move(line);
        if (changed && !suppress_invalidate && hwnd_ && IsWindowVisible(hwnd_)) {
            RECT rc = {sx(22), sx(380), sx(314), sx(402)};
            InvalidateRect(hwnd_, &rc, FALSE);
        }
    }

    void toggle_window() {
        if (!hwnd_ || quitting_.load()) return;
        if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
            hide_window();
        } else {
            show_window();
        }
    }

    void paint_main_window(HDC paint_dc) {
        RECT client = {};
        GetClientRect(hwnd_, &client);
        int cw = client.right - client.left;
        int ch = client.bottom - client.top;
        if (cw <= 0 || ch <= 0) return;

        tah::DibCanvas canvas(paint_dc, cw, ch);
        if (!canvas.valid()) return;

        canvas.clear(tah::theme::kWindowBg);

        const float card_r = static_cast<float>(sx(10));
        auto draw_card = [&](int x, int y, int w, int h) {
            canvas.fill_rounded_rect(
                static_cast<float>(sx(x)),
                static_cast<float>(sx(y)),
                static_cast<float>(sx(w)),
                static_cast<float>(sx(h)),
                card_r,
                tah::theme::kCardBg,
                tah::theme::kCardBorder,
                1.0f);
        };

        // 4 flat rounded dark cards
        draw_card(14, 12, 360, 122);   // Card 1: Status & Battery
        draw_card(14, 146, 360, 202);  // Card 2: Audio & EQ
        draw_card(14, 360, 360, 144);  // Card 3: Mic protection & USB tools
        draw_card(14, 516, 360, 42);   // Card 4: Autostart footer

        // --- Card 1 content ---
        bool online = (ui_state_.status == tah::HeadsetStatus::Online);
        COLORREF dot_col = tah::theme::kBatCrit;
        std::wstring status_text = ui_state_.status_label;
        if (online) {
            dot_col = tah::theme::kBatGood;
        } else if (ui_state_.status == tah::HeadsetStatus::Offline) {
            dot_col = tah::theme::kBatWarn;
        } else if (ui_state_.xbox_gip_mode) {
            status_text = L"Донгл (Xbox GIP)";
            dot_col = tah::theme::kBatWarn;
        }

        // Status pill
        canvas.fill_rounded_rect(
            static_cast<float>(sx(26)),
            static_cast<float>(sx(23)),
            static_cast<float>(sx(158)),
            static_cast<float>(sx(24)),
            static_cast<float>(sx(12)),
            tah::theme::kBtnNormal,
            tah::theme::kCardBorder,
            1.0f);
        canvas.fill_circle(
            static_cast<float>(sx(38)),
            static_cast<float>(sx(35)),
            static_cast<float>(sx(4)),
            dot_col);
        canvas.draw_text(
            status_text,
            {sx(48), sx(23), sx(178), sx(47)},
            font_ui_bold_,
            tah::theme::kTextPrimary,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        // Hero battery readout
        std::wstring bat_str =
            (online && ui_state_.battery.has_value())
                ? (std::to_wstring(*ui_state_.battery) + L"%")
                : L"--%";
        canvas.draw_text(
            bat_str,
            {sx(26), sx(53), sx(152), sx(100)},
            font_hero_,
            online ? tah::theme::kTextPrimary : tah::theme::kTextDim,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        // Right-aligned device & firmware info
        std::wstring dev_title =
            ui_state_.device_name.empty() ? L"Stealth 600 Gen 2 USB" : ui_state_.device_name;
        if (dev_title.size() > 28) {
            dev_title = L"Stealth 600 Gen 2";
        }
        std::wstring dfw = ui_state_.dongle_fw.empty() ? L"—" : tah::utf8_to_wide(ui_state_.dongle_fw);
        std::wstring hfw = ui_state_.headset_fw.empty() ? L"—" : tah::utf8_to_wide(ui_state_.headset_fw);
        std::wstring fw_str = L"Донгл: " + dfw + L"  •  Гарнітура: " + hfw;

        canvas.draw_text(
            dev_title,
            {sx(154), sx(58), sx(362), sx(76)},
            font_ui_bold_,
            tah::theme::kTextPrimary,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        canvas.draw_text(
            fw_str,
            {sx(144), sx(78), sx(362), sx(96)},
            font_small_,
            tah::theme::kTextMuted,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        // Custom flat rounded battery bar (#262C36 track, #22C55E >20%, #EAB308 11..20%, #EF4444 <=10%)
        float bar_x = static_cast<float>(sx(26));
        float bar_y = static_cast<float>(sx(110));
        float bar_w = static_cast<float>(sx(336));
        float bar_h = static_cast<float>(sx(10));
        float bar_r = bar_h * 0.5f;
        canvas.fill_rounded_rect(bar_x, bar_y, bar_w, bar_h, bar_r, tah::theme::kBatTrack);
        if (online && ui_state_.battery.has_value()) {
            int lvl = std::max(0, std::min(100, *ui_state_.battery));
            if (lvl > 0) {
                COLORREF fill_col = tah::theme::kBatGood;
                if (lvl <= 10) {
                    fill_col = tah::theme::kBatCrit;
                } else if (lvl <= 20) {
                    fill_col = tah::theme::kBatWarn;
                }
                float fill_w = std::max(bar_h, bar_w * (static_cast<float>(lvl) / 100.0f));
                canvas.fill_rounded_rect(bar_x, bar_y, fill_w, bar_h, bar_r, fill_col);
            }
        }

        // --- Card 2 content ---
        canvas.draw_text(
            L"Mic Monitor (0–31)",
            {sx(26), sx(156), sx(280), sx(174)},
            font_ui_bold_,
            online ? tah::theme::kTextPrimary : tah::theme::kTextMuted,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        std::wstring mic_val_str =
            (online && display_mic_val_.has_value()) ? std::to_wstring(*display_mic_val_) : L"--";
        canvas.draw_text(
            mic_val_str,
            {sx(300), sx(156), sx(362), sx(174)},
            font_ui_bold_,
            online ? tah::theme::kAccent : tah::theme::kTextDim,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        canvas.draw_text(
            L"Гучність сигналів / Tones (0–15)",
            {sx(26), sx(206), sx(280), sx(224)},
            font_ui_bold_,
            online ? tah::theme::kTextPrimary : tah::theme::kTextMuted,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        std::wstring tones_val_str =
            (online && display_tones_val_.has_value()) ? std::to_wstring(*display_tones_val_) : L"--";
        canvas.draw_text(
            tones_val_str,
            {sx(300), sx(206), sx(362), sx(224)},
            font_ui_bold_,
            online ? tah::theme::kAccent : tah::theme::kTextDim,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        canvas.draw_text(
            L"EQ PRESET",
            {sx(26), sx(256), sx(200), sx(272)},
            font_small_,
            tah::theme::kTextMuted,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        // --- Card 3 content ---
        canvas.draw_text(
            L"Детектор кліпінгу мікрофона",
            {sx(26), sx(366), sx(306), sx(384)},
            font_ui_bold_,
            tah::theme::kTextPrimary,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        COLORREF clip_col = tah::theme::kTextMuted;
        HFONT clip_font = font_small_;
        if (clip_alert_active_) {
            clip_col = tah::theme::kBatCrit;
            clip_font = font_ui_bold_;
        } else if (clip_state_ == tah::MicMonitorState::Monitoring) {
            clip_col = tah::theme::kAccent;
        }
        canvas.draw_text(
            clip_status_label_,
            {sx(26), sx(383), sx(312), sx(400)},
            clip_font,
            clip_col,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        COLORREF notice_col = tah::theme::kTextMuted;
        if (notice_kind_ == NoticeKind::Success) notice_col = tah::theme::kBatGood;
        else if (notice_kind_ == NoticeKind::Warn) notice_col = tah::theme::kBatWarn;
        else if (notice_kind_ == NoticeKind::Error) notice_col = tah::theme::kBatCrit;

        canvas.draw_text(
            notice_text_,
            {sx(26), sx(471), sx(362), sx(500)},
            font_small_,
            notice_col,
            DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);

        // --- Card 4 content ---
        canvas.draw_text(
            L"Автозапуск із Windows",
            {sx(26), sx(516), sx(240), sx(558)},
            font_ui_bold_,
            tah::theme::kTextPrimary,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        canvas.draw_text(
            L"v1.1.0",
            {sx(242), sx(516), sx(308), sx(558)},
            font_small_,
            tah::theme::kTextDim,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        canvas.blit_to(paint_dc, 0, 0);
    }

    void toggle_clipping_detector() {
        cfg_.clipping_detector_enabled = !cfg_.clipping_detector_enabled;
        tah::save_config(cfg_, ini_path_);
        auto st = mic_monitor_->set_enabled(cfg_.clipping_detector_enabled);
        clip_state_ = st.state;
        clip_alert_active_ = st.clip_alert_active;
        clip_status_label_ = format_mic_telemetry_line(st);
        InvalidateRect(sw_clip_, nullptr, FALSE);
        repaint_window();
    }

    void toggle_autostart() {
        autostart_enabled_ = tah::set_autostart_enabled(!autostart_enabled_);
        InvalidateRect(sw_autostart_, nullptr, FALSE);
    }

    // Async worker dispatchers
    void trigger_manual_refresh() {
        if (refresh_busy_.exchange(true)) {
            return;
        }
        EnableWindow(btn_refresh_, FALSE);
        InvalidateRect(btn_refresh_, nullptr, FALSE);
        set_notice(L"Оновлення стану гарнітури…", NoticeKind::Info);
        HANDLE th = CreateThread(nullptr, 0, &TahLightApp::refresh_worker_proc, this, 0, nullptr);
        if (th) {
            CloseHandle(th);
        } else {
            refresh_busy_.store(false);
            EnableWindow(btn_refresh_, TRUE);
            InvalidateRect(btn_refresh_, nullptr, FALSE);
        }
    }

    void trigger_hid_write(int kind, int value) {
        struct WriteArg {
            TahLightApp* app;
            int kind;  // 1=mic, 2=tones, 3=eq
            int value;
        };
        auto* arg = new WriteArg{this, kind, value};
        HANDLE th = CreateThread(
            nullptr,
            0,
            [](LPVOID p) -> DWORD {
                std::unique_ptr<WriteArg> a(static_cast<WriteArg*>(p));
                bool ok = false;
                if (a->kind == 1) {
                    ok = a->app->hid_client_.set_mic_monitor(a->value);
                } else if (a->kind == 2) {
                    ok = a->app->hid_client_.set_tones(a->value);
                } else if (a->kind == 3) {
                    ok = a->app->hid_client_.set_eq_preset(a->value);
                }
                if (ok && a->app->hwnd_ && !a->app->quitting_.load()) {
                    auto* snap = new tah::HeadsetState(a->app->hid_client_.get_cached_state());
                    if (!PostMessageW(a->app->hwnd_, kWmStateUpdated, 0, reinterpret_cast<LPARAM>(snap))) {
                        delete snap;
                    }
                }
                return 0;
            },
            arg,
            0,
            nullptr);
        if (th) {
            CloseHandle(th);
        } else {
            delete arg;
        }
    }

    void trigger_restart_dongle(bool from_tray) {
        if (usb_action_busy_.exchange(true)) {
            set_notice(L"Операція з USB вже виконується. Зачекайте кілька секунд.", NoticeKind::Warn);
            return;
        }
        clip_alert_active_ = false;
        if (mic_monitor_) {
            mic_monitor_->clear_alert_banner();
        }
        EnableWindow(btn_restart_dongle_, FALSE);
        EnableWindow(btn_usb_fix_, FALSE);
        InvalidateRect(btn_restart_dongle_, nullptr, FALSE);
        InvalidateRect(btn_usb_fix_, nullptr, FALSE);
        set_notice(L"Перезапуск USB-донгла (підтвердіть UAC)…", NoticeKind::Info);

        struct RestartArg {
            TahLightApp* app;
            bool from_tray;
        };
        auto* arg = new RestartArg{this, from_tray};
        HANDLE th = CreateThread(
            nullptr,
            0,
            [](LPVOID p) -> DWORD {
                std::unique_ptr<RestartArg> a(static_cast<RestartArg*>(p));
                // Synchronously close waveIn, flush any active HID I/O, and drop cached GIP handles
                // BEFORE invoking the elevated USB reset helper.
                a->app->mic_monitor_->pause_for_reset(6.0, 2000);
                a->app->hid_client_.reset_connection();
                tah::AirohaGipUnlocker::instance().release_active_gip();

                auto* done = new ActionCompletion();
                done->is_restart = true;
                done->from_tray = a->from_tray;
                done->result = tah::restart_dongle(a->app->app_data_dir_);

                if (!done->result.ok) {
                    a->app->mic_monitor_->pause_for_reset(0.5, 0);
                } else {
                    HANDLE rth = CreateThread(
                        nullptr,
                        0,
                        [](LPVOID rp) -> DWORD {
                            auto* app = static_cast<TahLightApp*>(rp);
                            if (WaitForSingleObject(app->stop_event_, 2800) != WAIT_OBJECT_0) {
                                app->do_poll_and_post(true);
                                app->wake_poller();
                            }
                            return 0;
                        },
                        a->app,
                        0,
                        nullptr);
                    if (rth) CloseHandle(rth);
                }

                if (a->app->hwnd_ && !a->app->quitting_.load()) {
                    if (!PostMessageW(a->app->hwnd_, kWmActionCompleted, 0, reinterpret_cast<LPARAM>(done))) {
                        delete done;
                    }
                } else {
                    delete done;
                }
                return 0;
            },
            arg,
            0,
            nullptr);
        if (th) {
            CloseHandle(th);
        } else {
            delete arg;
            usb_action_busy_.store(false);
            EnableWindow(btn_restart_dongle_, TRUE);
            EnableWindow(btn_usb_fix_, TRUE);
        }
    }

    void trigger_usb_power_fix() {
        if (usb_action_busy_.exchange(true)) {
            set_notice(L"Операція з USB вже виконується. Зачекайте кілька секунд.", NoticeKind::Warn);
            return;
        }
        EnableWindow(btn_restart_dongle_, FALSE);
        EnableWindow(btn_usb_fix_, FALSE);
        InvalidateRect(btn_restart_dongle_, nullptr, FALSE);
        InvalidateRect(btn_usb_fix_, nullptr, FALSE);
        set_notice(L"Застосування фіксу енергозбереження USB (підтвердіть UAC)…", NoticeKind::Info);

        HANDLE th = CreateThread(
            nullptr,
            0,
            [](LPVOID p) -> DWORD {
                auto* app = static_cast<TahLightApp*>(p);
                auto* done = new ActionCompletion();
                done->is_restart = false;
                done->from_tray = false;
                done->result = tah::disable_usb_power_saving(app->app_data_dir_);

                if (app->hwnd_ && !app->quitting_.load()) {
                    if (!PostMessageW(app->hwnd_, kWmActionCompleted, 0, reinterpret_cast<LPARAM>(done))) {
                        delete done;
                    }
                } else {
                    delete done;
                }
                return 0;
            },
            this,
            0,
            nullptr);
        if (th) {
            CloseHandle(th);
        } else {
            usb_action_busy_.store(false);
            EnableWindow(btn_restart_dongle_, TRUE);
            EnableWindow(btn_usb_fix_, TRUE);
        }
    }

    tah::HeadsetState do_poll_and_post(bool force_full) {
        tah::HeadsetState st = hid_client_.poll_state(force_full);
        SetEvent(first_poll_done_);
        mic_monitor_->set_headset_online(st.status == tah::HeadsetStatus::Online);

        if (hwnd_ && !quitting_.load()) {
            auto* copy = new tah::HeadsetState(st);
            if (!PostMessageW(hwnd_, kWmStateUpdated, 0, reinterpret_cast<LPARAM>(copy))) {
                delete copy;
            }
        }
        return st;
    }

    static DWORD WINAPI refresh_worker_proc(LPVOID param) {
        auto* app = static_cast<TahLightApp*>(param);
        app->do_poll_and_post(true);
        app->refresh_busy_.store(false);
        if (app->hwnd_ && !app->quitting_.load()) {
            PostMessageW(app->hwnd_, kWmStateUpdated, 1, 0);
        }
        return 0;
    }

    static DWORD WINAPI poller_thread_proc(LPVOID param) {
        auto* app = static_cast<TahLightApp*>(param);
        tah::HeadsetStatus last_status = tah::HeadsetStatus::NoDongle;
        {
            auto st = app->do_poll_and_post(true);
            last_status = st.status;
            EmptyWorkingSet(GetCurrentProcess());
        }

        HANDLE handles[2] = {app->stop_event_, app->wake_poll_event_};
        while (!app->quitting_.load()) {
            DWORD wait_ms = (last_status == tah::HeadsetStatus::Online)
                ? kPollIntervalOnlineMs
                : kPollIntervalReconnectMs;
            DWORD res = WaitForMultipleObjects(2, handles, FALSE, wait_ms);
            if (res == WAIT_OBJECT_0 || app->quitting_.load()) {
                break;
            }
            bool is_disconnected = (last_status != tah::HeadsetStatus::Online);
            auto st = app->do_poll_and_post(is_disconnected);
            last_status = st.status;
        }
        return 0;
    }

    static DWORD WINAPI selftest_thread_proc(LPVOID param) {
        auto* app = static_cast<TahLightApp*>(param);
        DWORD total_timeout_ms = static_cast<DWORD>(std::max(3, app->self_test_timeout_sec_)) * 1000;
        ULONGLONG hard_deadline = GetTickCount64() + total_timeout_ms;

        ULONGLONG now = GetTickCount64();
        DWORD poll_wait = (hard_deadline > now + 2000) ? static_cast<DWORD>(hard_deadline - now - 2000) : 1000;
        WaitForSingleObject(app->first_poll_done_, std::min<DWORD>(poll_wait, 7000));
        Sleep(250);

        auto st = app->hid_client_.get_cached_state();
        auto parent_usb = tah::find_parent_dongle_instance_id();
        auto gip_diag = tah::AirohaGipUnlocker::instance().get_diagnostics();

        // Exercise waveIn mic monitor start -> active (capture >=2 200ms frames) -> pause offline -> restore.
        bool orig_clip_enabled = app->cfg_.clipping_detector_enabled;
        app->mic_monitor_->set_enabled(true);
        app->mic_monitor_->set_headset_online(true);
        Sleep(650);
        auto mic_active_st = app->mic_monitor_->get_status();

        app->mic_monitor_->set_headset_online(false);
        Sleep(250);
        auto mic_paused_st = app->mic_monitor_->get_status();
        app->mic_monitor_->set_enabled(orig_clip_enabled);
        app->mic_monitor_->set_headset_online(st.status == tah::HeadsetStatus::Online);

        // Verify native Windows Shell_NotifyIconW NIF_INFO balloon notification returns TRUE (err=0).
        bool tray_notify_ok = (SendMessageW(app->hwnd_, kWmSelfTestNotify, 0, 0) != 0);
        DWORD tray_notify_err = app->tray_.last_notify_error();

        // Verify close-to-tray hides window without exiting.
        bool vis_initial = IsWindowVisible(app->hwnd_) != FALSE;
        PostMessageW(app->hwnd_, WM_CLOSE, 0, 0);
        Sleep(220);
        bool hidden_on_close = (IsWindowVisible(app->hwnd_) == FALSE);

        // Verify single LMB click on tray (NOTIFYICON_VERSION_4 sends LBUTTONDOWN + LBUTTONUP + NIN_SELECT)
        // opens the window ONCE and keeps it open (no double-toggle bug!).
        PostMessageW(app->hwnd_, tah::kWmTrayIcon, 0, WM_LBUTTONDOWN);
        PostMessageW(app->hwnd_, tah::kWmTrayIcon, 0, WM_LBUTTONUP);
        PostMessageW(app->hwnd_, tah::kWmTrayIcon, 0, NIN_SELECT);
        Sleep(220);
        bool tray_single_click_opens = (IsWindowVisible(app->hwnd_) != FALSE);

        // Verify second single LMB click hides it cleanly.
        PostMessageW(app->hwnd_, tah::kWmTrayIcon, 0, WM_LBUTTONUP);
        PostMessageW(app->hwnd_, tah::kWmTrayIcon, 0, NIN_SELECT);
        Sleep(220);
        bool tray_single_click_hides = (IsWindowVisible(app->hwnd_) == FALSE);

        // Restore via tray single-click again.
        PostMessageW(app->hwnd_, tah::kWmTrayIcon, 0, WM_LBUTTONUP);
        Sleep(220);
        bool restored_ok = (IsWindowVisible(app->hwnd_) != FALSE);

        EmptyWorkingSet(GetCurrentProcess());
        Sleep(100);

        PROCESS_MEMORY_COUNTERS_EX pmc = {};
        pmc.cb = sizeof(pmc);
        GetProcessMemoryInfo(
            GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
        double working_set_mb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
        double private_mb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);

        std::string status_str =
            (st.status == tah::HeadsetStatus::Online)
                ? "online"
                : (st.status == tah::HeadsetStatus::Offline ? "offline" : "no_dongle");

        char buf[4096] = {};
        std::snprintf(
            buf,
            sizeof(buf),
            "{\n"
            "  \"ok\": true,\n"
            "  \"status\": \"%s\",\n"
            "  \"pid_hex\": \"0x%04X\",\n"
            "  \"device_name\": \"%s\",\n"
            "  \"battery\": %s,\n"
            "  \"dongle_fw\": \"%s\",\n"
            "  \"headset_fw\": \"%s\",\n"
            "  \"mic_monitor\": %s,\n"
            "  \"tones\": %s,\n"
            "  \"eq_preset\": %s,\n"
            "  \"xbox_gip_mode\": %s,\n"
            "  \"gip_registered\": %s,\n"
            "  \"gip_raw_events\": %s,\n"
            "  \"parent_dongle_instance_id\": \"%s\",\n"
            "  \"mic_test_active_state\": \"%s\",\n"
            "  \"mic_test_device\": \"%s\",\n"
            "  \"mic_test_sample_rate\": %d,\n"
            "  \"mic_test_rms_dbfs\": %.1f,\n"
            "  \"mic_test_clip_ratio_pct\": %.2f,\n"
            "  \"mic_test_paused_state\": \"%s\",\n"
            "  \"tray_initialized\": %s,\n"
            "  \"tray_notify_ok\": %s,\n"
            "  \"tray_notify_error\": %lu,\n"
            "  \"window_visible_initial\": %s,\n"
            "  \"window_hidden_on_close\": %s,\n"
            "  \"tray_single_click_opens\": %s,\n"
            "  \"tray_single_click_hides\": %s,\n"
            "  \"window_restored_from_tray\": %s,\n"
            "  \"working_set_mb\": %.2f,\n"
            "  \"private_bytes_mb\": %.2f\n"
            "}\n",
            status_str.c_str(),
            st.pid,
            json_escape(tah::wide_to_utf8(st.device_name)).c_str(),
            st.battery.has_value() ? std::to_string(*st.battery).c_str() : "null",
            json_escape(st.dongle_fw).c_str(),
            json_escape(st.headset_fw).c_str(),
            st.mic_monitor.has_value() ? std::to_string(*st.mic_monitor).c_str() : "null",
            st.tones.has_value() ? std::to_string(*st.tones).c_str() : "null",
            st.eq_preset.has_value() ? std::to_string(*st.eq_preset).c_str() : "null",
            st.xbox_gip_mode ? "true" : "false",
            gip_diag.registered ? "true" : "false",
            gip_diag.raw_events_subscribed ? "true" : "false",
            json_escape(parent_usb.has_value() ? tah::wide_to_utf8(*parent_usb) : "").c_str(),
            json_escape(tah::wide_to_utf8(mic_active_st.state_label)).c_str(),
            json_escape(tah::wide_to_utf8(mic_active_st.device_name)).c_str(),
            mic_active_st.sample_rate,
            mic_active_st.last_rms_dbfs,
            mic_active_st.last_clip_ratio_pct,
            json_escape(tah::wide_to_utf8(mic_paused_st.state_label)).c_str(),
            app->tray_.is_initialized() ? "true" : "false",
            tray_notify_ok ? "true" : "false",
            static_cast<unsigned long>(tray_notify_err),
            vis_initial ? "true" : "false",
            hidden_on_close ? "true" : "false",
            tray_single_click_opens ? "true" : "false",
            tray_single_click_hides ? "true" : "false",
            restored_ok ? "true" : "false",
            working_set_mb,
            private_mb);

        std::wstring report_path = app->app_data_dir_ + L"\\selftest_light.json";
        HANDLE hf = CreateFileW(
            report_path.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hf, buf, static_cast<DWORD>(std::strlen(buf)), &written, nullptr);
            CloseHandle(hf);
        }

        bool all_ui_ok = tray_notify_ok && tray_single_click_opens && tray_single_click_hides &&
                         hidden_on_close && restored_ok;
        app->self_test_exit_code_.store(all_ui_ok ? 0 : 2);
        PostMessageW(app->hwnd_, kWmSelfTestDone, 0, 0);
        return 0;
    }

    void on_mic_clipping(const tah::ClippingEvent& ev) {
        if (!hwnd_ || quitting_.load()) return;
        auto* copy = new tah::ClippingEvent(ev);
        if (!PostMessageW(hwnd_, kWmMicClippingAlert, 0, reinterpret_cast<LPARAM>(copy))) {
            delete copy;
        }
    }

    void on_mic_status(const tah::MicMonitorStatus& st) {
        if (!hwnd_ || quitting_.load()) return;
        auto* copy = new tah::MicMonitorStatus(st);
        if (!PostMessageW(hwnd_, kWmMicStatusUpdated, 0, reinterpret_cast<LPARAM>(copy))) {
            delete copy;
        }
    }

    LRESULT handle_message(UINT msg, WPARAM wparam, LPARAM lparam) {
        if (wm_taskbar_created_ != 0 && msg == wm_taskbar_created_) {
            tray_.readd_icon();
            return 0;
        }

        switch (msg) {
            case WM_CREATE:
                build_all_controls();
                return 0;

            case WM_ERASEBKGND:
                return 1;

            case WM_PAINT: {
                PAINTSTRUCT ps = {};
                HDC hdc = BeginPaint(hwnd_, &ps);
                paint_main_window(hdc);
                EndPaint(hwnd_, &ps);
                return 0;
            }

            case WM_CTLCOLORSTATIC:
            case WM_CTLCOLORBTN: {
                HDC hdc = reinterpret_cast<HDC>(wparam);
                SetBkColor(hdc, tah::theme::kCardBg);
                SetTextColor(hdc, tah::theme::kTextPrimary);
                return reinterpret_cast<LRESULT>(card_brush_);
            }

            case WM_DRAWITEM: {
                auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                if (!dis || dis->CtlType != ODT_BUTTON) {
                    break;
                }
                int id = static_cast<int>(dis->CtlID);
                bool enabled = (dis->itemState & ODS_DISABLED) == 0;
                bool pressed = (dis->itemState & ODS_SELECTED) != 0;
                bool focused = (dis->itemState & ODS_FOCUS) != 0;

                if (id == kCtrlClipSwitch) {
                    bool hov = hov_clip_sw_ && hov_clip_sw_->hovered;
                    tah::draw_pill_switch(
                        dis->hDC, dis->rcItem, cfg_.clipping_detector_enabled, enabled, hov, focused);
                    return TRUE;
                }
                if (id == kCtrlAutostartSwitch) {
                    bool hov = hov_autostart_sw_ && hov_autostart_sw_->hovered;
                    tah::draw_pill_switch(
                        dis->hDC, dis->rcItem, autostart_enabled_, enabled, hov, focused);
                    return TRUE;
                }

                wchar_t text_buf[128] = {};
                GetWindowTextW(dis->hwndItem, text_buf, static_cast<int>(sizeof(text_buf) / sizeof(text_buf[0])));
                bool hovered = false;
                bool active_accent = false;

                if (id == kCtrlRefreshBtn) {
                    hovered = hov_refresh_ && hov_refresh_->hovered;
                } else if (id == kCtrlRestartDongleBtn) {
                    hovered = hov_restart_ && hov_restart_->hovered;
                } else if (id == kCtrlUsbPowerFixBtn) {
                    hovered = hov_usbfix_ && hov_usbfix_->hovered;
                } else if (id >= kCtrlEq1 && id <= kCtrlEq4) {
                    int eq_idx = (id - kCtrlEq1) + 1;
                    hovered = hov_eq_[eq_idx - 1] && hov_eq_[eq_idx - 1]->hovered;
                    active_accent = (ui_state_.status == tah::HeadsetStatus::Online) &&
                                    ui_state_.eq_preset.has_value() &&
                                    (*ui_state_.eq_preset == eq_idx);
                }

                tah::draw_dark_button(
                    dis->hDC,
                    dis->rcItem,
                    text_buf,
                    font_ui_bold_,
                    dpi_,
                    enabled,
                    hovered,
                    pressed,
                    active_accent,
                    focused);
                return TRUE;
            }

            case WM_NOTIFY: {
                auto* hdr = reinterpret_cast<const NMHDR*>(lparam);
                if (hdr && hdr->code == NM_CUSTOMDRAW &&
                    (hdr->idFrom == kCtrlMicSlider || hdr->idFrom == kCtrlTonesSlider)) {
                    auto* cd = reinterpret_cast<LPNMCUSTOMDRAW>(lparam);
                    if (cd->dwDrawStage == CDDS_PREPAINT) {
                        RECT client_rc = {};
                        RECT channel_rc = {};
                        RECT thumb_rc = {};
                        GetClientRect(hdr->hwndFrom, &client_rc);
                        SendMessageW(hdr->hwndFrom, TBM_GETCHANNELRECT, 0, reinterpret_cast<LPARAM>(&channel_rc));
                        SendMessageW(hdr->hwndFrom, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb_rc));

                        bool enabled = IsWindowEnabled(hdr->hwndFrom) != FALSE;
                        bool focused = (GetFocus() == hdr->hwndFrom);
                        bool hovered = (hdr->idFrom == kCtrlMicSlider)
                            ? (hov_mic_slider_ && hov_mic_slider_->hovered)
                            : (hov_tones_slider_ && hov_tones_slider_->hovered);

                        tah::draw_dark_trackbar(
                            cd->hdc, client_rc, channel_rc, thumb_rc, enabled, hovered, focused, dpi_);
                        return CDRF_SKIPDEFAULT;
                    }
                }
                break;
            }

            case WM_LBUTTONUP: {
                // Allow clicking the label row next to each pill switch for ergonomic toggling.
                int px = static_cast<short>(LOWORD(lparam));
                int py = static_cast<short>(HIWORD(lparam));
                if (px >= sx(20) && px <= sx(362) && py >= sx(364) && py <= sx(398)) {
                    toggle_clipping_detector();
                    return 0;
                }
                if (px >= sx(20) && px <= sx(362) && py >= sx(518) && py <= sx(556)) {
                    toggle_autostart();
                    return 0;
                }
                break;
            }

            case WM_CLOSE:
                if (!quitting_.load()) {
                    hide_window();
                    return 0;
                }
                DestroyWindow(hwnd_);
                return 0;

            case WM_ENDSESSION:
                if (wparam) {
                    shutdown();
                }
                return 0;

            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;

            case kWmShowWindowReq:
                show_window();
                return 0;

            case kWmSelfTestDone:
                quitting_.store(true);
                DestroyWindow(hwnd_);
                return 0;

            case kWmSelfTestNotify: {
                bool ok = tray_.show_notification(
                    tah::kAppTitle,
                    L"Перевірка нативного сповіщення Windows (NIF_INFO).",
                    true);
                return ok ? 1 : 0;
            }

            case kWmStateUpdated: {
                if (wparam == 1) {
                    EnableWindow(btn_refresh_, TRUE);
                    InvalidateRect(btn_refresh_, nullptr, FALSE);
                    set_notice(L"Дані гарнітури оновлено.", NoticeKind::Info);
                    return 0;
                }
                std::unique_ptr<tah::HeadsetState> st(reinterpret_cast<tah::HeadsetState*>(lparam));
                if (st) {
                    apply_headset_state_to_ui(*st);
                }
                return 0;
            }

            case kWmMicStatusUpdated: {
                std::unique_ptr<tah::MicMonitorStatus> st(reinterpret_cast<tah::MicMonitorStatus*>(lparam));
                if (st) {
                    clip_state_ = st->state;
                    clip_alert_active_ = st->clip_alert_active;
                    clip_status_label_ = format_mic_telemetry_line(*st);
                    repaint_window();
                }
                return 0;
            }

            case kWmMicClippingAlert: {
                std::unique_ptr<tah::ClippingEvent> ev(reinterpret_cast<tah::ClippingEvent*>(lparam));
                if (ev) {
                    clip_alert_active_ = true;
                    clip_status_label_ = L"КЛІПІНГ! Перезапустіть донгл";
                    tray_.show_notification(ev->title, ev->message, true);
                    set_notice(ev->message, NoticeKind::Error);
                }
                return 0;
            }

            case kWmActionCompleted: {
                std::unique_ptr<ActionCompletion> done(reinterpret_cast<ActionCompletion*>(lparam));
                usb_action_busy_.store(false);
                EnableWindow(btn_restart_dongle_, TRUE);
                EnableWindow(btn_usb_fix_, TRUE);
                InvalidateRect(btn_restart_dongle_, nullptr, FALSE);
                InvalidateRect(btn_usb_fix_, nullptr, FALSE);
                if (done) {
                    NoticeKind kind = done->result.ok
                        ? NoticeKind::Success
                        : (done->result.cancelled ? NoticeKind::Warn : NoticeKind::Error);
                    set_notice(done->result.message, kind);
                    if (done->is_restart) {
                        if (done->result.ok || (done->from_tray && !done->result.cancelled)) {
                            tray_.show_notification(
                                L"Перезапуск USB-донгла",
                                done->result.message,
                                !done->result.ok);
                        }
                    }
                }
                return 0;
            }

            case tah::kWmTrayIcon: {
                // Strictly handle single WM_LBUTTONUP with debounce (ignore LBUTTONDOWN,
                // LBUTTONDBLCLK, and duplicate NOTIFYICON_VERSION_4 NIN_SELECT).
                UINT evt = LOWORD(lparam);
                if (evt == WM_LBUTTONUP) {
                    ULONGLONG now = GetTickCount64();
                    if (now - last_tray_toggle_ms_ >= kTrayClickDebounceMs) {
                        last_tray_toggle_ms_ = now;
                        toggle_window();
                    }
                } else if (evt == WM_RBUTTONUP) {
                    bool visible = (IsWindowVisible(hwnd_) != FALSE) && (IsIconic(hwnd_) == FALSE);
                    tray_.show_context_menu(hwnd_, ui_state_, visible);
                }
                return 0;
            }

            case WM_HSCROLL: {
                if (updating_controls_) {
                    return 0;
                }
                HWND src = reinterpret_cast<HWND>(lparam);
                if (src == sld_mic_) {
                    int pos = static_cast<int>(SendMessageW(sld_mic_, TBM_GETPOS, 0, 0));
                    display_mic_val_ = pos;
                    mic_interact_until_ = GetTickCount64() + 1500;
                    pending_mic_val_ = pos;
                    InvalidateRect(sld_mic_, nullptr, FALSE);
                    repaint_window();
                    SetTimer(hwnd_, kTimerDebounceMic, kDebounceMs, nullptr);
                } else if (src == sld_tones_) {
                    int pos = static_cast<int>(SendMessageW(sld_tones_, TBM_GETPOS, 0, 0));
                    display_tones_val_ = pos;
                    tones_interact_until_ = GetTickCount64() + 1500;
                    pending_tones_val_ = pos;
                    InvalidateRect(sld_tones_, nullptr, FALSE);
                    repaint_window();
                    SetTimer(hwnd_, kTimerDebounceTones, kDebounceMs, nullptr);
                }
                return 0;
            }

            case WM_TIMER:
                if (wparam == kTimerDebounceMic) {
                    KillTimer(hwnd_, kTimerDebounceMic);
                    trigger_hid_write(1, pending_mic_val_);
                    return 0;
                }
                if (wparam == kTimerDebounceTones) {
                    KillTimer(hwnd_, kTimerDebounceTones);
                    trigger_hid_write(2, pending_tones_val_);
                    return 0;
                }
                if (wparam == kTimerMicTelemetry) {
                    if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
                        refresh_mic_telemetry(false);
                    }
                    return 0;
                }
                break;

            case WM_COMMAND: {
                UINT id = LOWORD(wparam);
                int code = HIWORD(wparam);

                // Tray context menu commands
                if (id == tah::kTrayCmdToggle) {
                    toggle_window();
                    return 0;
                }
                if (id >= tah::kTrayCmdEq1 && id <= tah::kTrayCmdEq4) {
                    int eq = static_cast<int>(id - tah::kTrayCmdEq1) + 1;
                    ui_state_.eq_preset = eq;
                    for (HWND b : btn_eq_) InvalidateRect(b, nullptr, FALSE);
                    trigger_hid_write(3, eq);
                    return 0;
                }
                if (id == tah::kTrayCmdRefresh) {
                    trigger_manual_refresh();
                    return 0;
                }
                if (id == tah::kTrayCmdRestartDongle) {
                    trigger_restart_dongle(true);
                    return 0;
                }
                if (id == tah::kTrayCmdExit) {
                    quitting_.store(true);
                    DestroyWindow(hwnd_);
                    return 0;
                }

                // Main window owner-drawn button / pill switch clicks
                if (code == BN_CLICKED && !updating_controls_) {
                    switch (id) {
                        case kCtrlRefreshBtn:
                            trigger_manual_refresh();
                            return 0;
                        case kCtrlEq1:
                        case kCtrlEq2:
                        case kCtrlEq3:
                        case kCtrlEq4: {
                            int eq = static_cast<int>(id - kCtrlEq1) + 1;
                            ui_state_.eq_preset = eq;
                            for (HWND b : btn_eq_) InvalidateRect(b, nullptr, FALSE);
                            trigger_hid_write(3, eq);
                            return 0;
                        }
                        case kCtrlClipSwitch:
                            toggle_clipping_detector();
                            return 0;
                        case kCtrlRestartDongleBtn:
                            trigger_restart_dongle(false);
                            return 0;
                        case kCtrlUsbPowerFixBtn:
                            trigger_usb_power_fix();
                            return 0;
                        case kCtrlAutostartSwitch:
                            toggle_autostart();
                            return 0;
                        default:
                            break;
                    }
                }
                break;
            }
        }

        return DefWindowProcW(hwnd_, msg, wparam, lparam);
    }

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        TahLightApp* app = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
            app = static_cast<TahLightApp*>(cs->lpCreateParams);
            app->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        } else {
            app = reinterpret_cast<TahLightApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (app) {
            return app->handle_message(msg, wparam, lparam);
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    int dpi_ = 96;
    UINT wm_taskbar_created_ = 0;

    HFONT font_hero_ = nullptr;
    HFONT font_title_ = nullptr;
    HFONT font_ui_ = nullptr;
    HFONT font_ui_bold_ = nullptr;
    HFONT font_small_ = nullptr;
    HBRUSH card_brush_ = nullptr;

    HWND btn_refresh_ = nullptr;
    HWND sld_mic_ = nullptr;
    HWND sld_tones_ = nullptr;
    HWND btn_eq_[4] = {};
    HWND sw_clip_ = nullptr;
    HWND btn_restart_dongle_ = nullptr;
    HWND btn_usb_fix_ = nullptr;
    HWND sw_autostart_ = nullptr;

    HoverSubclassState* hov_refresh_ = nullptr;
    HoverSubclassState* hov_mic_slider_ = nullptr;
    HoverSubclassState* hov_tones_slider_ = nullptr;
    HoverSubclassState* hov_eq_[4] = {};
    HoverSubclassState* hov_clip_sw_ = nullptr;
    HoverSubclassState* hov_restart_ = nullptr;
    HoverSubclassState* hov_usbfix_ = nullptr;
    HoverSubclassState* hov_autostart_sw_ = nullptr;

    bool self_test_ = false;
    int self_test_timeout_sec_ = 12;
    std::atomic<int> self_test_exit_code_{1};

    std::wstring app_data_dir_;
    std::wstring ini_path_;
    tah::AppConfig cfg_;
    bool autostart_enabled_ = false;
    tah::HeadsetState ui_state_;
    std::optional<int> display_mic_val_;
    std::optional<int> display_tones_val_;
    tah::MicMonitorState clip_state_ = tah::MicMonitorState::Disabled;
    bool clip_alert_active_ = false;
    std::wstring clip_status_label_;
    std::wstring notice_text_ = L"Готово.";
    NoticeKind notice_kind_ = NoticeKind::Info;

    bool updating_controls_ = false;
    ULONGLONG last_tray_toggle_ms_ = 0;
    ULONGLONG mic_interact_until_ = 0;
    ULONGLONG tones_interact_until_ = 0;
    int pending_mic_val_ = 16;
    int pending_tones_val_ = 8;

    tah::TurtleHidClient hid_client_;
    std::unique_ptr<tah::MicClippingMonitor> mic_monitor_;
    tah::TrayController tray_;

    std::atomic<bool> quitting_{false};
    std::atomic<bool> refresh_busy_{false};
    std::atomic<bool> usb_action_busy_{false};

    HANDLE stop_event_ = nullptr;
    HANDLE wake_poll_event_ = nullptr;
    HANDLE first_poll_done_ = nullptr;
    HANDLE poller_thread_ = nullptr;
    HANDLE selftest_thread_ = nullptr;
};

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool self_test = false;
    int self_test_timeout = 12;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--apply-usb-power-fix") == 0) {
            int code = 1;
            if (i + 1 < argc) {
                code = tah::run_elevated_power_fix_cli(argv[i + 1]);
            }
            LocalFree(argv);
            return code;
        }
        if (wcscmp(argv[i], L"--restart-dongle") == 0) {
            std::wstring inst_id = (i + 1 < argc) ? argv[i + 1] : L"";
            std::wstring res_path = (i + 2 < argc) ? argv[i + 2] : L"";
            int code = tah::run_elevated_restart_dongle_cli(inst_id, res_path);
            LocalFree(argv);
            return code;
        }
        if (wcscmp(argv[i], L"--self-test") == 0) {
            self_test = true;
            if (i + 1 < argc) {
                int parsed = _wtoi(argv[i + 1]);
                if (parsed >= 3 && parsed <= 60) {
                    self_test_timeout = parsed;
                }
            }
        }
    }
    if (argv) {
        LocalFree(argv);
    }

    HANDLE h_mutex = nullptr;
    if (!self_test) {
        std::wstring mutex_name = L"Local\\TurtleAudioHubLight_Mutex_" + get_current_desktop_tag();
        h_mutex = CreateMutexW(nullptr, FALSE, mutex_name.c_str());
        if (h_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            HWND existing = FindWindowW(kWindowClassName, nullptr);
            if (existing) {
                PostMessageW(existing, kWmShowWindowReq, 0, 0);
            }
            CloseHandle(h_mutex);
            return 0;
        }
    }

    TahLightApp app(hInstance, self_test, self_test_timeout);
    int exit_code = app.run();

    if (h_mutex) {
        CloseHandle(h_mutex);
    }
    return exit_code;
}
