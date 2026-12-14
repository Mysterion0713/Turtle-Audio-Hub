#include "hid_client.h"
#include "gip_unlocker.h"

#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace tah {

namespace {

// Verified Airoha RACE read payloads (1-to-1 with Python v1.1.0).
const std::vector<uint8_t> kRaceReadBattery = {0x05, 0x5A, 0x03, 0x00, 0xD6, 0x0C, 0x00};
const std::vector<uint8_t> kRaceReadFirmware = {0x05, 0x5A, 0x03, 0x00, 0x07, 0x1C, 0x00};
const std::vector<uint8_t> kRaceReadMicMonitor = {0x05, 0x5A, 0x04, 0x00, 0x01, 0x09, 0x21, 0x00};
const std::vector<uint8_t> kRaceReadTones = {0x05, 0x5A, 0x04, 0x00, 0x01, 0x09, 0x20, 0x00};
const std::vector<uint8_t> kRaceReadEq = {0x05, 0x5A, 0x04, 0x00, 0x01, 0x09, 0x00, 0x00};

constexpr uint8_t kCmdBattery[2] = {0xD6, 0x0C};
constexpr uint8_t kCmdFirmware[2] = {0x07, 0x1C};
constexpr uint8_t kCmdAudioGet[2] = {0x01, 0x09};
constexpr uint8_t kCmdAudioSet[2] = {0x00, 0x09};

constexpr uint8_t kSubkeyMicMonitor[2] = {0x21, 0x00};
constexpr uint8_t kSubkeyTones[2] = {0x20, 0x00};
constexpr uint8_t kSubkeyEq[2] = {0x00, 0x00};

// Priority order: wireless transmitters first, then direct USB-C headset connection.
constexpr DeviceProfile kSupportedProfiles[3] = {
    {0x004C, L"Stealth 600 Gen 2 Xbox/GIP Dongle", 0x80, true},
    {0x004B, L"Stealth 600 Gen 2 USB/PC Dongle", 0x80, true},
    {0x0049, L"Stealth 600 Gen 2 USB-C Direct", 0x00, false},
};

const DeviceProfile* find_profile_by_pid(uint16_t pid) {
    for (const auto& p : kSupportedProfiles) {
        if (p.pid == pid) {
            return &p;
        }
    }
    return nullptr;
}

struct RawHidCandidate {
    uint16_t pid;
    uint16_t usage;
    std::wstring path;
    size_t out_len;
    size_t in_len;
};

std::vector<RawHidCandidate> enumerate_hid_candidates() {
    std::vector<RawHidCandidate> out;
    GUID hid_guid = {};
    HidD_GetHidGuid(&hid_guid);

    HDEVINFO dev_info = SetupDiGetClassDevsW(
        &hid_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (dev_info == INVALID_HANDLE_VALUE) {
        return out;
    }

    SP_DEVICE_INTERFACE_DATA if_data = {};
    if_data.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);

    for (DWORD idx = 0;
         SetupDiEnumDeviceInterfaces(dev_info, nullptr, &hid_guid, idx, &if_data);
         ++idx) {
        DWORD req_size = 0;
        SetupDiGetDeviceInterfaceDetailW(dev_info, &if_data, nullptr, 0, &req_size, nullptr);
        if (req_size == 0) {
            continue;
        }

        std::vector<uint8_t> detail_buf(req_size, 0);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (!SetupDiGetDeviceInterfaceDetailW(
                dev_info, &if_data, detail, req_size, nullptr, nullptr)) {
            continue;
        }

        std::wstring dev_path(detail->DevicePath);
        HANDLE h = CreateFileW(
            dev_path.c_str(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }

        HIDD_ATTRIBUTES attrs = {};
        attrs.Size = sizeof(HIDD_ATTRIBUTES);
        bool match = false;
        RawHidCandidate cand = {};

        if (HidD_GetAttributes(h, &attrs) &&
            attrs.VendorID == kVendorId &&
            find_profile_by_pid(attrs.ProductID) != nullptr) {
            PHIDP_PREPARSED_DATA ppd = nullptr;
            if (HidD_GetPreparsedData(h, &ppd) && ppd) {
                HIDP_CAPS caps = {};
                if (HidP_GetCaps(ppd, &caps) == HIDP_STATUS_SUCCESS &&
                    caps.UsagePage == kUsagePage) {
                    cand.pid = attrs.ProductID;
                    cand.usage = caps.Usage;
                    cand.path = dev_path;
                    cand.out_len = caps.OutputReportByteLength >= kReportSize
                        ? caps.OutputReportByteLength
                        : kReportSize;
                    cand.in_len = caps.InputReportByteLength >= kReportSize
                        ? caps.InputReportByteLength
                        : kReportSize;
                    match = true;
                }
                HidD_FreePreparsedData(ppd);
            }
        }
        CloseHandle(h);

        if (match) {
            out.push_back(std::move(cand));
        }
    }

    SetupDiDestroyDeviceInfoList(dev_info);
    return out;
}

bool write_hid_overlapped(HANDLE h, const std::vector<uint8_t>& buf, DWORD timeout_ms) {
    OVERLAPPED ol = {};
    ol.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ol.hEvent) {
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &written, &ol);
    if (!ok) {
        DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            DWORD wait_res = WaitForSingleObject(ol.hEvent, timeout_ms);
            if (wait_res == WAIT_OBJECT_0) {
                ok = GetOverlappedResult(h, &ol, &written, FALSE);
            } else {
                CancelIoEx(h, &ol);
                ok = FALSE;
            }
        }
    }

