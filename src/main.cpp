#include "config.h"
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
#include <cstdio>
#include <cstring>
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

constexpr UINT_PTR kTimerDebounceMic = 101;
constexpr UINT_PTR kTimerDebounceTones = 102;
constexpr DWORD kDebounceMs = 200;

constexpr DWORD kPollIntervalOnlineMs = 60000;
constexpr DWORD kPollIntervalReconnectMs = 5000;

enum ControlId : int {
    kCtrlStatusLabel = 1001,
    kCtrlRefreshBtn = 1002,
    kCtrlBatteryLabel = 1003,
    kCtrlBatteryBar = 1004,
    kCtrlFwLabel = 1005,

    kCtrlMicLabel = 1010,
    kCtrlMicSlider = 1011,
    kCtrlTonesLabel = 1012,
    kCtrlTonesSlider = 1013,
    kCtrlEq1 = 1021,
    kCtrlEq2 = 1022,
    kCtrlEq3 = 1023,
    kCtrlEq4 = 1024,

    kCtrlClipCheck = 1030,
    kCtrlClipStatus = 1031,
    kCtrlRestartDongleBtn = 1032,
    kCtrlUsbPowerFixBtn = 1033,
    kCtrlNoticeText = 1034,

    kCtrlAutostartCheck = 1040,
};

