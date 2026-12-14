#include "../src/config.h"
#include "../src/hid_client.h"
#include "../src/mic_monitor.h"
#include "../src/tray.h"
#include "../src/usb_tools.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int g_failed = 0;
int g_passed = 0;

#define EXPECT_TRUE(cond)                                                        \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);        \
            ++g_failed;                                                          \
        } else {                                                                 \
            ++g_passed;                                                          \
        }                                                                        \
    } while (0)

std::vector<uint8_t> pad62(const std::vector<uint8_t>& prefix) {
    std::vector<uint8_t> out = prefix;
    out.resize(62, 0x00);
    return out;
}

void test_hid_protocol() {
    // 1. Exact 62-byte Output Report 0x06
    std::vector<uint8_t> read_bat = {0x05, 0x5A, 0x03, 0x00, 0xD6, 0x0C, 0x00};
    auto rep = tah::build_output_report(0x80, read_bat);
    EXPECT_TRUE(rep.has_value());
    EXPECT_TRUE(rep->size() == 62);
    EXPECT_TRUE((*rep)[0] == 0x06);
    EXPECT_TRUE((*rep)[1] == 7);
    EXPECT_TRUE((*rep)[2] == 0x80);
    EXPECT_TRUE((*rep)[7] == 0xD6 && (*rep)[8] == 0x0C);
    EXPECT_TRUE((*rep)[61] == 0x00);

    // 2. Strictly forbidden 0x0CCE command is blocked
    std::vector<uint8_t> forbidden = {0x05, 0x5A, 0x02, 0x00, 0xCE, 0x0C};
    EXPECT_TRUE(!tah::validate_race_safety(forbidden));
    EXPECT_TRUE(!tah::build_output_report(0x80, forbidden).has_value());

    // 3. Battery parse with leading 05 5B ACK frame (real trace -> 93%)
    auto bat_rep = pad62({
        0x07, 0x10, 0x80,
        0x05, 0x5B, 0x03, 0x00, 0xD6, 0x0C, 0x00,
        0x05, 0x5D, 0x05, 0x00, 0xD6, 0x0C, 0x00, 0x00, 0x5D});
    auto bat_race = tah::extract_race_buffer(bat_rep);
    auto bat_lvl = tah::parse_battery_response(bat_race);
    EXPECT_TRUE(bat_lvl.has_value() && *bat_lvl == 93);

    // Out-of-range battery (>100) rejected
    EXPECT_TRUE(!tah::parse_battery_response({0x05, 0x5D, 0x05, 0x00, 0xD6, 0x0C, 0x00, 0x00, 0x65}).has_value());

    // 4. Multi-frame firmware response -> "1.0.4.1"
    std::vector<uint8_t> fw_race = {
        0x05, 0x5C, 0x03, 0x00, 0x80, 0x2C, 0x1C,
        0x05, 0x5B, 0x03, 0x00, 0x07, 0x1C, 0x00,
        0x05, 0x5D, 0x0C, 0x00, 0x07, 0x1C, 0x00, 0x00, 0x07,
        '1', '.', '0', '.', '4', '.', '1'};
    auto fw = tah::parse_firmware_response(fw_race);
    EXPECT_TRUE(fw.has_value() && *fw == "1.0.4.1");

    // 5. Audio params & EQ 1..4 guard (0 blocked)
    constexpr uint8_t kSubMic[2] = {0x21, 0x00};
    constexpr uint8_t kSubTones[2] = {0x20, 0x00};
    constexpr uint8_t kSubEq[2] = {0x00, 0x00};

    auto mic_val = tah::parse_audio_param_response(
        {0x05, 0x5B, 0x06, 0x00, 0x01, 0x09, 0x21, 0x00, 0x00, 0x1F}, kSubMic, 0, 31);
    EXPECT_TRUE(mic_val.has_value() && *mic_val == 31);

    auto tones_val = tah::parse_audio_param_response(
        {0x05, 0x5B, 0x06, 0x00, 0x01, 0x09, 0x20, 0x00, 0x00, 0x0F}, kSubTones, 0, 15);
    EXPECT_TRUE(tones_val.has_value() && *tones_val == 15);

    EXPECT_TRUE(!tah::parse_audio_param_response(
                     {0x05, 0x5B, 0x06, 0x00, 0x01, 0x09, 0x00, 0x00, 0x00, 0x00}, kSubEq, 1, 4)
                     .has_value());
    EXPECT_TRUE(!tah::parse_audio_param_response(
                     {0x05, 0x5B, 0x06, 0x00, 0x01, 0x09, 0x00, 0x00, 0x00, 0x05}, kSubEq, 1, 4)
                     .has_value());
    for (uint8_t p = 1; p <= 4; ++p) {
        auto eq_val = tah::parse_audio_param_response(
            {0x05, 0x5B, 0x06, 0x00, 0x01, 0x09, 0x00, 0x00, 0x00, p}, kSubEq, 1, 4);
        EXPECT_TRUE(eq_val.has_value() && *eq_val == p);
    }

    // Client strictly refuses EQ 0 and 5
    tah::TurtleHidClient client;
    EXPECT_TRUE(!client.set_eq_preset(0));
    EXPECT_TRUE(!client.set_eq_preset(5));
}