    CloseHandle(ol.hEvent);
    return ok != FALSE;
}

}  // namespace

bool validate_race_safety(const std::vector<uint8_t>& race_bytes) {
    if (race_bytes.size() < 6 || race_bytes.size() > (kReportSize - 3)) {
        return false;
    }
    uint16_t cmd_id = static_cast<uint16_t>(race_bytes[4]) |
                      (static_cast<uint16_t>(race_bytes[5]) << 8);
    if (cmd_id == kForbiddenCmdBatteryVoltage) {
        return false;
    }
    return true;
}

std::optional<std::vector<uint8_t>> build_output_report(
    uint8_t recipient, const std::vector<uint8_t>& race_bytes) {
    if (!validate_race_safety(race_bytes)) {
        return std::nullopt;
    }
    std::vector<uint8_t> report(kReportSize, 0x00);
    report[0] = kOutputReportId;
    report[1] = static_cast<uint8_t>(race_bytes.size());
    report[2] = recipient;
    std::memcpy(report.data() + 3, race_bytes.data(), race_bytes.size());
    return report;
}

std::vector<uint8_t> extract_race_buffer(const std::vector<uint8_t>& report) {
    if (report.size() < 4 || report[0] != kInputReportId) {
        return {};
    }
    size_t race_len = report[1];
    if (race_len == 0) {
        return {};
    }
    size_t end_idx = std::min(static_cast<size_t>(3) + race_len, report.size());
    if (end_idx <= 3) {
        return {};
    }
    return std::vector<uint8_t>(report.begin() + 3, report.begin() + static_cast<ptrdiff_t>(end_idx));
}

std::vector<std::vector<uint8_t>> find_race_frames(
    const std::vector<uint8_t>& race, const uint8_t expected_cmd[2]) {
    std::vector<std::vector<uint8_t>> frames;
    size_t length = race.size();
    size_t idx = 0;
    while (idx + 6 <= length) {
        if (race[idx] == 0x05 &&
            (race[idx + 1] == 0x5D || race[idx + 1] == 0x5B || race[idx + 1] == 0x5C)) {
            uint8_t frame_type = race[idx + 1];
            size_t payload_len =
                static_cast<size_t>(race[idx + 2]) | (static_cast<size_t>(race[idx + 3]) << 8);
            if (payload_len >= 2) {
                size_t frame_end = std::min(idx + 4 + payload_len, length);
                if (frame_type == 0x5D || frame_type == 0x5B) {
                    size_t frame_len = frame_end - idx;
                    if (frame_len >= 6 &&
                        (!expected_cmd ||
                         (race[idx + 4] == expected_cmd[0] && race[idx + 5] == expected_cmd[1]))) {
                        frames.emplace_back(
                            race.begin() + static_cast<ptrdiff_t>(idx),
                            race.begin() + static_cast<ptrdiff_t>(frame_end));
                    }
                }
                if (idx + 4 + payload_len <= length) {
                    idx += 4 + payload_len;
                    continue;
                }
            }
        }
        ++idx;
    }
    return frames;
}