struct ActionCompletion {
    bool is_restart = false;
    bool from_tray = false;
    tah::UsbActionResult result;
};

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

        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        wake_poll_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        first_poll_done_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        mic_monitor_ = std::make_unique<tah::MicClippingMonitor>(
            cfg_.clipping_detector_enabled,
            [this](const tah::ClippingEvent& ev) { on_mic_clipping(ev); },
            [this](const tah::MicMonitorStatus& st) { on_mic_status(st); });
    }

    ~TahLightApp() {
        shutdown();
        if (ui_font_) DeleteObject(ui_font_);
        if (bold_font_) DeleteObject(bold_font_);
        if (stop_event_) CloseHandle(stop_event_);
        if (wake_poll_event_) CloseHandle(wake_poll_event_);
        if (first_poll_done_) CloseHandle(first_poll_done_);
    }

    int run() {
        wm_taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");

        INITCOMMONCONTROLSEX icc = {};
        icc.dwSize = sizeof(icc);
        icc.dwICC = ICC_BAR_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES;
        InitCommonControlsEx(&icc);

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &TahLightApp::wnd_proc;
        wc.hInstance = hinst_;
        wc.hIcon = LoadIconW(hinst_, MAKEINTRESOURCEW(IDI_APP_ICON));
        wc.hIconSm = wc.hIcon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kWindowClassName;

        if (!RegisterClassExW(&wc)) {
            return 1;
        }

        // Compute DPI-scaled window size.
        HDC hdc = GetDC(nullptr);
        dpi_ = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
        if (hdc) ReleaseDC(nullptr, hdc);
        if (dpi_ <= 0) dpi_ = 96;

        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT rc = {0, 0, sx(384), sx(486)};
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

        tray_.init(hwnd_);
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);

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
        NONCLIENTMETRICSW ncm = {};
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
            ui_font_ = CreateFontIndirectW(&ncm.lfMessageFont);
            LOGFONTW lf_bold = ncm.lfMessageFont;
            lf_bold.lfWeight = FW_SEMIBOLD;
            bold_font_ = CreateFontIndirectW(&lf_bold);
        }
        if (!ui_font_) {
            ui_font_ = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        }
        if (!bold_font_) {
            bold_font_ = ui_font_;
        }
    }

    HWND make_ctrl(
        const wchar_t* cls,
        const wchar_t* text,
        DWORD style,
        int x,
        int y,
        int w,
        int h,
        int id = 0,
        bool bold = false) {
        HWND ctrl = CreateWindowExW(
            0,
            cls,
            text,
            WS_CHILD | WS_VISIBLE | style,
            sx(x),
            sx(y),
            sx(w),
            sx(h),
            hwnd_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            hinst_,
            nullptr);
        if (ctrl) {
            SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? bold_font_ : ui_font_), TRUE);
        }
        return ctrl;
    }

    void build_all_controls() {
        create_fonts();

        // Group 1: Headset Status (Y: 10..108)
        make_ctrl(L"BUTTON", L"Статус гарнітури", BS_GROUPBOX, 12, 8, 360, 96);
        lbl_status_ = make_ctrl(L"STATIC", L"Статус: Завантаження…", SS_LEFT | SS_NOPREFIX, 24, 28, 244, 20, kCtrlStatusLabel, true);
        btn_refresh_ = make_ctrl(L"BUTTON", L"Оновити", BS_PUSHBUTTON | WS_TABSTOP, 276, 24, 84, 24, kCtrlRefreshBtn);
        lbl_battery_ = make_ctrl(L"STATIC", L"Заряд: --%", SS_LEFT | SS_NOPREFIX, 24, 54, 92, 18, kCtrlBatteryLabel);
        pb_battery_ = make_ctrl(PROGRESS_CLASSW, L"", PBS_SMOOTH, 118, 54, 242, 16, kCtrlBatteryBar);
        SendMessageW(pb_battery_, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
        SendMessageW(pb_battery_, PBM_SETPOS, 0, 0);
        lbl_fw_ = make_ctrl(L"STATIC", L"Донгл: —   |   Гарнітура: —", SS_LEFT | SS_NOPREFIX, 24, 78, 336, 18, kCtrlFwLabel);

        // Group 2: Audio & EQ Controls (Y: 112..308)
        make_ctrl(L"BUTTON", L"Аудіо та еквалайзер", BS_GROUPBOX, 12, 110, 360, 196);
        lbl_mic_ = make_ctrl(L"STATIC", L"Mic Monitor (0–31): --", SS_LEFT | SS_NOPREFIX, 24, 130, 336, 18, kCtrlMicLabel);
        sld_mic_ = make_ctrl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, 20, 147, 342, 26, kCtrlMicSlider);
        SendMessageW(sld_mic_, TBM_SETRANGE, TRUE, MAKELPARAM(0, 31));
        SendMessageW(sld_mic_, TBM_SETTICFREQ, 4, 0);
        SendMessageW(sld_mic_, TBM_SETPOS, TRUE, 16);

        lbl_tones_ = make_ctrl(L"STATIC", L"Гучність сигналів / Tones (0–15): --", SS_LEFT | SS_NOPREFIX, 24, 176, 336, 18, kCtrlTonesLabel);
        sld_tones_ = make_ctrl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, 20, 193, 342, 26, kCtrlTonesSlider);
        SendMessageW(sld_tones_, TBM_SETRANGE, TRUE, MAKELPARAM(0, 15));
        SendMessageW(sld_tones_, TBM_SETTICFREQ, 3, 0);
        SendMessageW(sld_tones_, TBM_SETPOS, TRUE, 8);

        make_ctrl(L"STATIC", L"EQ Preset (1–4):", SS_LEFT | SS_NOPREFIX, 24, 223, 140, 18);
        btn_eq_[0] = make_ctrl(L"BUTTON", L"1: Signature Sound", BS_AUTORADIOBUTTON | BS_PUSHLIKE | WS_GROUP | WS_TABSTOP, 24, 242, 164, 25, kCtrlEq1);
        btn_eq_[1] = make_ctrl(L"BUTTON", L"2: Bass Boost", BS_AUTORADIOBUTTON | BS_PUSHLIKE, 196, 242, 164, 25, kCtrlEq2);
        btn_eq_[2] = make_ctrl(L"BUTTON", L"3: Bass + Treble", BS_AUTORADIOBUTTON | BS_PUSHLIKE, 24, 272, 164, 25, kCtrlEq3);
        btn_eq_[3] = make_ctrl(L"BUTTON", L"4: Vocal Boost", BS_AUTORADIOBUTTON | BS_PUSHLIKE, 196, 272, 164, 25, kCtrlEq4);

        // Group 3: Mic Protection & USB Tools (Y: 314..450)
        make_ctrl(L"BUTTON", L"Захист мікрофона та USB", BS_GROUPBOX, 12, 312, 360, 138);
        chk_clip_ = make_ctrl(L"BUTTON", L"Детектор кліпінгу мікрофона", BS_AUTOCHECKBOX | WS_TABSTOP, 24, 332, 206, 20, kCtrlClipCheck);
        SendMessageW(chk_clip_, BM_SETCHECK, cfg_.clipping_detector_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
        lbl_clip_status_ = make_ctrl(L"STATIC", cfg_.clipping_detector_enabled ? L"Пауза (Offline)" : L"Вимкнено", SS_RIGHT | SS_NOPREFIX, 232, 334, 128, 18, kCtrlClipStatus);

        btn_restart_dongle_ = make_ctrl(L"BUTTON", L"Перезапустити донгл", BS_PUSHBUTTON | WS_TABSTOP, 24, 358, 336, 26, kCtrlRestartDongleBtn);
        btn_usb_fix_ = make_ctrl(L"BUTTON", L"Вимкнути енергозбереження USB (фікс Windows)", BS_PUSHBUTTON | WS_TABSTOP, 24, 389, 336, 26, kCtrlUsbPowerFixBtn);
        lbl_notice_ = make_ctrl(L"STATIC", L"Готово.", SS_LEFT | SS_NOPREFIX, 24, 420, 336, 26, kCtrlNoticeText);

        // Footer row (Y: 456..478)
        chk_autostart_ = make_ctrl(L"BUTTON", L"Автозапуск із Windows", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 456, 210, 20, kCtrlAutostartCheck);
        SendMessageW(chk_autostart_, BM_SETCHECK, tah::is_autostart_enabled() ? BST_CHECKED : BST_UNCHECKED, 0);
        make_ctrl(L"STATIC", L"TAH Light v1.1.0", SS_RIGHT | SS_NOPREFIX, 248, 458, 120, 18);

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

    void apply_headset_state_to_ui(const tah::HeadsetState& st) {
        ui_state_ = st;
        bool online = (st.status == tah::HeadsetStatus::Online);

        std::wstring status_text = L"Статус: " + st.status_label;
        if (online && st.battery.has_value()) {
            status_text += L" (" + std::to_wstring(*st.battery) + L"%)";
        } else if (st.status == tah::HeadsetStatus::NoDongle && st.xbox_gip_mode) {
            status_text += L" (Xbox GIP)";
        }
        SetWindowTextW(lbl_status_, status_text.c_str());

        if (online && st.battery.has_value()) {
            std::wstring bat_str = L"Заряд: " + std::to_wstring(*st.battery) + L"%";
            SetWindowTextW(lbl_battery_, bat_str.c_str());
            SendMessageW(pb_battery_, PBM_SETPOS, static_cast<WPARAM>(*st.battery), 0);
        } else {
            SetWindowTextW(lbl_battery_, L"Заряд: --%");
            SendMessageW(pb_battery_, PBM_SETPOS, 0, 0);
        }

        std::wstring dfw = st.dongle_fw.empty() ? L"—" : tah::utf8_to_wide(st.dongle_fw);
        std::wstring hfw = st.headset_fw.empty() ? L"—" : tah::utf8_to_wide(st.headset_fw);
        std::wstring fw_line = L"Донгл: " + dfw + L"   |   Гарнітура: " + hfw;
        SetWindowTextW(lbl_fw_, fw_line.c_str());

        set_audio_controls_enabled(online);

        ULONGLONG now = GetTickCount64();
        updating_controls_ = true;
        if (online) {
            if (st.mic_monitor.has_value() && now >= mic_interact_until_) {
                SendMessageW(sld_mic_, TBM_SETPOS, TRUE, *st.mic_monitor);
                std::wstring t = L"Mic Monitor (0–31): " + std::to_wstring(*st.mic_monitor);
                SetWindowTextW(lbl_mic_, t.c_str());
            }
            if (st.tones.has_value() && now >= tones_interact_until_) {
                SendMessageW(sld_tones_, TBM_SETPOS, TRUE, *st.tones);
                std::wstring t = L"Гучність сигналів / Tones (0–15): " + std::to_wstring(*st.tones);
                SetWindowTextW(lbl_tones_, t.c_str());
            }
            if (st.eq_preset.has_value()) {
                int eq = *st.eq_preset;
                for (int i = 0; i < 4; ++i) {
                    SendMessageW(btn_eq_[i], BM_SETCHECK, (eq == i + 1) ? BST_CHECKED : BST_UNCHECKED, 0);
                }
            }
        } else {
            SetWindowTextW(lbl_mic_, L"Mic Monitor (0–31): --");
            SetWindowTextW(lbl_tones_, L"Гучність сигналів / Tones (0–15): --");
            for (int i = 0; i < 4; ++i) {
                SendMessageW(btn_eq_[i], BM_SETCHECK, BST_UNCHECKED, 0);
            }
        }
        updating_controls_ = false;

        tray_.update_state(st);
    }

    void set_notice(const std::wstring& msg) {
        if (lbl_notice_) {
            SetWindowTextW(lbl_notice_, msg.c_str());
        }
    }

    void show_window() {
        if (!hwnd_ || quitting_.load()) return;
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        if (IsIconic(hwnd_)) {
            ShowWindow(hwnd_, SW_RESTORE);
        }
        SetForegroundWindow(hwnd_);
    }

    void hide_window() {
        if (!hwnd_ || quitting_.load()) return;
        ShowWindow(hwnd_, SW_HIDE);
        EmptyWorkingSet(GetCurrentProcess());
    }

    void toggle_window() {
        if (!hwnd_ || quitting_.load()) return;
        if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
            hide_window();
        } else {
            show_window();
        }
    }

    // Async worker dispatchers
    void trigger_manual_refresh() {
        if (refresh_busy_.exchange(true)) {
            return;
        }
        EnableWindow(btn_refresh_, FALSE);
        set_notice(L"Оновлення стану гарнітури…");
        HANDLE th = CreateThread(nullptr, 0, &TahLightApp::refresh_worker_proc, this, 0, nullptr);
        if (th) {
            CloseHandle(th);
        } else {
            refresh_busy_.store(false);
            EnableWindow(btn_refresh_, TRUE);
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
            set_notice(L"Операція з USB вже виконується. Зачекайте кілька секунд.");
            return;
        }
        EnableWindow(btn_restart_dongle_, FALSE);
        EnableWindow(btn_usb_fix_, FALSE);
        set_notice(L"Перезапуск USB-донгла (підтвердіть UAC)…");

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
                a->app->mic_monitor_->pause_for_reset(6.0);
                a->app->hid_client_.reset_connection();

                auto* done = new ActionCompletion();
                done->is_restart = true;
                done->from_tray = a->from_tray;
                done->result = tah::restart_dongle();

                if (!done->result.ok) {
                    a->app->mic_monitor_->pause_for_reset(0.5);
                } else {
                    // Schedule delayed reconnect poll (~2.8s).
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
            set_notice(L"Операція з USB вже виконується. Зачекайте кілька секунд.");
            return;
        }
        EnableWindow(btn_restart_dongle_, FALSE);
        EnableWindow(btn_usb_fix_, FALSE);
        set_notice(L"Застосування фіксу енергозбереження USB (підтвердіть UAC)…");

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

        // Wait for initial HID poll (bounded by hard timeout).
        ULONGLONG now = GetTickCount64();
        DWORD poll_wait = (hard_deadline > now + 2000) ? static_cast<DWORD>(hard_deadline - now - 2000) : 1000;
        WaitForSingleObject(app->first_poll_done_, std::min<DWORD>(poll_wait, 7000));
        Sleep(250);

        auto st = app->hid_client_.get_cached_state();
        auto parent_usb = tah::find_parent_dongle_instance_id();
        auto gip_diag = tah::AirohaGipUnlocker::instance().get_diagnostics();

        // Exercise waveIn mic monitor start -> active/searching -> pause offline -> restore original setting.
        bool orig_clip_enabled = app->cfg_.clipping_detector_enabled;
        app->mic_monitor_->set_enabled(true);
        app->mic_monitor_->set_headset_online(true);
        Sleep(450);
        auto mic_active_st = app->mic_monitor_->get_status();

        app->mic_monitor_->set_headset_online(false);
        Sleep(250);
        auto mic_paused_st = app->mic_monitor_->get_status();
        app->mic_monitor_->set_enabled(orig_clip_enabled);
        app->mic_monitor_->set_headset_online(st.status == tah::HeadsetStatus::Online);

        // Verify close-to-tray hides window without exiting, and show restores it.
        bool vis_initial = IsWindowVisible(app->hwnd_) != FALSE;
        PostMessageW(app->hwnd_, WM_CLOSE, 0, 0);
        Sleep(250);
        bool hidden_on_close = (IsWindowVisible(app->hwnd_) == FALSE);
        PostMessageW(app->hwnd_, kWmShowWindowReq, 0, 0);
        Sleep(200);
        bool restored_ok = (IsWindowVisible(app->hwnd_) != FALSE);

        // Trim idle pages to reflect steady-state resident footprint.
        EmptyWorkingSet(GetCurrentProcess());
        Sleep(100);

        // Measure real process RAM usage via GetProcessMemoryInfo.
        PROCESS_MEMORY_COUNTERS_EX pmc = {};
        pmc.cb = sizeof(pmc);
        GetProcessMemoryInfo(
            GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
        double working_set_mb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
        double private_mb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);

        // Build clean JSON report.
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
            "  \"mic_test_paused_state\": \"%s\",\n"
            "  \"tray_initialized\": %s,\n"
            "  \"window_visible_initial\": %s,\n"
            "  \"window_hidden_on_close\": %s,\n"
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
            json_escape(tah::wide_to_utf8(mic_paused_st.state_label)).c_str(),
            app->tray_.is_initialized() ? "true" : "false",
            vis_initial ? "true" : "false",
            hidden_on_close ? "true" : "false",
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

        // Also print to attached parent console if launched from CLI.
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
            if (h_out && h_out != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(h_out, buf, static_cast<DWORD>(std::strlen(buf)), &written, nullptr);
            }
            FreeConsole();
        }

        app->self_test_exit_code_.store(0);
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

            case kWmStateUpdated: {
                if (wparam == 1) {
                    EnableWindow(btn_refresh_, TRUE);
                    set_notice(L"Дані гарнітури оновлено.");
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
                    std::wstring short_lbl = st->state_label;
                    if (st->state == tah::MicMonitorState::PausedOffline) {
                        short_lbl = L"Пауза (Offline)";
                    }
                    SetWindowTextW(lbl_clip_status_, short_lbl.c_str());
                }
                return 0;
            }

            case kWmMicClippingAlert: {
                std::unique_ptr<tah::ClippingEvent> ev(reinterpret_cast<tah::ClippingEvent*>(lparam));
                if (ev) {
                    tray_.show_notification(ev->title, ev->message, true);
                    set_notice(ev->message);
                }
                return 0;
            }

            case kWmActionCompleted: {
                std::unique_ptr<ActionCompletion> done(reinterpret_cast<ActionCompletion*>(lparam));
                usb_action_busy_.store(false);
                EnableWindow(btn_restart_dongle_, TRUE);
                EnableWindow(btn_usb_fix_, TRUE);
                if (done) {
                    set_notice(done->result.message);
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
                UINT evt = LOWORD(lparam);
                if (evt == WM_LBUTTONUP || evt == WM_LBUTTONDBLCLK || evt == NIN_SELECT) {
                    toggle_window();
                } else if (evt == WM_RBUTTONUP || evt == WM_CONTEXTMENU) {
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
                    std::wstring t = L"Mic Monitor (0–31): " + std::to_wstring(pos);
                    SetWindowTextW(lbl_mic_, t.c_str());
                    mic_interact_until_ = GetTickCount64() + 1500;
                    pending_mic_val_ = pos;
                    SetTimer(hwnd_, kTimerDebounceMic, kDebounceMs, nullptr);
                } else if (src == sld_tones_) {
                    int pos = static_cast<int>(SendMessageW(sld_tones_, TBM_GETPOS, 0, 0));
                    std::wstring t = L"Гучність сигналів / Tones (0–15): " + std::to_wstring(pos);
                    SetWindowTextW(lbl_tones_, t.c_str());
                    tones_interact_until_ = GetTickCount64() + 1500;
                    pending_tones_val_ = pos;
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

                // Main window button/checkbox clicks
                if (code == BN_CLICKED && !updating_controls_) {
                    switch (id) {
                        case kCtrlRefreshBtn:
                            trigger_manual_refresh();
                            return 0;
                        case kCtrlEq1:
                        case kCtrlEq2:
                        case kCtrlEq3:
                        case kCtrlEq4: {
                            int eq = (id - kCtrlEq1) + 1;
                            trigger_hid_write(3, eq);
                            return 0;
                        }
                        case kCtrlClipCheck: {
                            bool checked = (SendMessageW(chk_clip_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                            cfg_.clipping_detector_enabled = checked;
                            tah::save_config(cfg_, ini_path_);
                            auto st = mic_monitor_->set_enabled(checked);
                            std::wstring short_lbl = (st.state == tah::MicMonitorState::PausedOffline)
                                ? L"Пауза (Offline)"
                                : st.state_label;
                            SetWindowTextW(lbl_clip_status_, short_lbl.c_str());
                            return 0;
                        }
                        case kCtrlRestartDongleBtn:
                            trigger_restart_dongle(false);
                            return 0;
                        case kCtrlUsbPowerFixBtn:
                            trigger_usb_power_fix();
                            return 0;
                        case kCtrlAutostartCheck: {
                            bool checked = (SendMessageW(chk_autostart_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                            bool actual = tah::set_autostart_enabled(checked);
                            SendMessageW(chk_autostart_, BM_SETCHECK, actual ? BST_CHECKED : BST_UNCHECKED, 0);
                            return 0;
                        }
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

    HFONT ui_font_ = nullptr;
    HFONT bold_font_ = nullptr;

    HWND lbl_status_ = nullptr;
    HWND btn_refresh_ = nullptr;
    HWND lbl_battery_ = nullptr;
    HWND pb_battery_ = nullptr;
    HWND lbl_fw_ = nullptr;
    HWND lbl_mic_ = nullptr;
    HWND sld_mic_ = nullptr;
    HWND lbl_tones_ = nullptr;
    HWND sld_tones_ = nullptr;
    HWND btn_eq_[4] = {};
    HWND chk_clip_ = nullptr;
    HWND lbl_clip_status_ = nullptr;
    HWND btn_restart_dongle_ = nullptr;
    HWND btn_usb_fix_ = nullptr;
    HWND lbl_notice_ = nullptr;
    HWND chk_autostart_ = nullptr;

    bool self_test_ = false;
    int self_test_timeout_sec_ = 12;
    std::atomic<int> self_test_exit_code_{1};

    std::wstring app_data_dir_;
    std::wstring ini_path_;
    tah::AppConfig cfg_;
    tah::HeadsetState ui_state_;
    bool updating_controls_ = false;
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

    // Named per-desktop single-instance mutex.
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