void test_mic_clipping_and_usb_tools() {
    // Silence -> not clipping
    std::vector<int16_t> silence(1600, 0);
    auto a_sil = tah::analyze_pcm16_samples(silence.data(), silence.size());
    EXPECT_TRUE(a_sil.rms_dbfs <= -100.0 && a_sil.clip_ratio == 0.0 && !a_sil.is_clipping);

    // Loud clean audio (20000) -> high RMS, 0% clipped -> false
    std::vector<int16_t> loud_clean(1600);
    for (size_t i = 0; i < loud_clean.size(); ++i) loud_clean[i] = (i % 2 == 0) ? 20000 : -20000;
    auto a_clean = tah::analyze_pcm16_samples(loud_clean.data(), loud_clean.size());
    EXPECT_TRUE(a_clean.rms_dbfs > -12.0 && a_clean.clip_ratio == 0.0 && !a_clean.is_clipping);

    // Quiet brief spike (2% clipped, low RMS ~ -17 dBFS < -16 dBFS) -> false
    std::vector<int16_t> spike(1000, 0);
    for (size_t i = 0; i < 20; ++i) spike[i] = 32767;
    auto a_spike = tah::analyze_pcm16_samples(spike.data(), spike.size());
    EXPECT_TRUE(a_spike.clip_ratio >= 0.004 && a_spike.rms_dbfs < -16.0 && !a_spike.is_clipping);

    // Ratio-based clipping (>= 0.4% samples >= 29500 at RMS > -16 dBFS) -> true
    std::vector<int16_t> clipped(2000);
    for (size_t i = 0; i < 2000; ++i) clipped[i] = (i % 2 == 0) ? 10000 : -10000;
    for (size_t i = 0; i < 10; ++i) clipped[i * 2] = 30000;  // 0.5% isolated peaks (no 4-run plateau)
    auto a_clip = tah::analyze_pcm16_samples(clipped.data(), clipped.size());
    EXPECT_TRUE(a_clip.rms_dbfs > -16.0 && a_clip.clip_ratio >= 0.004 && !a_clip.has_plateau && a_clip.is_clipping);

    // Plateau-based clipping (4 consecutive samples >= 29500 even when ratio < 0.4%) -> true
    std::vector<int16_t> plateau(4000);
    for (size_t i = 0; i < 4000; ++i) plateau[i] = (i % 2 == 0) ? 10000 : -10000;
    for (size_t i = 100; i < 104; ++i) plateau[i] = 29600;  // 0.1% ratio, 4-sample flat top
    auto a_plat = tah::analyze_pcm16_samples(plateau.data(), plateau.size());
    EXPECT_TRUE(a_plat.rms_dbfs > -16.0 && a_plat.clip_ratio < 0.004 && a_plat.has_plateau && a_plat.is_clipping);

    // 3 consecutive samples >= 29500 (< 4 plateau and < 0.4% ratio) -> false
    std::vector<int16_t> short_peak(4000);
    for (size_t i = 0; i < 4000; ++i) short_peak[i] = (i % 2 == 0) ? 10000 : -10000;
    for (size_t i = 100; i < 103; ++i) short_peak[i] = 29600;
    auto a_short = tah::analyze_pcm16_samples(short_peak.data(), short_peak.size());
    EXPECT_TRUE(!a_short.has_plateau && !a_short.is_clipping);

    // Sliding window: >= 3 clipped frames within 15 frames (3.0s) triggers EVEN WITH PAUSES between words
    tah::ClippingTracker tracker(15, 3, 35.0);
    double now = 100.0;
    EXPECT_TRUE(!tracker.update(true, now));   // 1/15
    now += 0.2;
    EXPECT_TRUE(!tracker.update(false, now));  // pause between words
    now += 0.2;
    EXPECT_TRUE(!tracker.update(false, now));  // pause between words
    now += 0.2;
    EXPECT_TRUE(!tracker.update(true, now));   // 2/15
    now += 0.2;
    EXPECT_TRUE(!tracker.update(false, now));  // pause
    now += 0.2;
    EXPECT_TRUE(tracker.update(true, now));    // 3rd clipped frame inside 3.0s window -> FIRES!
    double alert_ts = now;

    // Suppressed during 35s cooldown
    now = alert_ts + 15.0;
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(!tracker.update(true, now));
        now += 0.2;
    }

    // Old clipped frames expire once pushed out of 15-frame window
    now = alert_ts + 40.0;
    tracker.reset();
    EXPECT_TRUE(!tracker.update(true, now));
    EXPECT_TRUE(!tracker.update(true, now + 0.2));
    for (int i = 0; i < 14; ++i) {
        EXPECT_TRUE(!tracker.update(false, now + 0.4 + i * 0.2));
    }
    EXPECT_TRUE(tracker.clipped_count_in_window() == 1);
    EXPECT_TRUE(!tracker.update(false, now + 3.2));
    EXPECT_TRUE(tracker.clipped_count_in_window() == 0);
    // Triggers cleanly again after cooldown elapsed
    EXPECT_TRUE(!tracker.update(true, now + 4.0));
    EXPECT_TRUE(!tracker.update(true, now + 4.2));
    EXPECT_TRUE(tracker.update(true, now + 4.4));

    // Mic name & VID matching
    EXPECT_TRUE(tah::is_headset_mic_match(L"Headset Microphone (Stealth 600", L""));
    EXPECT_TRUE(tah::is_headset_mic_match(L"Turtle Beach Mic", L""));
    EXPECT_TRUE(tah::is_headset_mic_match(
        L"Headset Microphone (Xbox Contro",
        L"\\\\?\\usb#vid_10f5&pid_004c&iga_00#7&1234#{6994ad04}"));
    EXPECT_TRUE(!tah::is_headset_mic_match(
        L"Microphone (Realtek(R) Audio)",
        L"\\\\?\\hdaudio#func_01&ven_10ec#{6994ad04}"));

    // Parent composite USB selection (strictly ignores &MI_*, &IGA_*, HID\*)
    std::vector<std::wstring> devs = {
        L"HID\\VID_10F5&PID_004C&MI_03\\8&12345&0&0000",
        L"USB\\VID_10F5&PID_004C&MI_00\\7&12345&0&0000",
        L"USB\\VID_10F5&PID_004C&IGA_00\\7&26F0F6A8&1&0000",
        L"USB\\VID_10F5&PID_004C\\0000000000000000",
        L"USB\\VID_046D&PID_C539\\5&11111&0&1",
    };
    auto parent = tah::select_parent_dongle_instance_id(devs);
    EXPECT_TRUE(parent.has_value() && *parent == L"USB\\VID_10F5&PID_004C\\0000000000000000");

    std::vector<std::wstring> only_children = {
        L"USB\\VID_10F5&PID_004C&MI_00\\7&12345&0&0000",
        L"USB\\VID_10F5&PID_004C&IGA_00\\7&12345&0&0000",
        L"HID\\VID_10F5&PID_004B&MI_03\\8&12345&0&0000",
    };
    EXPECT_TRUE(!tah::select_parent_dongle_instance_id(only_children).has_value());
    EXPECT_TRUE(tah::is_valid_parent_dongle_id(L"USB\\VID_10F5&PID_004C\\0000000000000000"));
    EXPECT_TRUE(tah::is_valid_parent_dongle_id(L"USB\\VID_10F5&PID_004B\\ABCDEF"));
    EXPECT_TRUE(!tah::is_valid_parent_dongle_id(L"USB\\VID_10F5&PID_004C&MI_03\\7&12345&0&0000"));
    EXPECT_TRUE(!tah::is_valid_parent_dongle_id(L"USB\\VID_046D&PID_C539\\5&11111&0&1"));
}

