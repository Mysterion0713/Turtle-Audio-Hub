"""Dynamic Windows system tray icon and low-battery toast notifications."""

from __future__ import annotations

import os
import threading
from typing import Callable, Optional

from PIL import Image, ImageDraw, ImageFont
import pystray

try:
    from winotify import Notification, audio as winotify_audio
except ImportError:
    Notification = None  # type: ignore[assignment]
    winotify_audio = None  # type: ignore[assignment]

APP_TITLE = "Turtle Audio Hub (TAH)"

FONT_CANDIDATES: tuple[str, ...] = (
    r"C:\Windows\Fonts\segoeuib.ttf",
    r"C:\Windows\Fonts\arialbd.ttf",
    r"C:\Windows\Fonts\calibrib.ttf",
    r"C:\Windows\Fonts\segoeui.ttf",
)


def _load_bold_font(size_px: int) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    for path in FONT_CANDIDATES:
        if os.path.isfile(path):
            try:
                return ImageFont.truetype(path, size_px)
            except OSError:
                continue
    try:
        return ImageFont.load_default(size=size_px)
    except TypeError:
        return ImageFont.load_default()


def create_battery_icon(battery: Optional[int], online: bool) -> Image.Image:
    """Render a crisp 64x64 dynamic battery badge icon using 4x supersampling."""
    scale = 4
    canvas_size = 64 * scale  # 256x256 supersampled canvas
    img = Image.new("RGBA", (canvas_size, canvas_size), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)

    if not online or battery is None:
        bg_color = (71, 85, 105, 255)      # Slate gray (#475569)
        border_color = (148, 163, 184, 255)
        text_color = (241, 245, 249, 255)
        label = "--"
    elif battery > 50:
        bg_color = (34, 197, 94, 255)      # Vibrant green (#22C55E)
        border_color = (134, 239, 172, 255)
        text_color = (10, 18, 28, 255)
        label = str(int(battery))
    elif battery >= 21:
        bg_color = (250, 204, 21, 255)     # Crisp amber/yellow (#FACC15)
        border_color = (254, 240, 138, 255)
        text_color = (15, 23, 42, 255)
        label = str(int(battery))
    else:
        bg_color = (239, 68, 68, 255)      # Alert red (#EF4444)
        border_color = (252, 165, 165, 255)
        text_color = (255, 255, 255, 255)
        label = str(int(battery))

    pad = 8
    radius = 56
    draw.rounded_rectangle(
        (pad, pad, canvas_size - pad, canvas_size - pad),
        radius=radius,
        fill=bg_color,
        outline=border_color,
        width=8,
    )

    font_size = 112 if len(label) >= 3 else 148
    font = _load_bold_font(font_size)
    bbox = draw.textbbox((0, 0), label, font=font)
    text_w = bbox[2] - bbox[0]
    text_h = bbox[3] - bbox[1]
    text_x = (canvas_size - text_w) / 2 - bbox[0]
    text_y = (canvas_size - text_h) / 2 - bbox[1]
    draw.text((text_x, text_y), label, font=font, fill=text_color)

    return img.resize((64, 64), Image.Resampling.LANCZOS)


def ensure_app_ico(ico_path: str) -> Optional[str]:
    """Generate a clean multi-resolution .ico file for the window frame and taskbar."""
    try:
        os.makedirs(os.path.dirname(ico_path), exist_ok=True)
        size = 256
        img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
        draw = ImageDraw.Draw(img)

        # Dark Windows 11 squircle with emerald Turtle accent ring and headset/TAH glyph.
        draw.rounded_rectangle(
            (12, 12, size - 12, size - 12),
            radius=60,
            fill=(15, 23, 42, 255),
            outline=(34, 197, 94, 255),
            width=14,
        )

        # Stylized headphone arch + earcups
        arch_box = (60, 56, 196, 192)
        draw.arc(arch_box, start=180, end=360, fill=(34, 197, 94, 255), width=18)
        draw.rounded_rectangle((50, 120, 84, 192), radius=16, fill=(74, 222, 128, 255))
        draw.rounded_rectangle((172, 120, 206, 192), radius=16, fill=(74, 222, 128, 255))

        font = _load_bold_font(44)
        label = "TAH"
        bbox = draw.textbbox((0, 0), label, font=font)
        tw = bbox[2] - bbox[0]
        th = bbox[3] - bbox[1]
        draw.text(
            ((size - tw) / 2 - bbox[0], 132 - bbox[1]),
            label,
            font=font,
            fill=(248, 250, 252, 255),
        )

        img.save(
            ico_path,
            format="ICO",
            sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128)],
        )
        return ico_path
    except Exception:
        return None