std::optional<int> parse_battery_response(const std::vector<uint8_t>& race) {
    auto frames = find_race_frames(race, kCmdBattery);
    static constexpr uint8_t kExactPrefix[8] = {0x05, 0x5D, 0x05, 0x00, 0xD6, 0x0C, 0x00, 0x00};
    for (const auto& f : frames) {
        if (f.size() >= 9 && std::memcmp(f.data(), kExactPrefix, 8) == 0) {
            int level = f[8];
            if (level >= 0 && level <= 100) {
                return level;
            }
        }
    }
    for (const auto& f : frames) {
        if (f[1] == 0x5D && f.size() >= 9 && f[6] == 0x00) {
            int level = f[8];
            if (level >= 0 && level <= 100) {
                return level;
            }
        }
    }
    return std::nullopt;
}

std::optional<std::string> parse_firmware_response(const std::vector<uint8_t>& race) {
    auto frames = find_race_frames(race, kCmdFirmware);
    std::stable_sort(frames.begin(), frames.end(), [](const auto& a, const auto& b) {
        int pa = (a[1] == 0x5D) ? 0 : 1;
        int pb = (b[1] == 0x5D) ? 0 : 1;
        return pa < pb;
    });

    for (const auto& f : frames) {
        if (f.size() <= 6) {
            continue;
        }
        size_t start = 6;
        size_t end = f.size();
        while (start < end && f[start] == 0x00) {
            ++start;
        }
        while (end > start && f[end - 1] == 0x00) {
            --end;
        }
        if (start >= end) {
            continue;
        }
        size_t trimmed_len = end - start;
        if (trimmed_len > 1 && f[start] == static_cast<uint8_t>(trimmed_len - 1)) {
            uint8_t b0 = f[start];
            bool is_ver_start =
                (b0 >= '0' && b0 <= '9') || b0 == 'v' || b0 == 'V';
            if (b0 < 0x20 || !is_ver_start) {
                ++start;
            }
        }

        std::string text;
        text.reserve(end - start);
        for (size_t i = start; i < end; ++i) {
            uint8_t b = f[i];
            if ((b >= 0x20 && b < 0x7F) || b >= 0x80) {
                text.push_back(static_cast<char>(b));
            }
        }
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
            text.erase(text.begin());
        }
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
            text.pop_back();
        }
        if (!text.empty()) {
            return text;
        }
    }
    return std::nullopt;
}

std::optional<int> parse_audio_param_response(
    const std::vector<uint8_t>& race, const uint8_t subkey[2], int min_val, int max_val) {
    auto frames = find_race_frames(race, kCmdAudioGet);
    std::stable_sort(frames.begin(), frames.end(), [](const auto& a, const auto& b) {
        int pa = (a[1] == 0x5D) ? 0 : 1;
        int pb = (b[1] == 0x5D) ? 0 : 1;
        return pa < pb;
    });

    for (const auto& f : frames) {
        if (f.size() >= 10) {
            bool has_subkey =
                (f[6] == subkey[0] && f[7] == subkey[1]) ||
                (f[7] == subkey[0] && f[8] == subkey[1]);
            if (has_subkey) {
                int val = f[9];
                if (val >= min_val && val <= max_val) {
                    return val;
                }
            }
        }
    }
    return std::nullopt;
}

TurtleHidClient::TurtleHidClient(std::function<void()> on_gip_reconnected) {
    InitializeCriticalSection(&io_lock_);
    InitializeCriticalSection(&state_lock_);
    last_state_.updated_at = now_time_str();

    auto& unlocker = AirohaGipUnlocker::instance();
    unlocker.set_has_hid_target_fn([this]() { return this->has_hid_target(); });
    if (on_gip_reconnected) {
        unlocker.add_reconnect_callback(std::move(on_gip_reconnected));
    }
}

TurtleHidClient::~TurtleHidClient() {
    DeleteCriticalSection(&io_lock_);
    DeleteCriticalSection(&state_lock_);
}

