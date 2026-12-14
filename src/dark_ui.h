#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace tah {

namespace theme {
// Exact modern dark palette
constexpr COLORREF kWindowBg = RGB(0x12, 0x14, 0x18);       // #121418
constexpr COLORREF kCardBg = RGB(0x1B, 0x1F, 0x26);         // #1B1F26
constexpr COLORREF kCardBorder = RGB(0x2A, 0x30, 0x3C);     // #2A303C

constexpr COLORREF kBtnNormal = RGB(0x24, 0x2A, 0x35);      // #242A35
constexpr COLORREF kBtnHover = RGB(0x2F, 0x37, 0x46);       // #2F3746
constexpr COLORREF kBtnPressed = RGB(0x1D, 0x23, 0x2D);     // #1D232D
constexpr COLORREF kBtnDisabled = RGB(0x1E, 0x22, 0x2A);    // #1E222A
constexpr COLORREF kBtnBorder = RGB(0x32, 0x3A, 0x49);      // #323A49
constexpr COLORREF kBtnBorderHover = RGB(0x43, 0x4E, 0x63); // #434E63

constexpr COLORREF kAccent = RGB(0x10, 0xB9, 0x81);         // #10B981
constexpr COLORREF kAccentHover = RGB(0x16, 0xC9, 0x8E);    // #16C98E
constexpr COLORREF kAccentPressed = RGB(0x0D, 0x9F, 0x6E);  // #0D9F6E
constexpr COLORREF kAccentText = RGB(0x04, 0x21, 0x17);     // High-contrast dark on emerald

constexpr COLORREF kBatTrack = RGB(0x26, 0x2C, 0x36);       // #262C36
constexpr COLORREF kBatGood = RGB(0x22, 0xC5, 0x5E);        // #22C55E (>20%)
constexpr COLORREF kBatWarn = RGB(0xEA, 0xB3, 0x08);        // #EAB308 (11-20%)
constexpr COLORREF kBatCrit = RGB(0xEF, 0x44, 0x44);        // #EF4444 (<=10%)

constexpr COLORREF kSliderTrack = RGB(0x2D, 0x35, 0x42);    // #2D3542
constexpr COLORREF kTextPrimary = RGB(0xF3, 0xF4, 0xF6);    // #F3F4F6
constexpr COLORREF kTextMuted = RGB(0x9C, 0xA3, 0xAF);      // #9CA3AF
constexpr COLORREF kTextDim = RGB(0x6B, 0x72, 0x80);        // #6B7280
}  // namespace theme

// 32-bit top-down DIB back-buffer for flicker-free anti-aliased GDI drawing.
class DibCanvas {
public:
    DibCanvas(HDC ref_dc, int width, int height);
    ~DibCanvas();

    DibCanvas(const DibCanvas&) = delete;
    DibCanvas& operator=(const DibCanvas&) = delete;

    bool valid() const { return dc_ != nullptr && pixels_ != nullptr; }
    HDC dc() const { return dc_; }
    int width() const { return width_; }
    int height() const { return height_; }

    void clear(COLORREF color);
    void fill_rounded_rect(
        float x,
        float y,
        float w,
        float h,
        float radius,
        COLORREF fill_color,
        COLORREF border_color = CLR_INVALID,
        float border_width = 0.0f);
    void fill_circle(
        float cx,
        float cy,
        float radius,
        COLORREF fill_color,
        COLORREF border_color = CLR_INVALID,
        float border_width = 0.0f);
    void draw_text(
        const std::wstring& text,
        RECT rc,
        HFONT font,
        COLORREF color,
        UINT format);
    void blit_to(HDC dst_dc, int dst_x = 0, int dst_y = 0) const;

private:
    void blend_pixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, float alpha);

    HDC dc_ = nullptr;
    HBITMAP bmp_ = nullptr;
    HGDIOBJ old_bmp_ = nullptr;
    uint32_t* pixels_ = nullptr;
    int width_ = 0;
    int height_ = 0;
};

// Apply Windows 10/11 dark titlebar, rounded corners, and matching caption color via dwmapi.dll.
void apply_dark_window_frame(HWND hwnd);

// Create crisp ClearType Segoe UI font scaled to DPI.
HFONT create_segoe_font(int pt_size, int weight, int dpi);

// Draw a modern flat rounded owner-drawn button (normal/hover/pressed/disabled/active accent).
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
    bool focused);

// Draw a modern dark pill toggle switch (OFF #2D3542 / ON #10B981).
void draw_pill_switch(
    HDC dst_dc,
    const RECT& rc,
    bool checked,
    bool enabled,
    bool hovered,
    bool focused);

// Draw custom dark trackbar (thin rounded #2D3542 track, #10B981 left fill, circular thumb).
void draw_dark_trackbar(
    HDC dst_dc,
    const RECT& client_rc,
    const RECT& channel_rc,
    const RECT& thumb_rc,
    bool enabled,
    bool hovered,
    bool focused,
    int dpi);

}  // namespace tah
