#pragma once

#include "hid_client.h"

#include <windows.h>
#include <shellapi.h>

#include <optional>
#include <string>
#include <utility>

namespace tah {

constexpr wchar_t kAppTitle[] = L"Turtle Audio Hub Light";
constexpr UINT kWmTrayIcon = WM_APP + 1;

// Tray menu command IDs
enum TrayCmdId : UINT {
    kTrayCmdToggle = 4001,
    kTrayCmdEq1 = 4011,
    kTrayCmdEq2 = 4012,
    kTrayCmdEq3 = 4013,
    kTrayCmdEq4 = 4014,
    kTrayCmdRefresh = 4020,
    kTrayCmdRestartDongle = 4021,
    kTrayCmdExit = 4099,
};

// One-shot hysteresis notifier for <=20% and <=10% battery thresholds.
class BatteryNotifier {
public:
    std::optional<std::pair<std::wstring, std::wstring>> evaluate(
        std::optional<int> battery, bool online);

private:
    bool notified_20_ = false;
    bool notified_10_ = false;
};

// Render a crisp 64x64 32-bit ARGB battery badge HICON using pure Win32 GDI.
// Caller owns the returned HICON and must call DestroyIcon() on it.
HICON create_battery_badge_icon(std::optional<int> battery, bool online);

class TrayController {
public:
    TrayController() = default;
    ~TrayController();

    TrayController(const TrayController&) = delete;
    TrayController& operator=(const TrayController&) = delete;

    bool init(HWND owner_hwnd);
    void readd_icon();
    void shutdown();

    void update_state(const HeadsetState& state);
    bool show_notification(const std::wstring& title, const std::wstring& message, bool warning = false);
    void show_context_menu(HWND owner_hwnd, const HeadsetState& state, bool window_visible);

    bool is_initialized() const { return added_; }
    DWORD last_notify_error() const { return last_notify_error_; }

private:
    HWND owner_hwnd_ = nullptr;
    HICON current_icon_ = nullptr;
    bool added_ = false;
    bool has_shown_balloon_ = false;
    DWORD last_notify_error_ = 0;
    bool has_last_visual_ = false;
    bool last_online_ = false;
    int last_battery_ = -1;
    std::wstring last_tooltip_;
    BatteryNotifier notifier_;
};

}  // namespace tah
