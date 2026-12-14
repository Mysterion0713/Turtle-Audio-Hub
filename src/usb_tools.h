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
    std::wstring method;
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

// Validate that an instance ID is a safe parent composite VID_10F5 dongle node.
bool is_valid_parent_dongle_id(const std::wstring& instance_id);

// Enumerate present USB device instance IDs via cfgmgr32.dll.
std::vector<std::wstring> list_present_usb_device_ids();

// Find the active parent composite USB dongle instance ID.
std::optional<std::wstring> find_parent_dongle_instance_id();

// Execute multi-stage dongle reset directly in an elevated process:
// 1) pnputil /disable-device -> 1200ms -> /enable-device
// 2) SetupAPI DIF_PROPERTYCHANGE (DICS_DISABLE/ENABLE or DICS_PROPCHANGE)
// 3) Hardware fallback: IOCTL_USB_HUB_CYCLE_PORT on the parent USB Hub
UsbActionResult restart_dongle_in_process(const std::wstring& instance_id);

// Restart parent composite USB dongle node (elevating self via --restart-dongle on click if needed).
UsbActionResult restart_dongle(const std::wstring& app_data_dir);

// Headless elevated helper entrypoint invoked via --restart-dongle "<InstanceId>" ["<result_path>"].
int run_elevated_restart_dongle_cli(
    const std::wstring& instance_id, const std::wstring& result_path = L"");

// Apply powercfg USB Selective Suspend=0 (AC/DC) + VID_10F5 registry keys directly.
UsbActionResult apply_usb_power_fix_in_process();

// Apply USB power fix, elevating self via --apply-usb-power-fix if not already admin.
UsbActionResult disable_usb_power_saving(const std::wstring& app_data_dir);

// Headless elevated helper entrypoint invoked via --apply-usb-power-fix <path>.
int run_elevated_power_fix_cli(const std::wstring& result_path);

}  // namespace tah
