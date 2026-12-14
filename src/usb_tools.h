#pragma once

#include <optional>
#include <string>
#include <vector>

namespace tah {

struct UsbActionResult {
    bool ok = false;
    bool cancelled = false;
    bool powercfg_ok = false;
    int registry_updated = 0;
    int registry_failed = 0;
    std::wstring instance_id;
    std::wstring message;
};

constexpr wchar_t kRestartSuccessHint[] =
    L"Донгл перезапущено. Якщо мікрофон не подає сигнал, "
    L"підніміть і опустіть штангу мікрофона.";

// Check whether the current process has Administrator privileges.
bool is_admin();

// Pure logic selector: strictly picks parent composite USB\VID_10F5&PID_004C|004B\<id> node.
std::optional<std::wstring> select_parent_dongle_instance_id(
    const std::vector<std::wstring>& device_ids);

// Enumerate present USB device instance IDs via cfgmgr32.dll.
std::vector<std::wstring> list_present_usb_device_ids();

// Find the active parent composite USB dongle instance ID.
std::optional<std::wstring> find_parent_dongle_instance_id();

// Restart parent composite USB dongle node via pnputil.exe /restart-device (UAC on click).
UsbActionResult restart_dongle();

// Apply powercfg USB Selective Suspend=0 (AC/DC) + VID_10F5 registry keys directly.
UsbActionResult apply_usb_power_fix_in_process();

// Apply USB power fix, elevating self via --apply-usb-power-fix if not already admin.
UsbActionResult disable_usb_power_saving(const std::wstring& app_data_dir);

// Headless elevated helper entrypoint invoked via --apply-usb-power-fix <path>.
int run_elevated_power_fix_cli(const std::wstring& result_path);

}  // namespace tah
