#pragma once

#include <string>

namespace tah {

struct AppConfig {
    bool clipping_detector_enabled = false;
};

// Resolve and ensure %LOCALAPPDATA%\TurtleAudioHub directory exists.
std::wstring get_app_data_dir();

// Resolve %LOCALAPPDATA%\TurtleAudioHub\tah_light.ini path.
std::wstring get_ini_path(const std::wstring& custom_dir = L"");

// Load/save persistent settings in tah_light.ini (with one-time fallback from legacy config.json).
AppConfig load_config(const std::wstring& custom_ini_path = L"");
bool save_config(const AppConfig& cfg, const std::wstring& custom_ini_path = L"");

// Windows HKCU\Software\Microsoft\Windows\CurrentVersion\Run autostart helpers.
std::wstring get_autostart_command();
bool is_autostart_enabled();
bool set_autostart_enabled(bool enabled);

// Helper conversions between UTF-8 and UTF-16.
std::string wide_to_utf8(const std::wstring& wide);
std::wstring utf8_to_wide(const std::string& utf8);

}  // namespace tah
