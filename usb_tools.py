"""Native Win32 USB dongle restart (pnputil) and USB power-saving fix utilities."""

from __future__ import annotations

import ctypes
from ctypes import wintypes
import json
import os
import sys
import time
from typing import Any, Iterable, Optional

if sys.platform == "win32":
    import winreg
else:
    winreg = None  # type: ignore[assignment]

# Turtle Beach Stealth 600 Gen 2 USB dongle parent hardware IDs (strictly composite USB parents)
PARENT_DONGLE_PREFIXES: tuple[str, ...] = (
    "VID_10F5&PID_004C",
    "VID_10F5&PID_004B",
)
VID_10F5_PREFIX = "VID_10F5"

# Windows powercfg GUIDs for USB Selective Suspend
USB_SUBGROUP_GUID = "2a737441-1930-4402-8d77-b2bebba308a3"
USB_SELECTIVE_SUSPEND_GUID = "48e6b7a6-50f5-4782-a5d4-53bb8f07e226"

# Win32 CfgMgr32 / ShellExecuteExW constants
CR_SUCCESS = 0
CM_GETIDLIST_FILTER_ENUMERATOR = 0x00000001
CM_GETIDLIST_FILTER_PRESENT = 0x00000100
SEE_MASK_NOCLOSEPROCESS = 0x00000040
SEE_MASK_NOASYNC = 0x00000100
SW_HIDE = 0
ERROR_CANCELLED = 1223
WAIT_OBJECT_0 = 0x00000000

RESTART_SUCCESS_HINT = (
    "Донгл перезапущено. Якщо мікрофон не подає сигнал, "
    "підніміть і опустіть штангу мікрофона."
)


class SHELLEXECUTEINFOW(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("fMask", wintypes.ULONG),
        ("hwnd", wintypes.HWND),
        ("lpVerb", wintypes.LPCWSTR),
        ("lpFile", wintypes.LPCWSTR),
        ("lpParameters", wintypes.LPCWSTR),
        ("lpDirectory", wintypes.LPCWSTR),
        ("nShow", ctypes.c_int),
        ("hInstApp", wintypes.HINSTANCE),
        ("lpIDList", ctypes.c_void_p),
        ("lpClass", wintypes.LPCWSTR),
        ("hkeyClass", wintypes.HKEY),
        ("dwHotKey", wintypes.DWORD),
        ("hIconOrMonitor", wintypes.HANDLE),
        ("hProcess", wintypes.HANDLE),
    ]


def is_admin() -> bool:
    """Return True if the current process runs with Administrator privileges."""
    if sys.platform != "win32":
        return False
    try:
        shell32 = ctypes.WinDLL("shell32")
        shell32.IsUserAnAdmin.argtypes = []
        shell32.IsUserAnAdmin.restype = wintypes.BOOL
        return bool(shell32.IsUserAnAdmin())
    except Exception:
        return False


def select_parent_dongle_instance_id(device_ids: Iterable[str]) -> Optional[str]:
    """Select strictly the parent composite USB\\VID_10F5&PID_004C|004B\\<id> node."""
    matches: list[tuple[int, str]] = []
    for raw_id in device_ids:
        dev_id = (raw_id or "").strip()
        if not dev_id:
            continue
        parts = dev_id.split("\\")
        if len(parts) != 3:
            continue
        enumerator = parts[0].upper()
        hw_id = parts[1].upper()
        instance = parts[2].strip()
        if enumerator != "USB" or not instance:
            continue
        # Strictly exclude child composite interfaces (&MI_00, &MI_01, &MI_02, &MI_03, &IGA_00, etc.)
        if "&MI_" in hw_id or "&IGA_" in hw_id or "&COL" in hw_id:
            continue
        for priority, prefix in enumerate(PARENT_DONGLE_PREFIXES):
            if hw_id == prefix:
                matches.append((priority, dev_id))
                break

    if not matches:
        return None
    matches.sort(key=lambda item: item[0])
    return matches[0][1]


