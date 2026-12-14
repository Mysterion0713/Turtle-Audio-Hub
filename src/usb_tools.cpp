#include "usb_tools.h"
#include "config.h"

#include <windows.h>
#include <cfgmgr32.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>

namespace tah {

namespace {

constexpr wchar_t kUsbSubgroupGuid[] = L"2a737441-1930-4402-8d77-b2bebba308a3";
constexpr wchar_t kUsbSelectiveSuspendGuid[] = L"48e6b7a6-50f5-4782-a5d4-53bb8f07e226";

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

UsbActionResult restart_dongle() {
    UsbActionResult res;
    auto instance = find_parent_dongle_instance_id();
    if (!instance.has_value()) {
        res.message = L"USB-донгл Turtle Beach (VID_10F5, PID_004C/004B) не знайдено.";
        return res;
    }
    res.instance_id = *instance;

    std::wstring pnputil_exe = get_system32_exe(L"pnputil.exe");
    if (!file_exists_w(pnputil_exe)) {
        res.message = L"Системну утиліту pnputil.exe не знайдено.";
        return res;
    }

    std::wstring params = L"/restart-device \"" + *instance + L"\"";
    ExecWaitResult exec = shell_execute_wait(pnputil_exe, params, !is_admin(), 25000);

    if (exec.status == L"cancelled" || exec.exit_code == static_cast<int>(ERROR_CANCELLED)) {
        res.cancelled = true;
        res.message = L"Перезапуск донгла скасовано (потрібне підтвердження UAC).";
        return res;
    }

    if (exec.ok || exec.exit_code == 0 || exec.exit_code == 3010) {
        res.ok = true;
        res.message = kRestartSuccessHint;
        return res;
    }

    res.message = L"Не вдалося перезапустити донгл (код pnputil: " +
                  std::to_wstring(exec.exit_code) + L").";
    return res;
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
            L"Result", L"Message", L"", msg_buf, static_cast<DWORD>(sizeof(msg_buf) / sizeof(msg_buf[0])), result_path.c_str());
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
