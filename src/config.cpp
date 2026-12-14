#include "config.h"

#include <windows.h>
#include <shlobj.h>

#include <vector>

namespace tah {

namespace {

constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kAppValueName[] = L"TurtleAudioHub";
constexpr wchar_t kIniSection[] = L"Settings";
constexpr wchar_t kKeyClipping[] = L"ClippingDetectorEnabled";

bool file_exists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

bool read_legacy_clipping_from_json(const std::wstring& dir, bool& out_val) {
    std::wstring json_path = dir + L"\\config.json";
    HANDLE h = CreateFileW(
        json_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    char buf[4096];
    DWORD read_bytes = 0;
    BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &read_bytes, nullptr);
    CloseHandle(h);
    if (!ok || read_bytes == 0) {
        return false;
    }
    buf[read_bytes] = '\0';
    std::string text(buf, read_bytes);
    size_t pos = text.find("clipping_detector_enabled");
    if (pos == std::string::npos) {
        return false;
    }
    size_t colon = text.find(':', pos);
    if (colon == std::string::npos) {
        return false;
    }
    size_t true_pos = text.find("true", colon);
    size_t false_pos = text.find("false", colon);
    if (true_pos != std::string::npos && (false_pos == std::string::npos || true_pos < false_pos)) {
        out_val = true;
        return true;
    }
    if (false_pos != std::string::npos) {
        out_val = false;
        return true;
    }
    return false;
}

}  // namespace

std::string wide_to_utf8(const std::wstring& wide) {
    if (wide.empty()) {
        return {};
    }
    int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), &out[0], needed, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &out[0], needed);
    return out;
}

std::wstring get_app_data_dir() {
    std::wstring base;
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (len > 1) {
        base.resize(len);
        DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", &base[0], len);
        base.resize(got);
    } else {
        wchar_t path[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, path))) {
            base = path;
        } else {
            base = L".";
        }
    }
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) {
        base.pop_back();
    }
    std::wstring dir = base + L"\\TurtleAudioHub";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring get_ini_path(const std::wstring& custom_dir) {
    std::wstring dir = custom_dir.empty() ? get_app_data_dir() : custom_dir;
    CreateDirectoryW(dir.c_str(), nullptr);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    return dir + L"\\tah_light.ini";
}

AppConfig load_config(const std::wstring& custom_ini_path) {
    AppConfig cfg;
    std::wstring ini = custom_ini_path.empty() ? get_ini_path() : custom_ini_path;

    if (!file_exists(ini) && custom_ini_path.empty()) {
        bool legacy_clip = false;
        if (read_legacy_clipping_from_json(get_app_data_dir(), legacy_clip)) {
            cfg.clipping_detector_enabled = legacy_clip;
            save_config(cfg, ini);
            return cfg;
        }
    }

    UINT val = GetPrivateProfileIntW(kIniSection, kKeyClipping, 0, ini.c_str());
    cfg.clipping_detector_enabled = (val != 0);
    return cfg;
}

bool save_config(const AppConfig& cfg, const std::wstring& custom_ini_path) {
    std::wstring ini = custom_ini_path.empty() ? get_ini_path() : custom_ini_path;
    size_t slash = ini.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        std::wstring parent = ini.substr(0, slash);
        CreateDirectoryW(parent.c_str(), nullptr);
    }
    BOOL ok = WritePrivateProfileStringW(
        kIniSection,
        kKeyClipping,
        cfg.clipping_detector_enabled ? L"1" : L"0",
        ini.c_str());
    return ok != FALSE;
}

std::wstring get_autostart_command() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (len == 0) {
        return L"";
    }
    std::wstring exe_path(buf, len);
    return L"\"" + exe_path + L"\"";
}

bool is_autostart_enabled() {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    LONG res = RegQueryValueExW(hkey, kAppValueName, nullptr, &type, nullptr, &size);
    bool enabled = false;
    if (res == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && size > sizeof(wchar_t)) {
        std::vector<wchar_t> data(size / sizeof(wchar_t) + 1, L'\0');
        if (RegQueryValueExW(
                hkey,
                kAppValueName,
                nullptr,
                &type,
                reinterpret_cast<LPBYTE>(data.data()),
                &size) == ERROR_SUCCESS) {
            std::wstring val(data.data());
            for (wchar_t ch : val) {
                if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') {
                    enabled = true;
                    break;
                }
            }
        }
    }
    RegCloseKey(hkey);
    return enabled;
}

bool set_autostart_enabled(bool enabled) {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(
            HKEY_CURRENT_USER,
            kRunKeyPath,
            0,
            KEY_SET_VALUE | KEY_READ,
            &hkey) != ERROR_SUCCESS) {
        return is_autostart_enabled();
    }

    if (enabled) {
        std::wstring cmd = get_autostart_command();
        if (!cmd.empty()) {
            RegSetValueExW(
                hkey,
                kAppValueName,
                0,
                REG_SZ,
                reinterpret_cast<const BYTE*>(cmd.c_str()),
                static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(hkey, kAppValueName);
    }

    RegCloseKey(hkey);
    return is_autostart_enabled();
}

}  // namespace tah
