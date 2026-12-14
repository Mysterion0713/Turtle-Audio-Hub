#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace tah {

constexpr uint16_t kVendorId = 0x10F5;
constexpr uint16_t kUsagePage = 0xFF13;
constexpr uint16_t kUsage = 0x0001;

constexpr uint8_t kOutputReportId = 0x06;
constexpr uint8_t kInputReportId = 0x07;
constexpr size_t kReportSize = 62;
constexpr DWORD kReadDelayMs = 200;
constexpr DWORD kFollowupDelayMs = 100;

constexpr int kEqPresetMin = 1;
constexpr int kEqPresetMax = 4;

// Strictly forbidden RACE command (0x0CCE freezes the HID endpoint).
constexpr uint16_t kForbiddenCmdBatteryVoltage = 0x0CCE;

struct DeviceProfile {
    uint16_t pid;
    const wchar_t* name;
    uint8_t headset_recipient;
    bool has_dongle;
};

struct DetectedDevice {
    std::wstring path;
    DeviceProfile profile;
    size_t output_report_len = kReportSize;
    size_t input_report_len = kReportSize;
};

enum class HeadsetStatus {
    NoDongle,
    Offline,
    Online,
};

struct HeadsetState {
    HeadsetStatus status = HeadsetStatus::NoDongle;
    std::wstring status_label = L"Донгл не знайдено";
    uint16_t pid = 0;
    std::wstring device_name;
    bool has_dongle = false;
    bool xbox_gip_mode = false;
    std::optional<int> battery;
    std::optional<int> mic_monitor;
    std::optional<int> tones;
    std::optional<int> eq_preset;
    std::string dongle_fw;
    std::string headset_fw;
    std::wstring updated_at;
};

// Pure RACE protocol builders, guards, and parsers (exposed for unit testing).
bool validate_race_safety(const std::vector<uint8_t>& race_bytes);
std::optional<std::vector<uint8_t>> build_output_report(
    uint8_t recipient, const std::vector<uint8_t>& race_bytes);
std::vector<uint8_t> extract_race_buffer(const std::vector<uint8_t>& report);
std::vector<std::vector<uint8_t>> find_race_frames(
    const std::vector<uint8_t>& race, const uint8_t expected_cmd[2] = nullptr);
std::optional<int> parse_battery_response(const std::vector<uint8_t>& race);
std::optional<std::string> parse_firmware_response(const std::vector<uint8_t>& race);
std::optional<int> parse_audio_param_response(
    const std::vector<uint8_t>& race, const uint8_t subkey[2], int min_val, int max_val);

// Thread-safe native Win32 HID client for Turtle Beach Stealth 600 Gen 2 (Airoha AB1565 RACE).
class TurtleHidClient {
public:
    explicit TurtleHidClient(std::function<void()> on_gip_reconnected = nullptr);
    ~TurtleHidClient();

    TurtleHidClient(const TurtleHidClient&) = delete;
    TurtleHidClient& operator=(const TurtleHidClient&) = delete;

    void reset_connection();
    bool has_hid_target() const;
    std::optional<DetectedDevice> detect_device();

    HeadsetState poll_state(bool force_full = false);
    HeadsetState get_cached_state();

    bool set_mic_monitor(int level);
    bool set_tones(int level);
    bool set_eq_preset(int preset);  // Strictly 1..4; 0 is rejected.

private:
    struct TransactResult {
        bool ok = false;
        std::vector<uint8_t> report;
        std::vector<uint8_t> race;
    };

    TransactResult transact_raw(
        uint8_t recipient,
        const std::vector<uint8_t>& race_bytes,
        bool expect_data_frame,
        const DetectedDevice* device_hint = nullptr);

    std::optional<int> read_battery(const DetectedDevice& dev);
    std::optional<std::string> read_firmware(uint8_t recipient, const DetectedDevice& dev);
    std::optional<int> read_mic_monitor(const DetectedDevice& dev);
    std::optional<int> read_tones(const DetectedDevice& dev);
    std::optional<int> read_eq_preset(const DetectedDevice& dev);
    bool write_audio_param(const std::vector<uint8_t>& payload);

    static std::wstring now_time_str();
    static bool is_path_openable(const std::wstring& path);

    CRITICAL_SECTION io_lock_;
    CRITICAL_SECTION state_lock_;
    uint64_t write_seq_ = 0;
    uint16_t cached_pid_ = 0;
    std::string cached_dongle_fw_;
    std::string cached_headset_fw_;
    HeadsetState last_state_;
};

}  // namespace tah