def list_present_usb_device_ids() -> list[str]:
    """Enumerate currently present USB device instance IDs via CfgMgr32."""
    if sys.platform != "win32":
        return []
    try:
        cfgmgr32 = ctypes.WinDLL("cfgmgr32")
        cfgmgr32.CM_Get_Device_ID_List_SizeW.argtypes = [
            ctypes.POINTER(wintypes.ULONG),
            wintypes.LPCWSTR,
            wintypes.ULONG,
        ]
        cfgmgr32.CM_Get_Device_ID_List_SizeW.restype = wintypes.ULONG

        cfgmgr32.CM_Get_Device_ID_ListW.argtypes = [
            wintypes.LPCWSTR,
            wintypes.LPWSTR,
            wintypes.ULONG,
            wintypes.ULONG,
        ]
        cfgmgr32.CM_Get_Device_ID_ListW.restype = wintypes.ULONG

        flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT
        buf_len = wintypes.ULONG(0)
        if cfgmgr32.CM_Get_Device_ID_List_SizeW(ctypes.byref(buf_len), "USB", flags) != CR_SUCCESS:
            return []
        if buf_len.value <= 1:
            return []

        buf = ctypes.create_unicode_buffer(buf_len.value)
        if cfgmgr32.CM_Get_Device_ID_ListW("USB", buf, buf_len.value, flags) != CR_SUCCESS:
            return []

        raw_block = ctypes.wstring_at(buf, buf_len.value)
        return [entry for entry in raw_block.split("\0") if entry]
    except Exception:
        return []


def find_parent_dongle_instance_id() -> Optional[str]:
    """Find the active parent composite USB instance ID of the Stealth 600 dongle."""
    return select_parent_dongle_instance_id(list_present_usb_device_ids())


def shell_execute_wait(
    executable: str,
    parameters: str,
    elevate: bool = False,
    timeout_ms: int = 25000,
) -> tuple[bool, int, str]:
    """Launch a Win32 executable via ShellExecuteExW (optional UAC 'runas') and wait for exit."""
    if sys.platform != "win32":
        return (False, -1, "unsupported_os")

    shell32 = ctypes.WinDLL("shell32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    shell32.ShellExecuteExW.argtypes = [ctypes.POINTER(SHELLEXECUTEINFOW)]
    shell32.ShellExecuteExW.restype = wintypes.BOOL

    kernel32.WaitForSingleObject.argtypes = [ctypes.c_void_p, wintypes.DWORD]
    kernel32.WaitForSingleObject.restype = wintypes.DWORD

    kernel32.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(wintypes.DWORD)]
    kernel32.GetExitCodeProcess.restype = wintypes.BOOL

    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    kernel32.CloseHandle.restype = wintypes.BOOL

    sei = SHELLEXECUTEINFOW()
    sei.cbSize = ctypes.sizeof(SHELLEXECUTEINFOW)
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC
    sei.hwnd = None
    sei.lpVerb = "runas" if elevate else None
    sei.lpFile = executable
    sei.lpParameters = parameters
    sei.lpDirectory = os.path.dirname(executable) or None
    sei.nShow = SW_HIDE

    ok = bool(shell32.ShellExecuteExW(ctypes.byref(sei)))
    if not ok:
        err = ctypes.get_last_error()
        if err == ERROR_CANCELLED:
            return (False, ERROR_CANCELLED, "cancelled")
        return (False, int(err), f"win32_error_{err}")

    if not sei.hProcess:
        return (True, 0, "ok")

    try:
        wait_res = kernel32.WaitForSingleObject(sei.hProcess, wintypes.DWORD(timeout_ms))
        if wait_res != WAIT_OBJECT_0:
            return (False, -2, "timeout")
        exit_code = wintypes.DWORD(0)
        if not kernel32.GetExitCodeProcess(sei.hProcess, ctypes.byref(exit_code)):
            return (False, -3, "exit_code_failed")
        return (exit_code.value == 0, int(exit_code.value), "ok")
    finally:
        kernel32.CloseHandle(sei.hProcess)


