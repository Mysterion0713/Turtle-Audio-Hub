#include "dark_ui.h"

#include <dwmapi.h>

#include <algorithm>
#include <cmath>

namespace tah {

namespace {

inline uint8_t col_r(COLORREF c) { return static_cast<uint8_t>(c & 0xFF); }
inline uint8_t col_g(COLORREF c) { return static_cast<uint8_t>((c >> 8) & 0xFF); }
inline uint8_t col_b(COLORREF c) { return static_cast<uint8_t>((c >> 16) & 0xFF); }

inline uint32_t pack_bgrx(uint8_t r, uint8_t g, uint8_t b) {
    return 0xFF000000u |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

inline uint8_t clamp_u8(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return static_cast<uint8_t>(v + 0.5f);
}

// Signed distance to a rounded box centered at (cx, cy) with half-extents (hx, hy) and radius r.
float sdf_rounded_box(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = std::fabs(px - cx) - (hx - r);
    float qy = std::fabs(py - cy) - (hy - r);
    float ox = std::max(qx, 0.0f);
    float oy = std::max(qy, 0.0f);
    float outside = std::sqrt(ox * ox + oy * oy);
    float inside = std::min(std::max(qx, qy), 0.0f);
    return outside + inside - r;
}

}  // namespace

DibCanvas::DibCanvas(HDC ref_dc, int width, int height)
    : width_(std::max(1, width)), height_(std::max(1, height)) {
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width_;
    bmi.bmiHeader.biHeight = -height_;  // Top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    dc_ = CreateCompatibleDC(ref_dc);
    if (!dc_) {
        return;
    }
    void* bits = nullptr;
    bmp_ = CreateDIBSection(dc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp_ || !bits) {
        if (bmp_) {
            DeleteObject(bmp_);
            bmp_ = nullptr;
        }
        DeleteDC(dc_);
        dc_ = nullptr;
        return;
    }
    pixels_ = static_cast<uint32_t*>(bits);
    old_bmp_ = SelectObject(dc_, bmp_);
}

DibCanvas::~DibCanvas() {
    if (dc_) {
        if (old_bmp_) {
            SelectObject(dc_, old_bmp_);
        }
        if (bmp_) {
            DeleteObject(bmp_);
        }
        DeleteDC(dc_);
    }
}

void DibCanvas::clear(COLORREF color) {
    if (!valid()) return;
    uint32_t px = pack_bgrx(col_r(color), col_g(color), col_b(color));
    int total = width_ * height_;
    for (int i = 0; i < total; ++i) {
        pixels_[i] = px;
    }
}

void DibCanvas::blend_pixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, float alpha) {
    if (x < 0 || y < 0 || x >= width_ || y >= height_ || alpha <= 0.0f) {
        return;
    }
    uint32_t& dst = pixels_[y * width_ + x];
    if (alpha >= 0.999f) {
        dst = pack_bgrx(r, g, b);
        return;
    }
    uint8_t dr = static_cast<uint8_t>((dst >> 16) & 0xFF);
    uint8_t dg = static_cast<uint8_t>((dst >> 8) & 0xFF);
    uint8_t db = static_cast<uint8_t>(dst & 0xFF);
    float inv = 1.0f - alpha;
    uint8_t nr = clamp_u8(r * alpha + dr * inv);
    uint8_t ng = clamp_u8(g * alpha + dg * inv);
    uint8_t nb = clamp_u8(b * alpha + db * inv);
    dst = pack_bgrx(nr, ng, nb);
}

void DibCanvas::fill_rounded_rect(
    float x,
    float y,
    float w,
    float h,
    float radius,
    COLORREF fill_color,
    COLORREF border_color,
    float border_width) {
    if (!valid() || w <= 0.0f || h <= 0.0f) {
        return;
    }

    float r = std::max(0.0f, std::min(radius, std::min(w, h) * 0.5f));
    float cx = x + w * 0.5f;
    float cy = y + h * 0.5f;
    float hx = w * 0.5f;
    float hy = h * 0.5f;

    int x0 = std::max(0, static_cast<int>(std::floor(x - 1.0f)));
    int y0 = std::max(0, static_cast<int>(std::floor(y - 1.0f)));
    int x1 = std::min(width_ - 1, static_cast<int>(std::ceil(x + w + 1.0f)));
    int y1 = std::min(height_ - 1, static_cast<int>(std::ceil(y + h + 1.0f)));

    uint8_t fr = col_r(fill_color);
    uint8_t fg = col_g(fill_color);
    uint8_t fb = col_b(fill_color);

    bool has_border = (border_color != CLR_INVALID && border_width > 0.0f);
    uint8_t br = has_border ? col_r(border_color) : 0;
    uint8_t bg = has_border ? col_g(border_color) : 0;
    uint8_t bb = has_border ? col_b(border_color) : 0;

    for (int py = y0; py <= y1; ++py) {
        float sy = static_cast<float>(py) + 0.5f;
        for (int px = x0; px <= x1; ++px) {
            float sx = static_cast<float>(px) + 0.5f;
            float d = sdf_rounded_box(sx, sy, cx, cy, hx, hy, r);
            float cov = std::max(0.0f, std::min(1.0f, 0.5f - d));
            if (cov <= 0.0f) {
                continue;
            }
            if (has_border) {
                float bt = std::max(0.0f, std::min(1.0f, (d + border_width) + 0.5f));
                uint8_t cr = clamp_u8(fr * (1.0f - bt) + br * bt);
                uint8_t cg = clamp_u8(fg * (1.0f - bt) + bg * bt);
                uint8_t cb = clamp_u8(fb * (1.0f - bt) + bb * bt);
                blend_pixel(px, py, cr, cg, cb, cov);
            } else {
                blend_pixel(px, py, fr, fg, fb, cov);
            }
        }
    }
}

void DibCanvas::fill_circle(
    float cx,
    float cy,
    float radius,
    COLORREF fill_color,
    COLORREF border_color,
    float border_width) {
    if (!valid() || radius <= 0.0f) {
        return;
    }

    int x0 = std::max(0, static_cast<int>(std::floor(cx - radius - 1.5f)));
    int y0 = std::max(0, static_cast<int>(std::floor(cy - radius - 1.5f)));
    int x1 = std::min(width_ - 1, static_cast<int>(std::ceil(cx + radius + 1.5f)));
    int y1 = std::min(height_ - 1, static_cast<int>(std::ceil(cy + radius + 1.5f)));

    uint8_t fr = col_r(fill_color);
    uint8_t fg = col_g(fill_color);
    uint8_t fb = col_b(fill_color);

    bool has_border = (border_color != CLR_INVALID && border_width > 0.0f);
    uint8_t br = has_border ? col_r(border_color) : 0;
    uint8_t bg = has_border ? col_g(border_color) : 0;
    uint8_t bb = has_border ? col_b(border_color) : 0;

    for (int py = y0; py <= y1; ++py) {
        float dy = (static_cast<float>(py) + 0.5f) - cy;
        for (int px = x0; px <= x1; ++px) {
            float dx = (static_cast<float>(px) + 0.5f) - cx;
            float d = std::sqrt(dx * dx + dy * dy) - radius;
            float cov = std::max(0.0f, std::min(1.0f, 0.5f - d));
            if (cov <= 0.0f) {
                continue;
            }
            if (has_border) {
                float bt = std::max(0.0f, std::min(1.0f, (d + border_width) + 0.5f));
                uint8_t cr = clamp_u8(fr * (1.0f - bt) + br * bt);
                uint8_t cg = clamp_u8(fg * (1.0f - bt) + bg * bt);
                uint8_t cb = clamp_u8(fb * (1.0f - bt) + bb * bt);
                blend_pixel(px, py, cr, cg, cb, cov);
            } else {
                blend_pixel(px, py, fr, fg, fb, cov);
            }
        }
    }
}

void DibCanvas::draw_text(
    const std::wstring& text,
    RECT rc,
    HFONT font,
    COLORREF color,
    UINT format) {
    if (!valid() || text.empty()) {
        return;
    }
    GdiFlush();
    HGDIOBJ old_font = font ? SelectObject(dc_, font) : nullptr;
    SetBkMode(dc_, TRANSPARENT);
    SetTextColor(dc_, color);
    DrawTextW(dc_, text.c_str(), static_cast<int>(text.size()), &rc, format);
    if (old_font) {
        SelectObject(dc_, old_font);
    }
}

void DibCanvas::blit_to(HDC dst_dc, int dst_x, int dst_y) const {
    if (!valid()) return;
    GdiFlush();
    BitBlt(dst_dc, dst_x, dst_y, width_, height_, dc_, 0, 0, SRCCOPY);
}

void apply_dark_window_frame(HWND hwnd) {
    if (!hwnd) return;
    // DWMWA_USE_IMMERSIVE_DARK_MODE = 20 (Windows 10 20H1+ / Windows 11), fallback 19
    BOOL dark = TRUE;
    HRESULT hr = DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    if (FAILED(hr)) {
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }

    // DWMWA_WINDOW_CORNER_PREFERENCE = 33, DWMWCP_ROUND = 2 (Windows 11)
    DWORD corner = 2;
    DwmSetWindowAttribute(hwnd, 33, &corner, sizeof(corner));

    // DWMWA_CAPTION_COLOR = 35, DWMWA_TEXT_COLOR = 36 (Windows 11 seamless dark titlebar)
    COLORREF caption_col = theme::kWindowBg;
    DwmSetWindowAttribute(hwnd, 35, &caption_col, sizeof(caption_col));
    COLORREF text_col = theme::kTextPrimary;
    DwmSetWindowAttribute(hwnd, 36, &text_col, sizeof(text_col));
}

HFONT create_segoe_font(int pt_size, int weight, int dpi) {
    int height = -MulDiv(pt_size, dpi > 0 ? dpi : 96, 72);
    return CreateFontW(
        height,
        0,
        0,
        0,
        weight,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_TT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS,
        L"Segoe UI");
}

void draw_dark_button(
    HDC dst_dc,
    const RECT& rc,
    const std::wstring& text,
    HFONT font,
    int dpi,
    bool enabled,
    bool hovered,
    bool pressed,
    bool active_accent,
    bool focused) {
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    DibCanvas canvas(dst_dc, w, h);
    if (!canvas.valid()) return;

    canvas.clear(theme::kCardBg);

    COLORREF bg = theme::kBtnNormal;
    COLORREF border = theme::kBtnBorder;
    COLORREF fg = theme::kTextPrimary;

    if (!enabled) {
        bg = theme::kBtnDisabled;
        border = theme::kCardBorder;
        fg = theme::kTextDim;
    } else if (active_accent) {
        bg = pressed ? theme::kAccentPressed : (hovered ? theme::kAccentHover : theme::kAccent);
        border = bg;
        fg = theme::kAccentText;
    } else if (pressed) {
        bg = theme::kBtnPressed;
        border = theme::kBtnBorderHover;
    } else if (hovered) {
        bg = theme::kBtnHover;
        border = theme::kBtnBorderHover;
    }

    if (focused && enabled && !active_accent) {
        border = theme::kAccent;
    }

    float radius = static_cast<float>(MulDiv(7, dpi, 96));
    canvas.fill_rounded_rect(
        0.5f, 0.5f, static_cast<float>(w) - 1.0f, static_cast<float>(h) - 1.0f,
        radius, bg, border, 1.0f);

    RECT text_rc = {6, 0, w - 6, h};
    if (pressed && enabled) {
        OffsetRect(&text_rc, 0, 1);
    }
    canvas.draw_text(
        text, text_rc, font, fg, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    canvas.blit_to(dst_dc, rc.left, rc.top);
}

void draw_pill_switch(
    HDC dst_dc,
    const RECT& rc,
    bool checked,
    bool enabled,
    bool hovered,
    bool focused) {
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    DibCanvas canvas(dst_dc, w, h);
    if (!canvas.valid()) return;

    canvas.clear(theme::kCardBg);

    float pad = 1.5f;
    float track_w = static_cast<float>(w) - pad * 2.0f;
    float track_h = static_cast<float>(h) - pad * 2.0f;
    float radius = track_h * 0.5f;

    COLORREF track_bg = checked
        ? (hovered ? theme::kAccentHover : theme::kAccent)
        : (hovered ? theme::kBtnHover : theme::kSliderTrack);
    COLORREF track_border = checked
        ? track_bg
        : (focused ? theme::kAccent : theme::kBtnBorderHover);
    COLORREF knob_col = checked ? RGB(0xFF, 0xFF, 0xFF) : RGB(0xD1, 0xD5, 0xDB);

    if (!enabled) {
        track_bg = theme::kBtnDisabled;
        track_border = theme::kCardBorder;
        knob_col = theme::kTextDim;
    }

    canvas.fill_rounded_rect(
        pad, pad, track_w, track_h, radius, track_bg, track_border, 1.0f);

    float knob_r = (track_h - 6.0f) * 0.5f;
    if (knob_r < 3.0f) knob_r = 3.0f;
    float knob_cy = static_cast<float>(h) * 0.5f;
    float knob_cx = checked
        ? (static_cast<float>(w) - pad - radius)
        : (pad + radius);

    canvas.fill_circle(knob_cx, knob_cy, knob_r, knob_col);
    canvas.blit_to(dst_dc, rc.left, rc.top);
}

void draw_dark_trackbar(
    HDC dst_dc,
    const RECT& client_rc,
    const RECT& channel_rc,
    const RECT& thumb_rc,
    bool enabled,
    bool hovered,
    bool focused,
    int dpi) {
    int w = client_rc.right - client_rc.left;
    int h = client_rc.bottom - client_rc.top;
    if (w <= 0 || h <= 0) return;

    DibCanvas canvas(dst_dc, w, h);
    if (!canvas.valid()) return;

    canvas.clear(theme::kCardBg);

    float track_h = static_cast<float>(std::max(4, MulDiv(5, dpi, 96)));
    float cy = static_cast<float>(h) * 0.5f;
    float track_x = static_cast<float>(channel_rc.left);
    float track_w = static_cast<float>(std::max<LONG>(1, channel_rc.right - channel_rc.left));
    float track_y = cy - track_h * 0.5f;
    float track_r = track_h * 0.5f;

    // Inactive dark track
    canvas.fill_rounded_rect(
        track_x, track_y, track_w, track_h, track_r, theme::kSliderTrack);

    // Active green fill left of thumb center
    float thumb_cx = (static_cast<float>(thumb_rc.left) + static_cast<float>(thumb_rc.right)) * 0.5f;
    float fill_w = std::max(0.0f, std::min(track_w, thumb_cx - track_x));
    if (fill_w > 1.0f) {
        COLORREF fill_col = enabled ? theme::kAccent : theme::kBtnBorder;
        canvas.fill_rounded_rect(
            track_x, track_y, fill_w, track_h, track_r, fill_col);
    }

    // Circular modern thumb
    float thumb_r = static_cast<float>(std::max(6, MulDiv(hovered ? 8 : 7, dpi, 96)));
    float ring_w = static_cast<float>(std::max(2, MulDiv(2, dpi, 96)));
    if (enabled) {
        COLORREF ring_col = (hovered || focused) ? theme::kAccentHover : theme::kAccent;
        canvas.fill_circle(thumb_cx, cy, thumb_r, theme::kTextPrimary, ring_col, ring_w);
    } else {
        canvas.fill_circle(thumb_cx, cy, thumb_r - 1.0f, theme::kTextDim, theme::kBtnBorder, 1.5f);
    }

    canvas.blit_to(dst_dc, client_rc.left, client_rc.top);
}

}  // namespace tah