class BatteryNotifier:
    """One-shot hysteresis notifications for <=20% and <=10% battery thresholds."""

    def __init__(self) -> None:
        self._notified_20 = False
        self._notified_10 = False
        self._lock = threading.Lock()

    def evaluate(
        self,
        battery: Optional[int],
        online: bool,
        fallback_notify: Optional[Callable[[str, str], None]] = None,
    ) -> None:
        if not online or battery is None:
            return

        title: Optional[str] = None
        message: Optional[str] = None

        with self._lock:
            if battery > 20:
                self._notified_20 = False
            if battery > 10:
                self._notified_10 = False

            if battery <= 10:
                self._notified_20 = True
                if not self._notified_10:
                    self._notified_10 = True
                    title = "Критичний заряд гарнітури"
                    message = (
                        f"Заряд Stealth 600 Gen 2 впав до {battery}%. "
                        "Рекомендовано підключити зарядку."
                    )
            elif battery <= 20:
                if not self._notified_20:
                    self._notified_20 = True
                    title = "Низький заряд гарнітури"
                    message = f"Заряд Stealth 600 Gen 2 становить {battery}%."

        if title and message:
            threading.Thread(
                target=self._dispatch_toast,
                args=(title, message, fallback_notify),
                daemon=True,
            ).start()

    @staticmethod
    def _dispatch_toast(
        title: str,
        message: str,
        fallback_notify: Optional[Callable[[str, str], None]],
    ) -> None:
        if Notification is not None:
            try:
                toast = Notification(
                    app_id=APP_TITLE,
                    title=title,
                    msg=message,
                    duration="short",
                )
                if winotify_audio is not None:
                    toast.set_audio(winotify_audio.Default, loop=False)
                toast.show()
                return
            except Exception:
                pass

        if fallback_notify is not None:
            try:
                fallback_notify(title, message)
            except Exception:
                pass


class TrayManager:
    """Detached pystray icon controller synchronized with headset battery updates."""

    def __init__(
        self,
        on_toggle_window: Callable[[], None],
        on_refresh: Callable[[], None],
        on_exit: Callable[[], None],
    ) -> None:
        self._on_toggle_window = on_toggle_window
        self._on_refresh = on_refresh
        self._on_exit = on_exit
        self._notifier = BatteryNotifier()
        self._stop_lock = threading.Lock()
        self._stopped = False

        initial_img = create_battery_icon(None, False)
        menu = pystray.Menu(
            pystray.MenuItem("Показати / Сховати", self._handle_toggle, default=True),
            pystray.MenuItem("Оновити", self._handle_refresh),
            pystray.Menu.SEPARATOR,
            pystray.MenuItem("Вихід", self._handle_exit),
        )
        self.icon = pystray.Icon(
            name="TurtleAudioHub",
            icon=initial_img,
            title=APP_TITLE,
            menu=menu,
        )

    def start_detached(self) -> None:
        """Start the Windows tray loop on a background thread prior to webview.start()."""
        self.icon.run_detached()

    def update_status(
        self,
        status: str,
        status_label: str,
        battery: Optional[int],
    ) -> None:
        """Refresh tray badge graphic, hover tooltip, and low-battery notifications."""
        if self._stopped:
            return
        online = status == "online" and battery is not None
        try:
            self.icon.icon = create_battery_icon(battery if online else None, online)
            if online and battery is not None:
                self.icon.title = f"{APP_TITLE} — {battery}%"
            else:
                self.icon.title = f"{APP_TITLE} — {status_label}"
        except Exception:
            pass

        self._notifier.evaluate(
            battery=battery,
            online=online,
            fallback_notify=self._fallback_notify,
        )

    def _fallback_notify(self, title: str, message: str) -> None:
        if not self._stopped:
            self.icon.notify(message, title)

    def _handle_toggle(self, icon: pystray.Icon, item: pystray.MenuItem) -> None:
        self._on_toggle_window()

    def _handle_refresh(self, icon: pystray.Icon, item: pystray.MenuItem) -> None:
        threading.Thread(target=self._on_refresh, daemon=True).start()

    def _handle_exit(self, icon: pystray.Icon, item: pystray.MenuItem) -> None:
        # Dispatch shutdown outside pystray's WndProc thread so WM_STOP and NIM_DELETE pump cleanly.
        threading.Thread(target=self._on_exit, name="TAH-TrayExit", daemon=True).start()

    def stop(self) -> None:
        """Synchronously remove the tray icon (NIM_DELETE) and join pystray's loop thread."""
        with self._stop_lock:
            if self._stopped:
                return
            self._stopped = True

        # Issue immediate Win32 NIM_DELETE before posting WM_STOP so no ghost icon remains.
        try:
            hide_fn = getattr(self.icon, "_hide", None)
            if callable(hide_fn) and getattr(self.icon, "_hwnd", None):
                hide_fn()
        except Exception:
            pass

        try:
            self.icon.visible = False
        except Exception:
            pass

        try:
            self.icon.stop()
        except Exception:
            pass

        tray_thread = getattr(self.icon, "_thread", None)
        if (
            isinstance(tray_thread, threading.Thread)
            and tray_thread.is_alive()
            and tray_thread is not threading.current_thread()
        ):
            try:
                tray_thread.join(timeout=1.5)
            except Exception:
                pass