def restart_dongle() -> dict[str, Any]:
    """Restart the parent composite USB dongle node via pnputil.exe (with UAC if needed)."""
    instance_id = find_parent_dongle_instance_id()
    if not instance_id:
        return {
            "ok": False,
            "cancelled": False,
            "instance_id": None,
            "message": "USB-донгл Turtle Beach (VID_10F5, PID_004C/004B) не знайдено.",
        }

    system_root = os.environ.get("SystemRoot") or r"C:\Windows"
    pnputil_exe = os.path.join(system_root, "System32", "pnputil.exe")
    if not os.path.isfile(pnputil_exe):
        return {
            "ok": False,
            "cancelled": False,
            "instance_id": instance_id,
            "message": "Системну утиліту pnputil.exe не знайдено.",
        }

    ok, code, status = shell_execute_wait(
        executable=pnputil_exe,
        parameters=f'/restart-device "{instance_id}"',
        elevate=not is_admin(),
        timeout_ms=25000,
    )

    if status == "cancelled" or code == ERROR_CANCELLED:
        return {
            "ok": False,
            "cancelled": True,
            "instance_id": instance_id,
            "message": "Перезапуск донгла скасовано (потрібне підтвердження UAC).",
        }

    if ok or code in (0, 3010):
        return {
            "ok": True,
            "cancelled": False,
            "instance_id": instance_id,
            "message": RESTART_SUCCESS_HINT,
        }

    return {
        "ok": False,
        "cancelled": False,
        "instance_id": instance_id,
        "message": f"Не вдалося перезапустити донгл (код pnputil: {code}).",
    }


def _disable_vid_10f5_registry_power_management() -> tuple[int, int, list[str]]:
    """Set SelectiveSuspendEnabled=0 and EnhancedPowerManagementEnabled=0 for VID_10F5 Enum nodes."""
    if sys.platform != "win32" or winreg is None:
        return (0, 0, ["unsupported_os"])

    updated = 0
    failed = 0
    errors: list[str] = []

    for bus in ("USB", "HID"):
        bus_path = rf"SYSTEM\CurrentControlSet\Enum\{bus}"
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, bus_path, 0, winreg.KEY_READ) as bus_key:
                dev_idx = 0
                matching_dev_keys: list[str] = []
                while True:
                    try:
                        dev_name = winreg.EnumKey(bus_key, dev_idx)
                        dev_idx += 1
                    except OSError:
                        break
                    if dev_name.upper().startswith(VID_10F5_PREFIX):
                        matching_dev_keys.append(dev_name)
        except OSError as exc:
            errors.append(f"{bus_path}: {exc}")
            continue

        for dev_name in matching_dev_keys:
            dev_path = rf"{bus_path}\{dev_name}"
            try:
                with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, dev_path, 0, winreg.KEY_READ) as dev_key:
                    inst_idx = 0
                    instances: list[str] = []
                    while True:
                        try:
                            instances.append(winreg.EnumKey(dev_key, inst_idx))
                            inst_idx += 1
                        except OSError:
                            break
            except OSError as exc:
                failed += 1
                errors.append(f"{dev_path}: {exc}")
                continue

            for inst_name in instances:
                params_path = rf"{dev_path}\{inst_name}\Device Parameters"
                try:
                    with winreg.CreateKeyEx(
                        winreg.HKEY_LOCAL_MACHINE,
                        params_path,
                        0,
                        winreg.KEY_QUERY_VALUE | winreg.KEY_SET_VALUE,
                    ) as params_key:
                        winreg.SetValueEx(params_key, "SelectiveSuspendEnabled", 0, winreg.REG_DWORD, 0)
                        winreg.SetValueEx(
                            params_key, "EnhancedPowerManagementEnabled", 0, winreg.REG_DWORD, 0
                        )
                        winreg.SetValueEx(params_key, "DeviceSelectiveSuspended", 0, winreg.REG_DWORD, 0)
                        updated += 1
                except OSError as exc:
                    failed += 1
                    errors.append(f"{params_path}: {exc}")

    return (updated, failed, errors)


