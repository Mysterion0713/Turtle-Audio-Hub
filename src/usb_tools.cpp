#include "usb_tools.h"
#include "config.h"

#include <windows.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>

namespace tah {

namespace {

constexpr wchar_t kUsbSubgroupGuid[] = L"2a737441-1930-4402-8d77-b2bebba308a3";
constexpr wchar_t kUsbSelectiveSuspendGuid[] = L"48e6b7a6-50f5-4782-a5d4-53bb8f07e226";

// GUID_DEVINTERFACE_USB_HUB = {f18a0e88-c30c-11d0-8815-00a0c906bed8}
constexpr GUID kGuidDevInterfaceUsbHub = {
    0xF18A0E88, 0xC30C, 0x11D0, {0x88, 0x15, 0x00, 0xA0, 0xC9, 0x06, 0xBE, 0xD8}};

// CTL_CODE(FILE_DEVICE_USB (0x22), USB_HUB_CYCLE_PORT (273), METHOD_BUFFERED (0), FILE_ANY_ACCESS (0))
constexpr DWORD kIoctlUsbHubCyclePort = 0x00220444;

constexpr DWORD kDisableEnablePauseMs = 1200;

#pragma pack(push, 1)
struct UsbCyclePortParams {
    ULONG ConnectionIndex;
    ULONG StatusReturned;
};
#pragma pack(pop)

struct ExecWaitResult {
    bool ok = false;
    int exit_code = -1;
    std::wstring status;
};

std::wstring to_upper(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(towupper(ch));
    }
    return s;
}

std::wstring trim_ws(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && iswspace(s[start])) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && iswspace(s[end - 1])) {
        --end;
    }
    return s.substr(start, end - start);
}

bool file_exists_w(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

std::wstring get_system32_exe(const wchar_t* exe_name) {
    wchar_t sys_dir[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::wstring(sys_dir) + L"\\" + exe_name;
    }
    return std::wstring(L"C:\\Windows\\System32\\") + exe_name;
}

ExecWaitResult shell_execute_wait(
    const std::wstring& executable,
    const std::wstring& parameters,
    bool elevate,
    DWORD timeout_ms) {
    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.hwnd = nullptr;
    sei.lpVerb = elevate ? L"runas" : nullptr;
    sei.lpFile = executable.c_str();
    sei.lpParameters = parameters.c_str();
    std::wstring dir;
    size_t slash = executable.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        dir = executable.substr(0, slash);
        sei.lpDirectory = dir.c_str();
    }
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        DWORD err = GetLastError();
        if (err == ERROR_CANCELLED) {
            return {false, static_cast<int>(ERROR_CANCELLED), L"cancelled"};
        }
        return {false, static_cast<int>(err), L"win32_error_" + std::to_wstring(err)};
    }

    if (!sei.hProcess) {
        return {true, 0, L"ok"};
    }

    DWORD wait_res = WaitForSingleObject(sei.hProcess, timeout_ms);
    if (wait_res != WAIT_OBJECT_0) {
        CloseHandle(sei.hProcess);
        return {false, -2, L"timeout"};
    }

    DWORD exit_code = 0;
    BOOL got_code = GetExitCodeProcess(sei.hProcess, &exit_code);
    CloseHandle(sei.hProcess);
    if (!got_code) {
        return {false, -3, L"exit_code_failed"};
    }

    return {exit_code == 0, static_cast<int>(exit_code), L"ok"};
}

bool is_pnputil_ok(const ExecWaitResult& exec) {
    return exec.ok || exec.exit_code == 0 || exec.exit_code == 3010;
}

bool setupapi_change_state(const std::wstring& instance_id, DWORD state_change, DWORD& err_out) {
    err_out = 0;
    HDEVINFO hdev = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (hdev == INVALID_HANDLE_VALUE) {
        err_out = GetLastError();
        return false;
    }

    SP_DEVINFO_DATA dev_data = {};
    dev_data.cbSize = sizeof(dev_data);
    if (!SetupDiOpenDeviceInfoW(hdev, instance_id.c_str(), nullptr, 0, &dev_data)) {
        err_out = GetLastError();
        SetupDiDestroyDeviceInfoList(hdev);
        return false;
    }

    SP_PROPCHANGE_PARAMS params = {};
    params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
    params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
    params.StateChange = state_change;
    params.Scope = DICS_FLAG_GLOBAL;
    params.HwProfile = 0;

    bool ok = false;
    if (SetupDiSetClassInstallParamsW(
            hdev, &dev_data, &params.ClassInstallHeader, sizeof(params))) {
        if (SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, hdev, &dev_data)) {
            ok = true;
        } else {
            err_out = GetLastError();
        }
    } else {
        err_out = GetLastError();
    }

    SetupDiDestroyDeviceInfoList(hdev);
    return ok;
}

