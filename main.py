"""Entry point, PyWebView JS-API bridge, system tray coordinator, and 60s background poller."""

from __future__ import annotations

import ctypes
from ctypes import wintypes
import json
import os
import re
import sys
import tempfile
import threading
import time
import traceback
from typing import Any, Optional

# Guard standard streams under pythonw.exe and PyInstaller --noconsole (where stdout/stderr are None).
if sys.stdout is None:
    sys.stdout = open(os.devnull, "w", encoding="utf-8")
if sys.stderr is None:
    sys.stderr = open(os.devnull, "w", encoding="utf-8")


def _ensure_ascii_directory(preferred_path: str, fallback_subdir: str) -> str:
    """Create directory and return an ASCII-safe path on Windows even if profile has Cyrillic."""
    os.makedirs(preferred_path, exist_ok=True)
    if preferred_path.isascii():
        return preferred_path

    if sys.platform == "win32":
        buf = ctypes.create_unicode_buffer(1024)
        res = ctypes.windll.kernel32.GetShortPathNameW(preferred_path, buf, len(buf))
        if res > 0 and buf.value and buf.value.isascii():
            return buf.value

    public_root = os.environ.get("PUBLIC") or r"C:\Users\Public"
    ascii_fallback = os.path.join(public_root, "TurtleAudioHub", fallback_subdir)
    os.makedirs(ascii_fallback, exist_ok=True)
    return ascii_fallback


def get_app_data_dir() -> str:
    """Resolve ASCII-safe %LOCALAPPDATA%\\TurtleAudioHub base folder."""
    local_app_data = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
    preferred = os.path.join(local_app_data, "TurtleAudioHub")
    return _ensure_ascii_directory(preferred, "data")


APP_DATA_DIR = get_app_data_dir()
WEBVIEW_STORAGE_DIR = _ensure_ascii_directory(
    os.path.join(APP_DATA_DIR, "webview2"),
    "webview2",
)
APP_TEMP_DIR = _ensure_ascii_directory(
    os.path.join(APP_DATA_DIR, "temp"),
    "temp",
)

# Force WebView2 cache and Python/pystray temporary files into pure ASCII directories.
os.environ["WEBVIEW2_USER_DATA_FOLDER"] = WEBVIEW_STORAGE_DIR
os.environ["TEMP"] = APP_TEMP_DIR
os.environ["TMP"] = APP_TEMP_DIR
tempfile.tempdir = APP_TEMP_DIR


def _install_crash_hook() -> None:
    log_path = os.path.join(APP_DATA_DIR, "crash.log")

    def _hook(exc_type: Any, exc_val: BaseException, exc_tb: Any) -> None:
        try:
            with open(log_path, "a", encoding="utf-8") as fh:
                fh.write(f"\n--- Crash at {time.strftime('%Y-%m-%d %H:%M:%S')} ---\n")
                traceback.print_exception(exc_type, exc_val, exc_tb, file=fh)
        except Exception:
            pass

    sys.excepthook = _hook


_install_crash_hook()

from autostart import is_autostart_enabled, set_autostart_enabled  # noqa: E402
from config import get_config_path, get_setting, set_setting  # noqa: E402
from hid_client import HeadsetState, TurtleHidClient  # noqa: E402
from mic_monitor import MicClippingMonitor  # noqa: E402
from tray import APP_TITLE, TrayManager, ensure_app_ico  # noqa: E402
from usb_tools import (  # noqa: E402
    disable_usb_power_saving,
    find_parent_dongle_instance_id,
    restart_dongle,
    run_elevated_power_fix_cli,
)
import webview  # noqa: E402

POLL_INTERVAL_ONLINE_SEC = 60.0
POLL_INTERVAL_RECONNECT_SEC = 5.0


def get_resource_path(relative_path: str) -> str:
    """Resolve bundled asset path for both source execution and PyInstaller frozen .exe."""
    if getattr(sys, "frozen", False) and hasattr(sys, "_MEIPASS"):
        base_dir = getattr(sys, "_MEIPASS")
    else:
        base_dir = os.path.dirname(os.path.abspath(__file__))
    return os.path.join(base_dir, relative_path)