std::wstring TurtleHidClient::now_time_str() {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t buf[16] = {};
    swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

void TurtleHidClient::reset_connection() {
    EnterCriticalSection(&io_lock_);
    cached_pid_ = 0;
    cached_dongle_fw_.clear();
    cached_headset_fw_.clear();
    LeaveCriticalSection(&io_lock_);
}

bool TurtleHidClient::is_path_openable(const std::wstring& path) {
    HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(h);
    return true;
}

bool TurtleHidClient::has_hid_target() const {
    return !enumerate_hid_candidates().empty();
}

std::optional<DetectedDevice> TurtleHidClient::detect_device() {
    auto candidates = enumerate_hid_candidates();
    if (candidates.empty()) {
        return std::nullopt;
    }

    for (const auto& profile : kSupportedProfiles) {
        std::vector<const RawHidCandidate*> matching;
        for (const auto& c : candidates) {
            if (c.pid == profile.pid) {
                matching.push_back(&c);
            }
        }
        if (matching.empty()) {
            continue;
        }
        std::stable_sort(matching.begin(), matching.end(), [](const RawHidCandidate* a, const RawHidCandidate* b) {
            int pa = (a->usage == kUsage) ? 0 : 1;
            int pb = (b->usage == kUsage) ? 0 : 1;
            return pa < pb;
        });

        for (const RawHidCandidate* c : matching) {
            if (is_path_openable(c->path)) {
                DetectedDevice dev;
                dev.path = c->path;
                dev.profile = profile;
                dev.output_report_len = c->out_len;
                dev.input_report_len = c->in_len;
                return dev;
            }
        }
    }

    return std::nullopt;
}

TurtleHidClient::TransactResult TurtleHidClient::transact_raw(
    uint8_t recipient,
    const std::vector<uint8_t>& race_bytes,
    bool expect_data_frame,
    const DetectedDevice* device_hint) {
    TransactResult res;
    auto maybe_out = build_output_report(recipient, race_bytes);
    if (!maybe_out.has_value()) {
        return res;
    }

    EnterCriticalSection(&io_lock_);

    for (int attempt = 0; attempt < 2; ++attempt) {
        std::optional<DetectedDevice> target;
        if (attempt == 0 && device_hint != nullptr) {
            target = *device_hint;
        } else {
            target = detect_device();
        }
        if (!target.has_value()) {
            reset_connection();
            LeaveCriticalSection(&io_lock_);
            return res;
        }

        HANDLE h = CreateFileW(
            target->path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            reset_connection();
            device_hint = nullptr;
            continue;
        }

        std::vector<uint8_t> out_buf = *maybe_out;
        if (target->output_report_len > out_buf.size()) {
            out_buf.resize(target->output_report_len, 0x00);
        }

        if (!write_hid_overlapped(h, out_buf, 1000)) {
            CloseHandle(h);
            reset_connection();
            device_hint = nullptr;
            continue;
        }

        Sleep(kReadDelayMs);

        std::vector<uint8_t> in_buf(std::max(kReportSize, target->input_report_len), 0x00);
        in_buf[0] = kInputReportId;
        if (!HidD_GetInputReport(h, in_buf.data(), static_cast<ULONG>(in_buf.size()))) {
            CloseHandle(h);
            reset_connection();
            device_hint = nullptr;
            continue;
        }

        if (in_buf.size() > kReportSize) {
            in_buf.resize(kReportSize);
        }
        auto race = extract_race_buffer(in_buf);

        if (expect_data_frame && !race.empty()) {
            auto frames = find_race_frames(race);
            bool has_5d = false;
            bool has_5b = false;
            for (const auto& f : frames) {
                if (f[1] == 0x5D) has_5d = true;
                if (f[1] == 0x5B) has_5b = true;
            }
            if (!has_5d && has_5b) {
                Sleep(kFollowupDelayMs);
                std::vector<uint8_t> followup(std::max(kReportSize, target->input_report_len), 0x00);
                followup[0] = kInputReportId;
                if (HidD_GetInputReport(h, followup.data(), static_cast<ULONG>(followup.size()))) {
                    if (followup.size() > kReportSize) {
                        followup.resize(kReportSize);
                    }
                    auto followup_race = extract_race_buffer(followup);
                    if (!followup_race.empty()) {
                        in_buf = std::move(followup);
                        race = std::move(followup_race);
                    }
                }
            }
        }

        CloseHandle(h);
        res.ok = true;
        res.report = std::move(in_buf);
        res.race = std::move(race);
        LeaveCriticalSection(&io_lock_);
        return res;
    }

    LeaveCriticalSection(&io_lock_);
    return res;
}

std::optional<int> TurtleHidClient::read_battery(const DetectedDevice& dev) {
    auto tx = transact_raw(dev.profile.headset_recipient, kRaceReadBattery, true, &dev);
    if (!tx.ok || tx.race.empty()) {
        return std::nullopt;
    }
    return parse_battery_response(tx.race);
}

std::optional<std::string> TurtleHidClient::read_firmware(
    uint8_t recipient, const DetectedDevice& dev) {
    auto tx = transact_raw(recipient, kRaceReadFirmware, true, &dev);
    if (!tx.ok || tx.race.empty()) {
        return std::nullopt;
    }
    return parse_firmware_response(tx.race);
}

std::optional<int> TurtleHidClient::read_mic_monitor(const DetectedDevice& dev) {
    auto tx = transact_raw(dev.profile.headset_recipient, kRaceReadMicMonitor, false, &dev);
    if (!tx.ok || tx.race.empty()) {
        return std::nullopt;
    }
    return parse_audio_param_response(tx.race, kSubkeyMicMonitor, 0, 31);
}

std::optional<int> TurtleHidClient::read_tones(const DetectedDevice& dev) {
    auto tx = transact_raw(dev.profile.headset_recipient, kRaceReadTones, false, &dev);
    if (!tx.ok || tx.race.empty()) {
        return std::nullopt;
    }
    return parse_audio_param_response(tx.race, kSubkeyTones, 0, 15);
}

std::optional<int> TurtleHidClient::read_eq_preset(const DetectedDevice& dev) {
    auto tx = transact_raw(dev.profile.headset_recipient, kRaceReadEq, false, &dev);
    if (!tx.ok || tx.race.empty()) {
        return std::nullopt;
    }
    return parse_audio_param_response(tx.race, kSubkeyEq, kEqPresetMin, kEqPresetMax);
}

bool TurtleHidClient::write_audio_param(const std::vector<uint8_t>& payload) {
    auto target = detect_device();
    if (!target.has_value()) {
        reset_connection();
        return false;
    }
    auto tx = transact_raw(target->profile.headset_recipient, payload, false, &(*target));
    if (!tx.ok) {
        reset_connection();
        return false;
    }
    if (!tx.race.empty()) {
        auto acks = find_race_frames(tx.race, kCmdAudioSet);
        (void)acks;
    }
    return true;
}

bool TurtleHidClient::set_mic_monitor(int level) {
    int clamped = std::max(0, std::min(31, level));
    std::vector<uint8_t> payload = {
        0x05, 0x5A, 0x05, 0x00, 0x00, 0x09, 0x21, 0x00, static_cast<uint8_t>(clamped)};
    bool ok = write_audio_param(payload);
    if (ok) {
        EnterCriticalSection(&state_lock_);
        ++write_seq_;
        last_state_.mic_monitor = clamped;
        last_state_.updated_at = now_time_str();
        LeaveCriticalSection(&state_lock_);
    }
    return ok;
}

bool TurtleHidClient::set_tones(int level) {
    int clamped = std::max(0, std::min(15, level));
    std::vector<uint8_t> payload = {
        0x05, 0x5A, 0x05, 0x00, 0x00, 0x09, 0x20, 0x00, static_cast<uint8_t>(clamped)};
    bool ok = write_audio_param(payload);
    if (ok) {
        EnterCriticalSection(&state_lock_);
        ++write_seq_;
        last_state_.tones = clamped;
        last_state_.updated_at = now_time_str();
        LeaveCriticalSection(&state_lock_);
    }
    return ok;
}

bool TurtleHidClient::set_eq_preset(int preset) {
    // Strictly 1..4; index 0 is invalid and forbidden.
    if (preset < kEqPresetMin || preset > kEqPresetMax) {
        return false;
    }
    std::vector<uint8_t> payload = {
        0x05, 0x5A, 0x05, 0x00, 0x00, 0x09, 0x00, 0x00, static_cast<uint8_t>(preset)};
    bool ok = write_audio_param(payload);
    if (ok) {
        EnterCriticalSection(&state_lock_);
        ++write_seq_;
        last_state_.eq_preset = preset;
        last_state_.updated_at = now_time_str();
        LeaveCriticalSection(&state_lock_);
    }
    return ok;
}

HeadsetState TurtleHidClient::get_cached_state() {
    EnterCriticalSection(&state_lock_);
    HeadsetState copy = last_state_;
    LeaveCriticalSection(&state_lock_);
    return copy;
}

HeadsetState TurtleHidClient::poll_state(bool force_full) {
    if (force_full) {
        reset_connection();
    }

    EnterCriticalSection(&state_lock_);
    uint64_t seq_before = write_seq_;
    HeadsetState prev_state = last_state_;
    LeaveCriticalSection(&state_lock_);

    auto& unlocker = AirohaGipUnlocker::instance();
    unlocker.ensure_registered();

    auto target = detect_device();
    if (!target.has_value()) {
        if (unlocker.poke_and_wait_for_hid(3.5)) {
            target = detect_device();
        }
    }

    auto commit_state = [this](const HeadsetState& st) -> HeadsetState {
        EnterCriticalSection(&state_lock_);
        last_state_ = st;
        LeaveCriticalSection(&state_lock_);
        return st;
    };

    if (!target.has_value()) {
        reset_connection();
        HeadsetState st;
        st.status = HeadsetStatus::NoDongle;
        st.status_label = L"Донгл не знайдено";
        st.xbox_gip_mode = is_xbox_gip_dongle_present();
        st.updated_at = now_time_str();
        return commit_state(st);
    }

    DeviceProfile profile = target->profile;
    if (cached_pid_ != profile.pid) {
        reset_connection();
        cached_pid_ = profile.pid;
    }

    std::string dongle_fw;
    if (profile.has_dongle) {
        auto fw = read_firmware(0x00, *target);
        if (!fw.has_value()) {
            target = detect_device();
            if (!target.has_value()) {
                reset_connection();
                HeadsetState st;
                st.status = HeadsetStatus::NoDongle;
                st.status_label = L"Донгл не знайдено";
                st.xbox_gip_mode = is_xbox_gip_dongle_present();
                st.updated_at = now_time_str();
                return commit_state(st);
            }
            profile = target->profile;
            dongle_fw = cached_dongle_fw_;
        } else {
            dongle_fw = *fw;
            cached_dongle_fw_ = dongle_fw;
        }
    }

    auto battery = read_battery(*target);
    if (!battery.has_value()) {
        cached_headset_fw_.clear();
        if (!detect_device().has_value()) {
            reset_connection();
            HeadsetState st;
            st.status = HeadsetStatus::NoDongle;
            st.status_label = L"Донгл не знайдено";
            st.xbox_gip_mode = is_xbox_gip_dongle_present();
            st.updated_at = now_time_str();
            return commit_state(st);
        }

        HeadsetState st;
        st.status = HeadsetStatus::Offline;
        st.status_label = L"Offline";
        st.pid = profile.pid;
        st.device_name = profile.name;
        st.has_dongle = profile.has_dongle;
        st.dongle_fw = dongle_fw;
        st.updated_at = now_time_str();
        return commit_state(st);
    }

    bool need_full = force_full ||
                     prev_state.status != HeadsetStatus::Online ||
                     cached_headset_fw_.empty();
    if (need_full || cached_headset_fw_.empty()) {
        auto fw = read_firmware(profile.headset_recipient, *target);
        if (fw.has_value()) {
            cached_headset_fw_ = *fw;
        }
    }

    auto mic_monitor = read_mic_monitor(*target);
    auto tones = read_tones(*target);
    auto eq_preset = read_eq_preset(*target);

    EnterCriticalSection(&state_lock_);
    bool user_wrote = (write_seq_ != seq_before);
    const HeadsetState& current = last_state_;

    HeadsetState st;
    st.status = HeadsetStatus::Online;
    st.status_label = L"Online";
    st.pid = profile.pid;
    st.device_name = profile.name;
    st.has_dongle = profile.has_dongle;
    st.xbox_gip_mode = false;
    st.battery = battery;
    st.mic_monitor = (user_wrote && current.mic_monitor.has_value())
        ? current.mic_monitor
        : (mic_monitor.has_value() ? mic_monitor : prev_state.mic_monitor);
    st.tones = (user_wrote && current.tones.has_value())
        ? current.tones
        : (tones.has_value() ? tones : prev_state.tones);
    st.eq_preset = (user_wrote && current.eq_preset.has_value())
        ? current.eq_preset
        : (eq_preset.has_value() ? eq_preset : prev_state.eq_preset);
    st.dongle_fw = dongle_fw;
    st.headset_fw = cached_headset_fw_;
    st.updated_at = now_time_str();

    last_state_ = st;
    LeaveCriticalSection(&state_lock_);
    return st;
}

}  // namespace tah