// Stage 1: Two-step pnputil /disable-device -> 1200ms -> /enable-device.
bool try_pnputil_disable_enable(
    const std::wstring& instance_id, std::wstring& diag_out) {
    std::wstring pnputil_exe = get_system32_exe(L"pnputil.exe");
    if (!file_exists_w(pnputil_exe)) {
        diag_out = L"pnputil.exe не знайдено";
        return false;
    }

    ExecWaitResult dis = shell_execute_wait(
        pnputil_exe, L"/disable-device \"" + instance_id + L"\"", false, 15000);
    if (!is_pnputil_ok(dis)) {
        diag_out = L"pnputil disable код " + std::to_wstring(dis.exit_code);
        return false;
    }

    Sleep(kDisableEnablePauseMs);

    ExecWaitResult en = shell_execute_wait(
        pnputil_exe, L"/enable-device \"" + instance_id + L"\"", false, 15000);
    if (is_pnputil_ok(en)) {
        return true;
    }

    // Safety net: never leave the dongle disabled if pnputil enable returned an error.
    DEVINST devinst = 0;
    std::wstring mutable_id = instance_id;
    if (CM_Locate_DevNodeW(&devinst, &mutable_id[0], CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS ||
        CM_Locate_DevNodeW(&devinst, &mutable_id[0], CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
        if (CM_Enable_DevNode(devinst, 0) == CR_SUCCESS) {
            return true;
        }
    }
    DWORD dummy_err = 0;
    if (setupapi_change_state(instance_id, DICS_ENABLE, dummy_err)) {
        return true;
    }

    diag_out = L"pnputil enable код " + std::to_wstring(en.exit_code);
    return false;
}

// Stage 2: SetupAPI DIF_PROPERTYCHANGE (DICS_DISABLE -> 1200ms -> DICS_ENABLE, or DICS_PROPCHANGE).
bool try_setupapi_reset(
    const std::wstring& instance_id, std::wstring& method_out, std::wstring& diag_out) {
    DWORD err_dis = 0;
    if (setupapi_change_state(instance_id, DICS_DISABLE, err_dis)) {
        Sleep(kDisableEnablePauseMs);
        DWORD err_en = 0;
        if (setupapi_change_state(instance_id, DICS_ENABLE, err_en)) {
            method_out = L"setupapi_disable_enable";
            return true;
        }
        // Safety fallback via CM_Enable_DevNode
        DEVINST devinst = 0;
        std::wstring mutable_id = instance_id;
        if (CM_Locate_DevNodeW(&devinst, &mutable_id[0], CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS &&
            CM_Enable_DevNode(devinst, 0) == CR_SUCCESS) {
            method_out = L"setupapi_disable_cm_enable";
            return true;
        }
        diag_out = L"SetupAPI enable код " + std::to_wstring(err_en);
        return false;
    }

    DWORD err_prop = 0;
    if (setupapi_change_state(instance_id, DICS_PROPCHANGE, err_prop)) {
        Sleep(800);
        method_out = L"setupapi_propchange";
        return true;
    }

    diag_out = L"SetupAPI disable=" + std::to_wstring(err_dis) +
               L", propchange=" + std::to_wstring(err_prop);
    return false;
}

// Stage 3: Hardware-level USB port power/enumeration cycle via IOCTL_USB_HUB_CYCLE_PORT on parent hub.
bool try_usb_hub_cycle_port(const std::wstring& instance_id, std::wstring& diag_out) {
    DEVINST devinst = 0;
    std::wstring mutable_id = instance_id;
    CONFIGRET cr = CM_Locate_DevNodeW(&devinst, &mutable_id[0], CM_LOCATE_DEVNODE_NORMAL);
    if (cr != CR_SUCCESS) {
        diag_out = L"CyclePort: вузол не знайдено (CR=" + std::to_wstring(cr) + L")";
        return false;
    }

    DWORD port_num = 0;
    ULONG reg_type = 0;
    ULONG port_size = sizeof(port_num);
    cr = CM_Get_DevNode_Registry_PropertyW(
        devinst, CM_DRP_ADDRESS, &reg_type, &port_num, &port_size, 0);
    if (cr != CR_SUCCESS || port_num == 0) {
        diag_out = L"CyclePort: не вдалося отримати номер USB-порту (CR=" +
                   std::to_wstring(cr) + L")";
        return false;
    }

    DEVINST parent_inst = 0;
    cr = CM_Get_Parent(&parent_inst, devinst, 0);
    if (cr != CR_SUCCESS) {
        diag_out = L"CyclePort: не знайдено батьківський USB-хаб (CR=" +
                   std::to_wstring(cr) + L")";
        return false;
    }

    wchar_t parent_id[MAX_DEVICE_ID_LEN] = {};
    cr = CM_Get_Device_IDW(parent_inst, parent_id, MAX_DEVICE_ID_LEN, 0);
    if (cr != CR_SUCCESS || parent_id[0] == L'\0') {
        diag_out = L"CyclePort: не вдалося прочитати ID хаба (CR=" +
                   std::to_wstring(cr) + L")";
        return false;
    }

    GUID hub_guid = kGuidDevInterfaceUsbHub;
    ULONG iface_len = 0;
    cr = CM_Get_Device_Interface_List_SizeW(
        &iface_len, &hub_guid, parent_id, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || iface_len <= 1) {
        diag_out = L"CyclePort: інтерфейс USB-хаба недоступний (CR=" +
                   std::to_wstring(cr) + L")";
        return false;
    }

    std::vector<wchar_t> iface_buf(iface_len, L'\0');
    cr = CM_Get_Device_Interface_ListW(
        &hub_guid, parent_id, iface_buf.data(), iface_len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || iface_buf[0] == L'\0') {
        diag_out = L"CyclePort: не вдалося отримати шлях хаба (CR=" +
                   std::to_wstring(cr) + L")";
        return false;
    }

    HANDLE h_hub = CreateFileW(
        iface_buf.data(),
        GENERIC_WRITE | GENERIC_READ,
        FILE_SHARE_WRITE | FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (h_hub == INVALID_HANDLE_VALUE) {
        h_hub = CreateFileW(
            iface_buf.data(),
            GENERIC_WRITE,
            FILE_SHARE_WRITE | FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
    }
    if (h_hub == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        diag_out = L"CyclePort: CreateFileW хаба помилка " + std::to_wstring(err);
        return false;
    }

    UsbCyclePortParams params = {};
    params.ConnectionIndex = port_num;
    params.StatusReturned = 0;
    DWORD bytes_ret = 0;

    BOOL io_ok = DeviceIoControl(
        h_hub,
        kIoctlUsbHubCyclePort,
        &params,
        sizeof(params),
        &params,
        sizeof(params),
        &bytes_ret,
        nullptr);
    DWORD io_err = io_ok ? 0 : GetLastError();
    CloseHandle(h_hub);

    if (!io_ok) {
        diag_out = L"CyclePort: DeviceIoControl порт #" + std::to_wstring(port_num) +
                   L" помилка " + std::to_wstring(io_err);
        return false;
    }

    // Give Windows a brief moment to complete USB port re-enumeration.
    Sleep(1000);
    return true;
}

void disable_vid_10f5_registry_power_management(
    int& updated_out,
    int& failed_out,
    std::vector<std::wstring>& errors_out) {
    updated_out = 0;
    failed_out = 0;

    const wchar_t* buses[] = {L"USB", L"HID"};
    for (const wchar_t* bus : buses) {
        std::wstring bus_path = std::wstring(L"SYSTEM\\CurrentControlSet\\Enum\\") + bus;
        HKEY bus_key = nullptr;
        LONG open_res = RegOpenKeyExW(
            HKEY_LOCAL_MACHINE, bus_path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &bus_key);
        if (open_res != ERROR_SUCCESS) {
            errors_out.push_back(bus_path + L": open failed (" + std::to_wstring(open_res) + L")");
            continue;
        }

        std::vector<std::wstring> matching_devs;
        wchar_t name_buf[512];
        for (DWORD idx = 0;; ++idx) {
            DWORD name_len = static_cast<DWORD>(sizeof(name_buf) / sizeof(name_buf[0]));
            LONG enum_res = RegEnumKeyExW(
                bus_key, idx, name_buf, &name_len, nullptr, nullptr, nullptr, nullptr);
            if (enum_res != ERROR_SUCCESS) {
                break;
            }
            std::wstring dev_name(name_buf, name_len);
            std::wstring upper = to_upper(dev_name);
            if (upper.rfind(L"VID_10F5", 0) == 0) {
                matching_devs.push_back(dev_name);
            }
        }
        RegCloseKey(bus_key);

        for (const std::wstring& dev_name : matching_devs) {
            std::wstring dev_path = bus_path + L"\\" + dev_name;
            HKEY dev_key = nullptr;
            LONG dev_res = RegOpenKeyExW(
                HKEY_LOCAL_MACHINE, dev_path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &dev_key);
            if (dev_res != ERROR_SUCCESS) {
                ++failed_out;
                errors_out.push_back(dev_path + L": open failed");
                continue;
            }

            std::vector<std::wstring> instances;
            for (DWORD idx = 0;; ++idx) {
                DWORD name_len = static_cast<DWORD>(sizeof(name_buf) / sizeof(name_buf[0]));
                LONG enum_res = RegEnumKeyExW(
                    dev_key, idx, name_buf, &name_len, nullptr, nullptr, nullptr, nullptr);
                if (enum_res != ERROR_SUCCESS) {
                    break;
                }
                instances.emplace_back(name_buf, name_len);
            }
            RegCloseKey(dev_key);

            for (const std::wstring& inst : instances) {
                std::wstring params_path = dev_path + L"\\" + inst + L"\\Device Parameters";
                HKEY params_key = nullptr;
                LONG create_res = RegCreateKeyExW(
                    HKEY_LOCAL_MACHINE,
                    params_path.c_str(),
                    0,
                    nullptr,
                    REG_OPTION_NON_VOLATILE,
                    KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY,
                    nullptr,
                    &params_key,
                    nullptr);
                if (create_res != ERROR_SUCCESS) {
                    ++failed_out;
                    errors_out.push_back(params_path + L": access denied (" + std::to_wstring(create_res) + L")");
                    continue;
                }

                DWORD zero = 0;
                LONG r1 = RegSetValueExW(
                    params_key,
                    L"SelectiveSuspendEnabled",
                    0,
                    REG_DWORD,
                    reinterpret_cast<const BYTE*>(&zero),
                    sizeof(zero));
                LONG r2 = RegSetValueExW(
                    params_key,
                    L"EnhancedPowerManagementEnabled",
                    0,
                    REG_DWORD,
                    reinterpret_cast<const BYTE*>(&zero),
                    sizeof(zero));
                LONG r3 = RegSetValueExW(
                    params_key,
                    L"DeviceSelectiveSuspended",
                    0,
                    REG_DWORD,
                    reinterpret_cast<const BYTE*>(&zero),
                    sizeof(zero));
                RegCloseKey(params_key);

                if (r1 == ERROR_SUCCESS && r2 == ERROR_SUCCESS && r3 == ERROR_SUCCESS) {
                    ++updated_out;
                } else {
                    ++failed_out;
                    errors_out.push_back(params_path + L": set value failed");
                }
            }
        }
    }
}

}  // namespace

bool is_admin() {
    return IsUserAnAdmin() != FALSE;
}

bool is_valid_parent_dongle_id(const std::wstring& instance_id) {
    return select_parent_dongle_instance_id({instance_id}).has_value();
}

std::optional<std::wstring> select_parent_dongle_instance_id(
    const std::vector<std::wstring>& device_ids) {
    struct Candidate {
        int priority;
        std::wstring id;
    };
    std::vector<Candidate> matches;

    for (const std::wstring& raw_id : device_ids) {
        std::wstring dev_id = trim_ws(raw_id);
        if (dev_id.empty()) {
            continue;
        }
        size_t p1 = dev_id.find(L'\\');
        if (p1 == std::wstring::npos) {
            continue;
        }
        size_t p2 = dev_id.find(L'\\', p1 + 1);
        if (p2 == std::wstring::npos || dev_id.find(L'\\', p2 + 1) != std::wstring::npos) {
            continue;
        }

        std::wstring enumerator = to_upper(dev_id.substr(0, p1));
        std::wstring hw_id = to_upper(dev_id.substr(p1 + 1, p2 - p1 - 1));
        std::wstring instance = trim_ws(dev_id.substr(p2 + 1));

        if (enumerator != L"USB" || instance.empty()) {
            continue;
        }
        // Strictly exclude child composite interfaces (&MI_*, &IGA_*, &COL*).
        if (hw_id.find(L"&MI_") != std::wstring::npos ||
            hw_id.find(L"&IGA_") != std::wstring::npos ||
            hw_id.find(L"&COL") != std::wstring::npos) {
            continue;
        }

        if (hw_id == L"VID_10F5&PID_004C") {
            matches.push_back({0, dev_id});
        } else if (hw_id == L"VID_10F5&PID_004B") {
            matches.push_back({1, dev_id});
        }
    }

    if (matches.empty()) {
        return std::nullopt;
    }
    std::sort(matches.begin(), matches.end(), [](const Candidate& a, const Candidate& b) {
        return a.priority < b.priority;
    });
    return matches[0].id;
}

std::vector<std::wstring> list_present_usb_device_ids() {
    std::vector<std::wstring> result;
    const ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG buf_len = 0;
    if (CM_Get_Device_ID_List_SizeW(&buf_len, L"USB", flags) != CR_SUCCESS || buf_len <= 1) {
        return result;
    }
    std::vector<wchar_t> buf(buf_len, L'\0');
    if (CM_Get_Device_ID_ListW(L"USB", buf.data(), buf_len, flags) != CR_SUCCESS) {
        return result;
    }

    const wchar_t* ptr = buf.data();
    const wchar_t* end = buf.data() + buf.size();
    while (ptr < end && *ptr != L'\0') {
        size_t len = wcslen(ptr);
        result.emplace_back(ptr, len);
        ptr += len + 1;
    }
    return result;
}

std::optional<std::wstring> find_parent_dongle_instance_id() {
    return select_parent_dongle_instance_id(list_present_usb_device_ids());
}

UsbActionResult restart_dongle_in_process(const std::wstring& instance_id) {
    UsbActionResult res;
    res.instance_id = trim_ws(instance_id);

    if (!is_valid_parent_dongle_id(res.instance_id)) {
        res.message = L"Некоректний USB Instance ID (дозволено лише батьківський вузол VID_10F5&PID_004C/004B).";
        return res;
    }

    // Stage 1: pnputil /disable-device -> 1200ms -> /enable-device
    std::wstring diag_pnp;
    if (try_pnputil_disable_enable(res.instance_id, diag_pnp)) {
        res.ok = true;
        res.method = L"pnputil_disable_enable";
        res.message = kRestartSuccessHint;
        return res;
    }

    // Stage 2: SetupAPI DIF_PROPERTYCHANGE (DICS_DISABLE/ENABLE or DICS_PROPCHANGE)
    std::wstring setup_method;
    std::wstring diag_setup;
    if (try_setupapi_reset(res.instance_id, setup_method, diag_setup)) {
        res.ok = true;
        res.method = setup_method;
        res.message = kRestartSuccessHint;
        return res;
    }

    // Stage 3: Physical USB port cycle via IOCTL_USB_HUB_CYCLE_PORT on parent USB Hub
    std::wstring diag_cycle;
    if (try_usb_hub_cycle_port(res.instance_id, diag_cycle)) {
        res.ok = true;
        res.method = L"usb_hub_cycle_port";
        res.message = kRestartSuccessHint;
        return res;
    }

    res.message = L"Не вдалося перезапустити донгл (" + diag_pnp + L"; " +
                  diag_setup + L"; " + diag_cycle + L").";
    return res;
}

UsbActionResult restart_dongle(const std::wstring& app_data_dir) {
    UsbActionResult res;
    auto instance = find_parent_dongle_instance_id();
    if (!instance.has_value()) {
        res.message = L"USB-донгл Turtle Beach (VID_10F5, PID_004C/004B) не знайдено.";
        return res;
    }
    res.instance_id = *instance;

    if (is_admin()) {
        return restart_dongle_in_process(*instance);
    }

    CreateDirectoryW(app_data_dir.c_str(), nullptr);
    wchar_t result_file[MAX_PATH * 2] = {};
    swprintf(
        result_file,
        sizeof(result_file) / sizeof(result_file[0]),
        L"%ls\\usb_restart_%lu_%llu.ini",
        app_data_dir.c_str(),
        GetCurrentProcessId(),
        static_cast<unsigned long long>(GetTickCount64()));
    std::wstring result_path(result_file);

    wchar_t self_exe[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, self_exe, static_cast<DWORD>(sizeof(self_exe) / sizeof(self_exe[0])));
    std::wstring params = L"--restart-dongle \"" + *instance + L"\" \"" + result_path + L"\"";

    ExecWaitResult exec = shell_execute_wait(self_exe, params, true, 35000);
    if (exec.status == L"cancelled" || exec.exit_code == static_cast<int>(ERROR_CANCELLED)) {
        res.cancelled = true;
        res.message = L"Перезапуск донгла скасовано (потрібне підтвердження UAC).";
        DeleteFileW(result_path.c_str());
        return res;
    }

    if (file_exists_w(result_path)) {
        res.ok = GetPrivateProfileIntW(L"Result", L"Ok", 0, result_path.c_str()) != 0;
        wchar_t method_buf[128] = {};
        GetPrivateProfileStringW(
            L"Result", L"Method", L"", method_buf,
            static_cast<DWORD>(sizeof(method_buf) / sizeof(method_buf[0])), result_path.c_str());
        res.method = method_buf;

        wchar_t msg_buf[1024] = {};
        GetPrivateProfileStringW(
            L"Result", L"Message", L"", msg_buf,
            static_cast<DWORD>(sizeof(msg_buf) / sizeof(msg_buf[0])), result_path.c_str());
        res.message = msg_buf;
        DeleteFileW(result_path.c_str());
        if (!res.message.empty()) {
            return res;
        }
    }

    res.ok = exec.ok;
    res.message = exec.ok
        ? kRestartSuccessHint
        : (L"Не вдалося перезапустити донгл (код: " + std::to_wstring(exec.exit_code) + L").");
    return res;
}

int run_elevated_restart_dongle_cli(
    const std::wstring& instance_id, const std::wstring& result_path) {
    std::wstring target = trim_ws(instance_id);
    if (target.empty()) {
        auto found = find_parent_dongle_instance_id();
        if (found.has_value()) {
            target = *found;
        }
    }

    UsbActionResult report = restart_dongle_in_process(target);

    if (!result_path.empty()) {
        size_t slash = result_path.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            CreateDirectoryW(result_path.substr(0, slash).c_str(), nullptr);
        }
        WritePrivateProfileStringW(L"Result", L"Ok", report.ok ? L"1" : L"0", result_path.c_str());
        WritePrivateProfileStringW(L"Result", L"Method", report.method.c_str(), result_path.c_str());
        WritePrivateProfileStringW(L"Result", L"InstanceId", report.instance_id.c_str(), result_path.c_str());
        WritePrivateProfileStringW(L"Result", L"Message", report.message.c_str(), result_path.c_str());
    }

    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
        if (h_out && h_out != INVALID_HANDLE_VALUE) {
            std::string line =
                "ok=" + std::string(report.ok ? "true" : "false") +
                " method=" + wide_to_utf8(report.method) +
                " instance_id=" + wide_to_utf8(report.instance_id) +
                " message=" + wide_to_utf8(report.message) + "\r\n";
            DWORD written = 0;
            WriteFile(h_out, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        }
        FreeConsole();
    }

    return report.ok ? 0 : 2;
}

UsbActionResult apply_usb_power_fix_in_process() {
    UsbActionResult res;
    std::wstring powercfg_exe = get_system32_exe(L"powercfg.exe");
    std::vector<std::wstring> errors;
    res.powercfg_ok = true;

    if (!file_exists_w(powercfg_exe)) {
        res.powercfg_ok = false;
        errors.push_back(L"powercfg.exe не знайдено");
    } else {
        std::wstring cmds[3] = {
            std::wstring(L"/SETACVALUEINDEX SCHEME_CURRENT ") + kUsbSubgroupGuid + L" " +
                kUsbSelectiveSuspendGuid + L" 0",
            std::wstring(L"/SETDCVALUEINDEX SCHEME_CURRENT ") + kUsbSubgroupGuid + L" " +
                kUsbSelectiveSuspendGuid + L" 0",
            L"/SETACTIVE SCHEME_CURRENT",
        };
        for (const auto& params : cmds) {
            ExecWaitResult exec = shell_execute_wait(powercfg_exe, params, false, 15000);
            if (!exec.ok) {
                res.powercfg_ok = false;
                errors.push_back(
                    L"powercfg помилка (" + exec.status + L", код=" +
                    std::to_wstring(exec.exit_code) + L")");
            }
        }
    }

    disable_vid_10f5_registry_power_management(res.registry_updated, res.registry_failed, errors);

    res.ok = res.powercfg_ok && (res.registry_updated > 0 || res.registry_failed == 0);
    if (res.ok) {
        res.message =
            L"USB Selective Suspend вимкнено (AC/DC). Оновлено вузлів VID_10F5 у реєстрі: " +
            std::to_wstring(res.registry_updated) + L".";
    } else if (res.powercfg_ok) {
        res.message =
            L"USB Selective Suspend вимкнено (AC/DC), але частину параметрів VID_10F5 "
            L"не вдалося змінити (" +
            std::to_wstring(res.registry_updated) + L" оновлено, " +
            std::to_wstring(res.registry_failed) + L" помилок).";
    } else {
        std::wstring detail = errors.empty() ? L"невідома помилка" : errors[0];
        res.message = L"Не вдалося застосувати фікс енергозбереження USB: " + detail;
    }

    return res;
}

UsbActionResult disable_usb_power_saving(const std::wstring& app_data_dir) {
    if (is_admin()) {
        return apply_usb_power_fix_in_process();
    }

    CreateDirectoryW(app_data_dir.c_str(), nullptr);
    wchar_t result_file[MAX_PATH * 2] = {};
    swprintf(
        result_file,
        sizeof(result_file) / sizeof(result_file[0]),
        L"%ls\\usb_power_fix_%lu_%llu.ini",
        app_data_dir.c_str(),
        GetCurrentProcessId(),
        static_cast<unsigned long long>(GetTickCount64()));
    std::wstring result_path(result_file);

    wchar_t self_exe[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, self_exe, static_cast<DWORD>(sizeof(self_exe) / sizeof(self_exe[0])));
    std::wstring params = L"--apply-usb-power-fix \"" + result_path + L"\"";

    ExecWaitResult exec = shell_execute_wait(self_exe, params, true, 25000);
    if (exec.status == L"cancelled" || exec.exit_code == static_cast<int>(ERROR_CANCELLED)) {
        UsbActionResult cancelled;
        cancelled.cancelled = true;
        cancelled.message = L"Операцію скасовано (потрібне підтвердження UAC).";
        return cancelled;
    }

    UsbActionResult res;
    if (file_exists_w(result_path)) {
        res.ok = GetPrivateProfileIntW(L"Result", L"Ok", 0, result_path.c_str()) != 0;
        res.powercfg_ok = GetPrivateProfileIntW(L"Result", L"PowercfgOk", 0, result_path.c_str()) != 0;
        res.registry_updated =
            static_cast<int>(GetPrivateProfileIntW(L"Result", L"RegistryUpdated", 0, result_path.c_str()));
        res.registry_failed =
            static_cast<int>(GetPrivateProfileIntW(L"Result", L"RegistryFailed", 0, result_path.c_str()));
        wchar_t msg_buf[1024] = {};
        GetPrivateProfileStringW(
            L"Result", L"Message", L"", msg_buf,
            static_cast<DWORD>(sizeof(msg_buf) / sizeof(msg_buf[0])), result_path.c_str());
        res.message = msg_buf;
        DeleteFileW(result_path.c_str());
        if (!res.message.empty()) {
            return res;
        }
    }

    res.ok = exec.ok;
    res.message = exec.ok
        ? L"Фікс енергозбереження USB виконано."
        : (L"Не вдалося отримати результат фіксу USB (код: " + std::to_wstring(exec.exit_code) + L").");
    return res;
}

int run_elevated_power_fix_cli(const std::wstring& result_path) {
    UsbActionResult report = apply_usb_power_fix_in_process();
    size_t slash = result_path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        CreateDirectoryW(result_path.substr(0, slash).c_str(), nullptr);
    }

    WritePrivateProfileStringW(L"Result", L"Ok", report.ok ? L"1" : L"0", result_path.c_str());
    WritePrivateProfileStringW(
        L"Result", L"PowercfgOk", report.powercfg_ok ? L"1" : L"0", result_path.c_str());
    WritePrivateProfileStringW(
        L"Result",
        L"RegistryUpdated",
        std::to_wstring(report.registry_updated).c_str(),
        result_path.c_str());
    WritePrivateProfileStringW(
        L"Result",
        L"RegistryFailed",
        std::to_wstring(report.registry_failed).c_str(),
        result_path.c_str());
    WritePrivateProfileStringW(L"Result", L"Message", report.message.c_str(), result_path.c_str());

    return report.ok ? 0 : 2;
}

}  // namespace tah
