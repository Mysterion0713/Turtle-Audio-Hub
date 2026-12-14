#include "tray.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace tah {

namespace {

constexpr UINT kTrayIconId = 1;

void copy_wstr_trunc(wchar_t* dst, size_t dst_count, const std::wstring& src) {
    if (dst_count == 0) {
        return;
    }
    size_t n = std::min(dst_count - 1, src.size());
    std::wmemcpy(dst, src.data(), n);
    dst[n] = L'\0';
}

// Signed distance to a rounded box centered at (cx, cy) with half-extents (hx, hy) and corner radius r.
float sdf_rounded_box(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = std::fabs(px - cx) - (hx - r);
    float qy = std::fabs(py - cy) - (hy - r);
    float ox = std::max(qx, 0.0f);
    float oy = std::max(qy, 0.0f);
    float outside = std::sqrt(ox * ox + oy * oy);
    float inside = std::min(std::max(qx, qy), 0.0f);
    return outside + inside - r;
}

inline uint8_t clamp_u8(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return static_cast<uint8_t>(v + 0.5f);
}

inline uint32_t pack_bgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

}  // namespace

std::optional<std::pair<std::wstring, std::wstring>> BatteryNotifier::evaluate(
    std::optional<int> battery, bool online) {
    if (!online || !battery.has_value()) {
        return std::nullopt;
    }
    int lvl = *battery;

    if (lvl > 20) {
        notified_20_ = false;
    }
    if (lvl > 10) {
        notified_10_ = false;
    }

    if (lvl <= 10) {
        notified_20_ = true;
        if (!notified_10_) {
            notified_10_ = true;
            std::wstring title = L"Критичний заряд гарнітури";
            std::wstring msg = L"Заряд Stealth 600 Gen 2 впав до " + std::to_wstring(lvl) +
                               L"%. Рекомендовано підключити зарядку.";
            return std::make_pair(title, msg);
        }
    } else if (lvl <= 20) {
        if (!notified_20_) {
            notified_20_ = true;
            std::wstring title = L"Низький заряд гарнітури";
            std::wstring msg = L"Заряд Stealth 600 Gen 2 становить " + std::to_wstring(lvl) + L"%.";
            return std::make_pair(title, msg);
        }
    }
    return std::nullopt;
}