def apply_usb_power_fix_in_process() -> dict[str, Any]:
    """Execute powercfg USB Selective Suspend disable and VID_10F5 registry power fix directly."""
    system_root = os.environ.get("SystemRoot") or r"C:\Windows"
    powercfg_exe = os.path.join(system_root, "System32", "powercfg.exe")

    errors: list[str] = []
    powercfg_ok = True

    if not os.path.isfile(powercfg_exe):
        powercfg_ok = False
        errors.append("powercfg.exe not found")
    else:
        commands = [
            f"/SETACVALUEINDEX SCHEME_CURRENT {USB_SUBGROUP_GUID} {USB_SELECTIVE_SUSPEND_GUID} 0",
            f"/SETDCVALUEINDEX SCHEME_CURRENT {USB_SUBGROUP_GUID} {USB_SELECTIVE_SUSPEND_GUID} 0",
            "/SETACTIVE SCHEME_CURRENT",
        ]
        for params in commands:
            ok, code, status = shell_execute_wait(
                executable=powercfg_exe,
                parameters=params,
                elevate=False,
                timeout_ms=15000,
            )
            if not ok:
                powercfg_ok = False
                errors.append(f"powercfg {params.split()[0]} failed ({status}, code={code})")

    reg_updated, reg_failed, reg_errors = _disable_vid_10f5_registry_power_management()
    errors.extend(reg_errors[:4])

    overall_ok = powercfg_ok and (reg_updated > 0 or reg_failed == 0)
    if overall_ok:
        msg = (
            "USB Selective Suspend вимкнено (AC/DC). "
            f"Оновлено вузлів VID_10F5 у реєстрі: {reg_updated}."
        )
    elif powercfg_ok:
        msg = (
            "USB Selective Suspend вимкнено (AC/DC), але частину параметрів "
            f"VID_10F5 не вдалося змінити ({reg_updated} оновлено, {reg_failed} помилок)."
        )
    else:
        detail = errors[0] if errors else "невідома помилка"
        msg = f"Не вдалося застосувати фікс енергозбереження USB: {detail}"

    return {
        "ok": overall_ok,
        "cancelled": False,
        "powercfg_ok": powercfg_ok,
        "registry_updated": reg_updated,
        "registry_failed": reg_failed,
        "errors": errors,
        "message": msg,
    }


def disable_usb_power_saving(app_data_dir: str, entry_script_path: Optional[str] = None) -> dict[str, Any]:
    """Disable USB Selective Suspend and VID_10F5 power management (elevating via UAC if needed)."""
    if is_admin():
        return apply_usb_power_fix_in_process()

    os.makedirs(app_data_dir, exist_ok=True)
    result_path = os.path.join(
        app_data_dir,
        f"usb_power_fix_{os.getpid()}_{int(time.time() * 1000)}.json",
    )

    if getattr(sys, "frozen", False):
        params = f'--apply-usb-power-fix "{result_path}"'
    else:
        script_path = os.path.abspath(entry_script_path or sys.argv[0])
        params = f'"{script_path}" --apply-usb-power-fix "{result_path}"'

    ok, code, status = shell_execute_wait(
        executable=sys.executable,
        parameters=params,
        elevate=True,
        timeout_ms=25000,
    )

    if status == "cancelled" or code == ERROR_CANCELLED:
        return {
            "ok": False,
            "cancelled": True,
            "message": "Операцію скасовано (потрібне підтвердження UAC).",
        }

    report: Optional[dict[str, Any]] = None
    try:
        if os.path.isfile(result_path):
            with open(result_path, "r", encoding="utf-8") as fh:
                loaded = json.load(fh)
            if isinstance(loaded, dict):
                report = loaded
    except Exception:
        report = None
    finally:
        try:
            if os.path.isfile(result_path):
                os.remove(result_path)
        except Exception:
            pass

    if report is not None:
        return report

    return {
        "ok": ok,
        "cancelled": False,
        "message": (
            "Фікс енергозбереження USB виконано."
            if ok
            else f"Не вдалося отримати результат фіксу USB (код: {code})."
        ),
    }


def run_elevated_power_fix_cli(result_json_path: str) -> int:
    """Headless helper entrypoint invoked with UAC via --apply-usb-power-fix <path>."""
    report = apply_usb_power_fix_in_process()
    try:
        parent = os.path.dirname(os.path.abspath(result_json_path))
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(result_json_path, "w", encoding="utf-8") as fh:
            json.dump(report, fh, ensure_ascii=False, indent=2)
    except Exception:
        return 1
    return 0 if report.get("ok") else 2
