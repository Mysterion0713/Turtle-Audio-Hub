"""Unit tests for dynamic 64x64 tray icons, native pystray notifications, and autostart."""

from __future__ import annotations

import os
import sys
import unittest
from unittest.mock import MagicMock, patch

import autostart
import tray


class TestTrayIconsAndNotifier(unittest.TestCase):
    def test_no_winotify_or_powershell_in_codebase(self) -> None:
        root_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        checked_files = [
            "tray.py",
            "main.py",
            "hid_client.py",
            "autostart.py",
            "config.py",
            "mic_monitor.py",
            "usb_tools.py",
            "requirements.txt",
        ]
        for rel in checked_files:
            with open(os.path.join(root_dir, rel), "r", encoding="utf-8") as fh:
                content = fh.read().lower()
            self.assertNotIn("winotify", content, f"Unexpected winotify reference in {rel}")
            self.assertNotIn("powershell", content, f"Unexpected powershell reference in {rel}")
            self.assertNotIn("subprocess", content, f"Unexpected subprocess reference in {rel}")

    def test_icon_dimensions_and_color_thresholds(self) -> None:
        img_green = tray.create_battery_icon(85, True)
        img_yellow = tray.create_battery_icon(35, True)
        img_red = tray.create_battery_icon(15, True)
        img_full = tray.create_battery_icon(100, True)
        img_off = tray.create_battery_icon(None, False)

        for img in (img_green, img_yellow, img_red, img_full, img_off):
            self.assertEqual(img.size, (64, 64))

        # Verify background badge color pixel (10, 10) inside rounded border
        self.assertEqual(img_green.getpixel((10, 10)), (34, 197, 94, 255))
        self.assertEqual(img_yellow.getpixel((10, 10)), (250, 204, 21, 255))
        self.assertEqual(img_red.getpixel((10, 10)), (239, 68, 68, 255))
        self.assertEqual(img_off.getpixel((10, 10)), (71, 85, 105, 255))

    def test_battery_notifier_one_shot_hysteresis_via_native_callback(self) -> None:
        notifier = tray.BatteryNotifier()
        fired: list[tuple[str, str]] = []

        def fake_notify(title: str, message: str) -> None:
            fired.append((title, message))

        # Above threshold -> no notifications
        notifier.evaluate(55, True, notify_callback=fake_notify)
        self.assertEqual(len(fired), 0)

        # Drop to 20% -> fires once
        notifier.evaluate(20, True, notify_callback=fake_notify)
        self.assertEqual(len(fired), 1)
        self.assertIn("20%", fired[-1][1])

        # Repeated 18% or Offline bounce -> does not re-fire
        notifier.evaluate(18, True, notify_callback=fake_notify)
        notifier.evaluate(None, False, notify_callback=fake_notify)
        notifier.evaluate(18, True, notify_callback=fake_notify)
        self.assertEqual(len(fired), 1)

        # Drop to 10% -> fires critical notification once
        notifier.evaluate(10, True, notify_callback=fake_notify)
        self.assertEqual(len(fired), 2)
        self.assertIn("10%", fired[-1][1])

        notifier.evaluate(8, True, notify_callback=fake_notify)
        self.assertEqual(len(fired), 2)

        # Charging above 20% resets both flags
        notifier.evaluate(35, True, notify_callback=fake_notify)
        notifier.evaluate(19, True, notify_callback=fake_notify)
        self.assertEqual(len(fired), 3)

    def test_tray_manager_routes_low_battery_to_pystray_notify(self) -> None:
        fake_icon = MagicMock()
        with patch("tray.pystray.Icon", return_value=fake_icon):
            mgr = tray.TrayManager(
                on_toggle_window=lambda: None,
                on_refresh=lambda: None,
                on_exit=lambda: None,
            )
            # High charge -> icon updates, no notification
            mgr.update_status("online", "Online", 80)
            fake_icon.notify.assert_not_called()

            # Drop to 20% -> pystray icon.notify(message, title) called once
            mgr.update_status("online", "Online", 20)
            self.assertEqual(fake_icon.notify.call_count, 1)
            msg_20, title_20 = fake_icon.notify.call_args.args
            self.assertIn("20%", msg_20)
            self.assertIn("Низький заряд", title_20)

            # Drop to 10% -> pystray icon.notify(message, title) called again
            mgr.update_status("online", "Online", 10)
            self.assertEqual(fake_icon.notify.call_count, 2)
            msg_10, title_10 = fake_icon.notify.call_args.args
            self.assertIn("10%", msg_10)
            self.assertIn("Критичний заряд", title_10)

            # After stop(), notify returns False and never invokes icon.notify
            mgr.stop()
            self.assertFalse(mgr.notify("Title", "Message"))
            self.assertEqual(fake_icon.notify.call_count, 2)

    def test_autostart_command_uses_sys_executable_when_frozen_onedir(self) -> None:
        fake_exe = r"C:\Apps\TurtleAudioHub\TurtleAudioHub.exe"
        with (
            patch.object(sys, "frozen", True, create=True),
            patch.object(sys, "executable", fake_exe),
        ):
            self.assertEqual(autostart.get_autostart_command(), f'"{fake_exe}"')


if __name__ == "__main__":
    unittest.main()