HICON create_battery_badge_icon(std::optional<int> battery, bool online) {
    constexpr int kSize = 64;

    uint8_t bg_r = 71, bg_g = 85, bg_b = 105;       // #475569 Slate gray
    uint8_t br_r = 148, br_g = 163, br_b = 184;     // #94A3B8
    COLORREF text_col = RGB(241, 245, 249);
    std::wstring label = L"--";

    if (online && battery.has_value()) {
        int lvl = std::max(0, std::min(100, *battery));
        label = std::to_wstring(lvl);
        if (lvl > 50) {
            bg_r = 34; bg_g = 197; bg_b = 94;       // #22C55E Vibrant green
            br_r = 134; br_g = 239; br_b = 172;     // #86EFAC
            text_col = RGB(10, 18, 28);
        } else if (lvl >= 21) {
            bg_r = 250; bg_g = 204; bg_b = 21;      // #FACC15 Crisp amber/yellow
            br_r = 254; br_g = 240; br_b = 138;     // #FEF08A
            text_col = RGB(15, 23, 42);
        } else {
            bg_r = 239; bg_g = 68; bg_b = 68;       // #EF4444 Alert red
            br_r = 252; br_g = 165; br_b = 165;     // #FCA5A5
            text_col = RGB(255, 255, 255);
        }
    }

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kSize;
    bmi.bmiHeader.biHeight = -kSize;  // Top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits_ptr = nullptr;
    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP color_bmp = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits_ptr, nullptr, 0);
    if (!color_bmp || !bits_ptr) {
        if (color_bmp) DeleteObject(color_bmp);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, screen_dc);
        return nullptr;
    }

    HGDIOBJ old_bmp = SelectObject(mem_dc, color_bmp);
    auto* pixels = static_cast<uint32_t*>(bits_ptr);
    std::vector<uint8_t> saved_alpha(kSize * kSize, 0);

    const float center = (kSize - 1) * 0.5f;
    const float half_ext = 29.0f;
    const float corner_r = 14.0f;
    const float border_w = 2.5f;

    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            float d = sdf_rounded_box(
                static_cast<float>(x), static_cast<float>(y), center, center, half_ext, half_ext, corner_r);
            // Smooth outer edge coverage [0..1]
            float outer_cov = std::max(0.0f, std::min(1.0f, 0.5f - d));
            uint8_t a = clamp_u8(outer_cov * 255.0f);
            saved_alpha[static_cast<size_t>(y * kSize + x)] = a;

            if (a == 0) {
                pixels[y * kSize + x] = 0;
                continue;
            }

            // Smooth blend between fill and border
            float border_t = std::max(0.0f, std::min(1.0f, (d + border_w) + 0.5f));
            float r = bg_r * (1.0f - border_t) + br_r * border_t;
            float g = bg_g * (1.0f - border_t) + br_g * border_t;
            float b = bg_b * (1.0f - border_t) + br_b * border_t;
            pixels[y * kSize + x] = pack_bgra(clamp_u8(r), clamp_u8(g), clamp_u8(b), a);
        }
    }

    // Draw crisp bold centered battery text using GDI.
    int font_height = (label.size() >= 3) ? -32 : -42;
    HFONT font = CreateFontW(
        font_height,
        0,
        0,
        0,
        FW_BOLD,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_TT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY,
        DEFAULT_PITCH | FF_SWISS,
        L"Segoe UI");
    HGDIOBJ old_font = SelectObject(mem_dc, font);
    SetBkMode(mem_dc, TRANSPARENT);
    SetTextColor(mem_dc, text_col);

    RECT rc = {0, -1, kSize, kSize - 1};
    DrawTextW(mem_dc, label.c_str(), static_cast<int>(label.size()), &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    GdiFlush();

    SelectObject(mem_dc, old_font);
    DeleteObject(font);

    // Restore alpha channel cleared by GDI text rasterizer inside the opaque badge.
    for (int i = 0; i < kSize * kSize; ++i) {
        uint8_t a = saved_alpha[static_cast<size_t>(i)];
        pixels[i] = (pixels[i] & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    SelectObject(mem_dc, old_bmp);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);

    HBITMAP mask_bmp = CreateBitmap(kSize, kSize, 1, 1, nullptr);
    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmMask = mask_bmp;
    ii.hbmColor = color_bmp;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(color_bmp);
    DeleteObject(mask_bmp);
    return icon;
}

TrayController::~TrayController() {
    shutdown();
}

bool TrayController::init(HWND owner_hwnd) {
    owner_hwnd_ = owner_hwnd;
    if (current_icon_) {
        DestroyIcon(current_icon_);
        current_icon_ = nullptr;
    }
    current_icon_ = create_battery_badge_icon(std::nullopt, false);
    last_tooltip_ = std::wstring(kAppTitle) + L" — Завантаження…";

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kWmTrayIcon;
    nid.hIcon = current_icon_;
    copy_wstr_trunc(nid.szTip, sizeof(nid.szTip) / sizeof(nid.szTip[0]), last_tooltip_);

    added_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (added_) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
    return added_;
}

void TrayController::readd_icon() {
    if (!owner_hwnd_) {
        return;
    }
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kWmTrayIcon;
    nid.hIcon = current_icon_;
    copy_wstr_trunc(nid.szTip, sizeof(nid.szTip) / sizeof(nid.szTip[0]), last_tooltip_);
    added_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (added_) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
}

void TrayController::shutdown() {
    if (added_ && owner_hwnd_) {
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = owner_hwnd_;
        nid.uID = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        added_ = false;
    }
    if (current_icon_) {
        DestroyIcon(current_icon_);
        current_icon_ = nullptr;
    }
}

void TrayController::update_state(const HeadsetState& state) {
    if (!added_ || !owner_hwnd_) {
        return;
    }

    bool online = (state.status == HeadsetStatus::Online) && state.battery.has_value();
    int bat_key = online ? *state.battery : -1;

    std::wstring tooltip;
    if (online) {
        tooltip = std::wstring(kAppTitle) + L" — " + std::to_wstring(*state.battery) + L"%";
    } else {
        tooltip = std::wstring(kAppTitle) + L" — " + state.status_label;
    }

    if (!has_last_visual_ || last_online_ != online || last_battery_ != bat_key || last_tooltip_ != tooltip) {
        HICON new_icon = create_battery_badge_icon(online ? state.battery : std::nullopt, online);
        if (new_icon) {
            if (current_icon_) {
                DestroyIcon(current_icon_);
            }
            current_icon_ = new_icon;
        }
        last_online_ = online;
        last_battery_ = bat_key;
        last_tooltip_ = tooltip;
        has_last_visual_ = true;

        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = owner_hwnd_;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_ICON | NIF_TIP;
        nid.hIcon = current_icon_;
        copy_wstr_trunc(nid.szTip, sizeof(nid.szTip) / sizeof(nid.szTip[0]), tooltip);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    auto alert = notifier_.evaluate(state.battery, online);
    if (alert.has_value()) {
        show_notification(alert->first, alert->second, true);
    }
}

bool TrayController::show_notification(
    const std::wstring& title, const std::wstring& message, bool warning) {
    if (!added_ || !owner_hwnd_) {
        last_notify_error_ = ERROR_INVALID_HANDLE;
        return false;
    }

    // Clear any previously cached balloon first so Windows 10/11 always displays
    // repeated alerts cleanly even when the message text is identical.
    if (has_shown_balloon_) {
        NOTIFYICONDATAW clear_nid = {};
        clear_nid.cbSize = sizeof(clear_nid);
        clear_nid.hWnd = owner_hwnd_;
        clear_nid.uID = kTrayIconId;
        clear_nid.uFlags = NIF_INFO;
        clear_nid.szInfo[0] = L'\0';
        clear_nid.szInfoTitle[0] = L'\0';
        Shell_NotifyIconW(NIM_MODIFY, &clear_nid);
    }

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = warning ? NIIF_WARNING : NIIF_INFO;
    copy_wstr_trunc(nid.szInfoTitle, sizeof(nid.szInfoTitle) / sizeof(nid.szInfoTitle[0]), title);
    copy_wstr_trunc(nid.szInfo, sizeof(nid.szInfo) / sizeof(nid.szInfo[0]), message);

    SetLastError(0);
    BOOL ok = Shell_NotifyIconW(NIM_MODIFY, &nid);
    last_notify_error_ = ok ? 0 : GetLastError();
    if (ok) {
        has_shown_balloon_ = true;
    }
    return ok != FALSE;
}

void TrayController::show_context_menu(
    HWND owner_hwnd, const HeadsetState& state, bool window_visible) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }

    AppendMenuW(
        menu,
        MF_STRING,
        kTrayCmdToggle,
        window_visible ? L"Сховати вікно" : L"Відкрити вікно");
    SetMenuDefaultItem(menu, kTrayCmdToggle, FALSE);

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    bool online = (state.status == HeadsetStatus::Online);
    int active_eq = state.eq_preset.value_or(0);
    const wchar_t* eq_names[4] = {
        L"EQ 1: Signature Sound",
        L"EQ 2: Bass Boost",
        L"EQ 3: Bass + Treble",
        L"EQ 4: Vocal Boost",
    };
    for (int i = 0; i < 4; ++i) {
        UINT flags = MF_STRING | (online ? MF_ENABLED : MF_GRAYED);
        if (online && active_eq == (i + 1)) {
            flags |= MF_CHECKED;
        }
        AppendMenuW(menu, flags, static_cast<UINT_PTR>(kTrayCmdEq1 + i), eq_names[i]);
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kTrayCmdRefresh, L"Оновити");
    AppendMenuW(menu, MF_STRING, kTrayCmdRestartDongle, L"Перезапустити донгл");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kTrayCmdExit, L"Вихід");

    POINT pt = {};
    GetCursorPos(&pt);
    SetForegroundWindow(owner_hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, owner_hwnd, nullptr);
    PostMessageW(owner_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

}  // namespace tah
