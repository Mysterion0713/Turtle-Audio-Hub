"""Windows registry autostart management (HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run)."""

from __future__ import annotations

import os
import sys
import winreg

RUN_KEY_PATH = r"Software\Microsoft\Windows\CurrentVersion\Run"
APP_VALUE_NAME = "TurtleAudioHub"


def get_autostart_command() -> str:
    """Build the properly quoted launch command for either PyInstaller .exe or pythonw.exe."""
    if getattr(sys, "frozen", False):
        exe_path = os.path.abspath(sys.executable)
        return f'"{exe_path}"'

    py_dir = os.path.dirname(os.path.abspath(sys.executable))
    pythonw_path = os.path.join(py_dir, "pythonw.exe")
    interpreter = pythonw_path if os.path.isfile(pythonw_path) else os.path.abspath(sys.executable)
    script_path = os.path.abspath(os.path.join(os.path.dirname(__file__), "main.py"))
    return f'"{interpreter}" "{script_path}"'


def is_autostart_enabled() -> bool:
    """Return True if Turtle Audio Hub is registered in HKCU Run."""
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY_PATH, 0, winreg.KEY_READ) as key:
            value, _ = winreg.QueryValueEx(key, APP_VALUE_NAME)
            return isinstance(value, str) and len(value.strip()) > 0
    except (FileNotFoundError, OSError):
        return False


def set_autostart_enabled(enabled: bool) -> bool:
    """Enable or disable HKCU Run autostart and return the resulting state."""
    try:
        with winreg.OpenKey(
            winreg.HKEY_CURRENT_USER,
            RUN_KEY_PATH,
            0,
            winreg.KEY_SET_VALUE | winreg.KEY_READ,
        ) as key:
            if enabled:
                command = get_autostart_command()
                winreg.SetValueEx(key, APP_VALUE_NAME, 0, winreg.REG_SZ, command)
            else:
                try:
                    winreg.DeleteValue(key, APP_VALUE_NAME)
                except FileNotFoundError:
                    pass
    except OSError:
        return is_autostart_enabled()
    return is_autostart_enabled()