void test_tray_notifier_and_icon() {
    tah::BatteryNotifier n;
    EXPECT_TRUE(!n.evaluate(50, true).has_value());
    auto a20 = n.evaluate(20, true);
    EXPECT_TRUE(a20.has_value());
    EXPECT_TRUE(!n.evaluate(18, true).has_value());  // One-shot
    auto a10 = n.evaluate(10, true);
    EXPECT_TRUE(a10.has_value());
    EXPECT_TRUE(!n.evaluate(8, true).has_value());   // One-shot
    EXPECT_TRUE(!n.evaluate(25, true).has_value());  // Resets hysteresis
    EXPECT_TRUE(n.evaluate(19, true).has_value());   // Fires again after recharge

    HICON ic1 = tah::create_battery_badge_icon(88, true);
    HICON ic2 = tah::create_battery_badge_icon(std::nullopt, false);
    EXPECT_TRUE(ic1 != nullptr);
    EXPECT_TRUE(ic2 != nullptr);
    if (ic1) DestroyIcon(ic1);
    if (ic2) DestroyIcon(ic2);
}

}  // namespace

int main() {
    test_hid_protocol();
    test_mic_clipping_and_usb_tools();
    test_tray_notifier_and_icon();
    std::printf("TAH_Light C++ unit tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