def load_ui_html() -> str:
    """Read ui/index.html directly as UTF-8 text to avoid local HTTP servers and path issues."""
    ui_file = get_resource_path(os.path.join("ui", "index.html"))
    with open(ui_file, "r", encoding="utf-8") as fh:
        return fh.read()


def get_current_desktop_tag() -> str:
    """Return a sanitized Win32 desktop name so isolated desktops never collide on mutexes."""
    if sys.platform != "win32":
        return "default"
    try:
        user32 = ctypes.windll.user32
        kernel32 = ctypes.windll.kernel32
        hdesk = user32.GetThreadDesktop(kernel32.GetCurrentThreadId())
        if not hdesk:
            return "default"
        needed = wintypes.DWORD(0)
        # UOI_NAME = 2
        user32.GetUserObjectInformationW(hdesk, 2, None, 0, ctypes.byref(needed))
        if needed.value:
            buf = ctypes.create_unicode_buffer(needed.value // 2 + 2)
            if user32.GetUserObjectInformationW(
                hdesk, 2, buf, needed.value + 4, ctypes.byref(needed)
            ):
                clean = re.sub(r"[^A-Za-z0-9_.-]", "_", buf.value)
                if clean:
                    return clean
    except Exception:
        pass
    return "default"


def enable_win11_dark_titlebar(window_title: str) -> None:
    """Apply Windows 11 immersive dark mode attribute (DWMWA_USE_IMMERSIVE_DARK_MODE=20)."""
    if sys.platform != "win32":
        return
    try:
        hwnd = ctypes.windll.user32.FindWindowW(None, window_title)
        if hwnd:
            value = ctypes.c_int(1)
            res = ctypes.windll.dwmapi.DwmSetWindowAttribute(
                hwnd, 20, ctypes.byref(value), ctypes.sizeof(value)
            )
            if res != 0:
                ctypes.windll.dwmapi.DwmSetWindowAttribute(
                    hwnd, 19, ctypes.byref(value), ctypes.sizeof(value)
                )
    except Exception:
        pass


class SingleInstanceGuard:
    """Per-desktop single-instance mutex with cross-process show-window wakeup event."""

    def __init__(self) -> None:
        self._mutex_handle: Optional[int] = None
        self._event_handle: Optional[int] = None
        self._stop_listener = False
        self.already_running = False

        desktop_tag = get_current_desktop_tag()
        self.mutex_name = f"Local\\TurtleAudioHub_Mutex_{desktop_tag}"
        self.event_name = f"Local\\TurtleAudioHub_Show_{desktop_tag}"

        if sys.platform == "win32":
            kernel32 = ctypes.windll.kernel32
            self._mutex_handle = kernel32.CreateMutexW(None, False, self.mutex_name)
            if kernel32.GetLastError() == 183:  # ERROR_ALREADY_EXISTS
                self.already_running = True
            self._event_handle = kernel32.CreateEventW(None, False, False, self.event_name)

    def signal_existing_instance(self) -> None:
        """Wake up the running tray instance on the same desktop and bring its window forward."""
        if sys.platform != "win32":
            return
        try:
            if self._event_handle:
                ctypes.windll.kernel32.SetEvent(self._event_handle)
            user32 = ctypes.windll.user32
            hwnd = user32.FindWindowW(None, APP_TITLE)
            if hwnd and user32.IsWindowVisible(hwnd):
                user32.ShowWindow(hwnd, 9)  # SW_RESTORE
                user32.SetForegroundWindow(hwnd)
        except Exception:
            pass

    def start_wakeup_listener(self, on_show_requested: Any) -> None:
        """Listen for second-instance launch events to pop up a tray-hidden window."""
        if sys.platform != "win32" or not self._event_handle:
            return

        def _wait_loop() -> None:
            kernel32 = ctypes.windll.kernel32
            while not self._stop_listener and self._event_handle:
                res = kernel32.WaitForSingleObject(self._event_handle, 500)
                if self._stop_listener:
                    break
                if res == 0:  # WAIT_OBJECT_0
                    try:
                        on_show_requested()
                    except Exception:
                        pass

        threading.Thread(target=_wait_loop, name="TAH-WakeListener", daemon=True).start()

    def close(self) -> None:
        self._stop_listener = True
        if sys.platform == "win32":
            kernel32 = ctypes.windll.kernel32
            if self._event_handle:
                try:
                    kernel32.SetEvent(self._event_handle)
                    kernel32.CloseHandle(self._event_handle)
                except Exception:
                    pass
                self._event_handle = None
            if self._mutex_handle:
                try:
                    kernel32.CloseHandle(self._mutex_handle)
                except Exception:
                    pass
                self._mutex_handle = None


class HubApi:
    """JS-API bridge exposed to window.pywebview.api inside WebView2."""

    def __init__(self, controller: "AppController") -> None:
        self._controller = controller

    def get_initial_state(self) -> dict[str, Any]:
        return self._controller.get_ui_payload(poll_if_needed=True)

    def refresh_state(self) -> dict[str, Any]:
        return self._controller.refresh_now(force_full=True)

    def set_mic_monitor(self, level: int) -> bool:
        return self._controller.hid_client.set_mic_monitor(int(level))

    def set_tones(self, level: int) -> bool:
        return self._controller.hid_client.set_tones(int(level))

    def set_eq_preset(self, preset: int) -> bool:
        return self._controller.hid_client.set_eq_preset(int(preset))

    def set_autostart(self, enabled: bool) -> bool:
        return set_autostart_enabled(bool(enabled))

    def set_clipping_detector(self, enabled: bool) -> dict[str, Any]:
        return self._controller.set_clipping_detector(bool(enabled))

    def restart_dongle(self) -> dict[str, Any]:
        return self._controller.restart_dongle_action(from_tray=False)

    def disable_usb_power_saving(self) -> dict[str, Any]:
        return self._controller.disable_usb_power_saving_action()


class AppController:
    """Coordinates HID polling, PyWebView window lifecycle, and detached system tray icon."""

    def __init__(self, self_test: bool = False) -> None:
        self._stop_event = threading.Event()
        self._wake_poll_event = threading.Event()
        self._poll_lock = threading.Lock()
        self._action_lock = threading.Lock()
        self._config_path = get_config_path(APP_DATA_DIR)
        self.hid_client = TurtleHidClient(on_gip_reconnected=self._on_gip_reconnected)
        clipping_enabled = bool(
            get_setting("clipping_detector_enabled", False, path=self._config_path)
        )
        self.mic_monitor = MicClippingMonitor(
            enabled=clipping_enabled,
            on_clipping=self._on_mic_clipping,
            on_state_change=self._on_mic_state_change,
        )
        self.api = HubApi(self)
        self.window: Optional[webview.Window] = None
        self.tray: Optional[TrayManager] = None
        self.self_test = self_test

        self._poll_thread: Optional[threading.Thread] = None
        self._has_polled_once = False
        self._webview_loaded = False
        self._window_visible = True
        self._is_quitting = False

    def _on_gip_reconnected(self) -> None:
        """Immediately wake background poller when a hot-plugged Xbox GIP dongle switches to HID."""
        self._wake_poll_event.set()

    def _on_mic_clipping(self, event_data: dict[str, Any]) -> None:
        """Notify user via native tray notification and UI banner when mic clipping persists."""
        title = str(event_data.get("title", "Виявлено кліпінг мікрофона"))
        message = str(event_data.get("message", ""))
        if self.tray is not None and message:
            self.tray.notify(title, message)
        self._push_notice_to_webview("warn", message)

    def _on_mic_state_change(self, mic_status: dict[str, Any]) -> None:
        """Push live microphone monitor status badge updates to the WebView UI."""
        if self._is_quitting or not self._webview_loaded or self.window is None:
            return
        try:
            encoded = json.dumps(mic_status, ensure_ascii=False)
            self.window.evaluate_js(
                f"window.__onMicMonitorState && window.__onMicMonitorState({encoded});"
            )
        except Exception:
            pass

    def _push_notice_to_webview(self, level: str, message: str) -> None:
        if self._is_quitting or not self._webview_loaded or self.window is None or not message:
            return
        try:
            encoded = json.dumps({"level": level, "message": message}, ensure_ascii=False)
            self.window.evaluate_js(
                f"window.__onBackendNotice && window.__onBackendNotice({encoded});"
            )
        except Exception:
            pass

    def set_clipping_detector(self, enabled: bool) -> dict[str, Any]:
        """Persist clipping detector toggle and start/stop Shared-Mode monitoring."""
        desired = bool(enabled)
        set_setting("clipping_detector_enabled", desired, path=self._config_path)
        return self.mic_monitor.set_enabled(desired)

    def restart_dongle_action(self, from_tray: bool = False) -> dict[str, Any]:
        """Safely restart the parent USB dongle node while pausing mic capture and refreshing HID."""
        if not self._action_lock.acquire(blocking=False):
            return {
                "ok": False,
                "cancelled": False,
                "message": "Операція з USB вже виконується. Зачекайте кілька секунд.",
            }
        try:
            self.mic_monitor.pause_for_reset(6.0)
            self.hid_client.reset_connection()
            result = restart_dongle()

            if result.get("ok"):
                msg = str(result.get("message", ""))
                if self.tray is not None and msg:
                    self.tray.notify("Перезапуск USB-донгла", msg)
                self._push_notice_to_webview("success", msg)

                def _delayed_reconnect() -> None:
                    time.sleep(2.8)
                    if not self._is_quitting:
                        self._wake_poll_event.set()
                        self.refresh_now(force_full=True)

                threading.Thread(
                    target=_delayed_reconnect,
                    name="TAH-PostResetRefresh",
                    daemon=True,
                ).start()
            else:
                self.mic_monitor.pause_for_reset(0.5)
                msg = str(result.get("message", ""))
                level = "warn" if result.get("cancelled") else "error"
                if from_tray and self.tray is not None and msg and not result.get("cancelled"):
                    self.tray.notify("Перезапуск USB-донгла", msg)
                self._push_notice_to_webview(level, msg)

            return result
        finally:
            self._action_lock.release()

    def disable_usb_power_saving_action(self) -> dict[str, Any]:
        """Disable Windows USB Selective Suspend and VID_10F5 power saving on explicit click."""
        if not self._action_lock.acquire(blocking=False):
            return {
                "ok": False,
                "cancelled": False,
                "message": "Операція з USB вже виконується. Зачекайте кілька секунд.",
            }
        try:
            result = disable_usb_power_saving(
                app_data_dir=APP_DATA_DIR,
                entry_script_path=os.path.abspath(__file__),
            )
            return result
        finally:
            self._action_lock.release()

    def build_payload(self, state: HeadsetState) -> dict[str, Any]:
        payload = state.to_dict()
        payload["autostart"] = is_autostart_enabled()
        payload["mic_monitor_status"] = self.mic_monitor.get_status()
        return payload

    def get_ui_payload(self, poll_if_needed: bool = False) -> dict[str, Any]:
        if poll_if_needed and not self._has_polled_once:
            return self.refresh_now(force_full=True)
        return self.build_payload(self.hid_client.get_cached_state())

    def refresh_now(self, force_full: bool = True) -> dict[str, Any]:
        """Unified MTA refresh path used identically by UI button, Tray menu, and 5s poller."""
        result_box: list[dict[str, Any]] = []

        def _worker() -> None:
            result_box.append(self.poll_and_broadcast(force_full=force_full))

        t = threading.Thread(target=_worker, name="TAH-RefreshMTA", daemon=True)
        t.start()
        t.join(timeout=15.0)
        if result_box:
            return result_box[0]
        return self.build_payload(self.hid_client.get_cached_state())

    def poll_and_broadcast(self, force_full: bool = False) -> dict[str, Any]:
        with self._poll_lock:
            state = self.hid_client.poll_state(force_full=force_full)
            self._has_polled_once = True
            self.mic_monitor.set_headset_online(state.status == "online")

            if self.tray is not None:
                self.tray.update_status(
                    status=state.status,
                    status_label=state.status_label,
                    battery=state.battery,
                )

            payload = self.build_payload(state)
            self._push_state_to_webview(payload)
            return payload

    def _push_state_to_webview(self, payload: dict[str, Any]) -> None:
        if self._is_quitting or not self._webview_loaded or self.window is None:
            return
        try:
            encoded = json.dumps(payload, ensure_ascii=False)
            self.window.evaluate_js(
                f"window.__onBackendState && window.__onBackendState({encoded});"
            )
        except Exception:
            pass

    def _poll_worker(self) -> None:
        last_status = "no_dongle"
        try:
            initial_payload = self.refresh_now(force_full=True)
            last_status = str(initial_payload.get("status", "no_dongle"))
        except Exception:
            last_status = "no_dongle"

        while not self._is_quitting:
            wait_sec = (
                POLL_INTERVAL_ONLINE_SEC
                if last_status == "online"
                else POLL_INTERVAL_RECONNECT_SEC
            )
            self._wake_poll_event.wait(timeout=wait_sec)
            self._wake_poll_event.clear()
            if self._is_quitting or self._stop_event.is_set():
                break
            try:
                # Use the exact same refresh_now() MTA path when disconnected/Xbox GIP;
                # keep lightweight poll (no reset/restart) when already Online.
                is_disconnected = last_status != "online"
                payload = self.refresh_now(force_full=is_disconnected)
                last_status = str(payload.get("status", "no_dongle"))
            except Exception:
                self.hid_client.reset_connection()
                last_status = "no_dongle"

    def show_window(self) -> None:
        if self.window is None or self._is_quitting:
            return
        try:
            self.window.show()
            try:
                self.window.restore()
            except Exception:
                pass
            self._window_visible = True
            enable_win11_dark_titlebar(APP_TITLE)
        except Exception:
            pass

    def hide_window(self) -> None:
        if self.window is None or self._is_quitting:
            return
        try:
            self.window.hide()
            self._window_visible = False
        except Exception:
            pass

    def toggle_window(self) -> None:
        if self.window is None or self._is_quitting:
            return
        if self._window_visible:
            self.hide_window()
        else:
            self.show_window()

    def on_window_shown(self) -> None:
        enable_win11_dark_titlebar(APP_TITLE)

    def on_window_loaded(self) -> None:
        self._webview_loaded = True
        enable_win11_dark_titlebar(APP_TITLE)
        if self._has_polled_once:
            self._push_state_to_webview(self.build_payload(self.hid_client.get_cached_state()))

    def on_window_restored(self) -> None:
        self._window_visible = True

    def on_window_closing(self) -> bool:
        """Intercept the X button to hide into the system tray without destroying WebView."""
        if self._is_quitting:
            return True
        self.hide_window()
        return False

    def quit_app(self) -> None:
        """Stop background polling, synchronously delete tray icon, and destroy the window."""
        if self._is_quitting:
            return
        self._is_quitting = True
        self._stop_event.set()
        self._wake_poll_event.set()
        self.mic_monitor.stop()

        if self.tray is not None:
            self.tray.stop()

        if self.window is not None:
            try:
                self.window.destroy()
            except Exception:
                pass

    def _self_test_worker(self) -> None:
        """Automated runtime verification for --self-test CLI mode."""
        report_path = os.path.join(APP_DATA_DIR, "selftest_report.json")
        result: dict[str, Any] = {
            "frozen": bool(getattr(sys, "frozen", False)),
            "executable": sys.executable,
            "desktop": get_current_desktop_tag(),
            "storage_dir": WEBVIEW_STORAGE_DIR,
            "temp_dir": APP_TEMP_DIR,
        }
        try:
            deadline = time.time() + 10.0
            while time.time() < deadline:
                if self._webview_loaded and self._has_polled_once:
                    break
                time.sleep(0.2)

            time.sleep(0.5)
            user32 = ctypes.windll.user32
            hwnd = user32.FindWindowW(None, APP_TITLE)
            result["hwnd"] = int(hwnd)
            result["window_visible_initial"] = bool(hwnd and user32.IsWindowVisible(hwnd))
            result["webview_loaded"] = self._webview_loaded
            result["has_polled_once"] = self._has_polled_once

            cached = self.hid_client.get_cached_state()
            result["hid_state"] = cached.to_dict()
            result["gip_diagnostics"] = self.hid_client._gip_unlocker.get_diagnostics()
            result["mic_monitor_status"] = self.mic_monitor.get_status()
            result["parent_dongle_instance_id"] = find_parent_dongle_instance_id()

            if self.window is not None and self._webview_loaded:
                result["dom_status"] = self.window.evaluate_js(
                    "document.getElementById('statusText').textContent"
                )
                result["dom_battery"] = self.window.evaluate_js(
                    "document.getElementById('batteryNumber').textContent"
                )
                result["dom_dongle_fw"] = self.window.evaluate_js(
                    "document.getElementById('dongleFw').textContent"
                )

            if self.tray is not None:
                icon = self.tray.icon
                result["tray_running"] = bool(getattr(icon, "_running", False))
                result["tray_visible"] = bool(getattr(icon, "visible", False))
                result["tray_title"] = getattr(icon, "title", "")
                if getattr(icon, "icon", None) is not None:
                    px = icon.icon.getpixel((10, 10))
                    result["tray_badge_rgba"] = list(px)
                result["tray_notify_ok"] = bool(
                    self.tray.notify(APP_TITLE, "Перевірка нативного сповіщення трею")
                )
                time.sleep(0.2)

            # Verify close-to-tray (X button) hides window without exiting, then restore shows it.
            if hwnd:
                user32.PostMessageW(hwnd, 0x0010, 0, 0)  # WM_CLOSE
                time.sleep(0.4)
                result["window_hidden_on_close"] = not bool(user32.IsWindowVisible(hwnd))
                self.show_window()
                time.sleep(0.4)
                result["window_restored_from_tray"] = bool(user32.IsWindowVisible(hwnd))

            result["ok"] = True
        except Exception as exc:
            result["ok"] = False
            result["error"] = str(exc)
        finally:
            try:
                with open(report_path, "w", encoding="utf-8") as fh:
                    json.dump(result, fh, ensure_ascii=False, indent=2)
            except Exception:
                pass
            self.quit_app()

    def run(self, guard: Optional[SingleInstanceGuard] = None) -> None:
        ui_html = load_ui_html()
        ico_path = ensure_app_ico(os.path.join(APP_DATA_DIR, "app.ico"))

        self.tray = TrayManager(
            on_toggle_window=self.toggle_window,
            on_refresh=lambda: self.refresh_now(force_full=True),
            on_exit=self.quit_app,
            on_restart_dongle=lambda: self.restart_dongle_action(from_tray=True),
        )

        self.window = webview.create_window(
            title=APP_TITLE,
            html=ui_html,
            js_api=self.api,
            width=396,
            height=730,
            min_size=(370, 680),
            resizable=False,
            background_color="#0F141C",
            text_select=False,
        )

        self.window.events.shown += self.on_window_shown
        self.window.events.loaded += self.on_window_loaded
        self.window.events.restored += self.on_window_restored
        self.window.events.closing += self.on_window_closing

        # Start pystray detached BEFORE entering webview.start() main loop.
        self.tray.start_detached()
        self.mic_monitor.start()

        if guard is not None:
            guard.start_wakeup_listener(self.show_window)

        self._poll_thread = threading.Thread(
            target=self._poll_worker,
            name="TAH-HID-Poller",
            daemon=True,
        )
        self._poll_thread.start()

        if self.self_test:
            threading.Thread(
                target=self._self_test_worker,
                name="TAH-SelfTest",
                daemon=True,
            ).start()

        try:
            webview.start(
                gui="edgechromium",
                debug=False,
                private_mode=False,
                storage_path=WEBVIEW_STORAGE_DIR,
                icon=ico_path,
            )
        finally:
            self._is_quitting = True
            self._stop_event.set()
            self.mic_monitor.stop()
            if self.tray is not None:
                self.tray.stop()


def main() -> None:
    if "--apply-usb-power-fix" in sys.argv[1:]:
        idx = sys.argv.index("--apply-usb-power-fix")
        if idx + 1 < len(sys.argv):
            sys.exit(run_elevated_power_fix_cli(sys.argv[idx + 1]))
        sys.exit(1)

    self_test = "--self-test" in sys.argv[1:]
    guard = SingleInstanceGuard()
    if guard.already_running and not self_test:
        guard.signal_existing_instance()
        guard.close()
        return

    controller = AppController(self_test=self_test)
    try:
        controller.run(guard=guard)
    finally:
        guard.close()


if __name__ == "__main__":
    main()
