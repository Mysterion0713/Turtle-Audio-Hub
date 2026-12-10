"""Unit tests for dynamic 64x64 tray icons and one-shot battery notification hysteresis."""

from __future__ import annotations

import unittest
from unittest.mock import patch

import tray


class TestTrayIconsAndNotifier(unittest.TestCase):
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

    def test_battery_notifier_one_shot_hysteresis(self) -> None:
        notifier = tray.BatteryNotifier()
        fired: list[tuple[str, str]] = []

        def fake_dispatch(title: str, message: str, fallback: object) -> None:
            fired.append((title, message))

        with patch.object(tray.BatteryNotifier, "_dispatch_toast", side_effect=fake_dispatch):
            # Above threshold -> no notifications
            notifier.evaluate(55, True)
            self.assertEqual(len(fired), 0)

            # Drop to 20% -> fires once
            notifier.evaluate(20, True)
            self.assertEqual(len(fired), 1)
            self.assertIn("20%", fired[-1][1])

            # Repeated 18% or Offline bounce -> does not re-fire
            notifier.evaluate(18, True)
            notifier.evaluate(None, False)
            notifier.evaluate(18, True)
            self.assertEqual(len(fired), 1)

            # Drop to 10% -> fires critical notification once
            notifier.evaluate(10, True)
            self.assertEqual(len(fired), 2)
            self.assertIn("10%", fired[-1][1])

            notifier.evaluate(8, True)
            self.assertEqual(len(fired), 2)

            # Charging above 20% resets both flags
            notifier.evaluate(35, True)
            notifier.evaluate(19, True)
            self.assertEqual(len(fired), 3)


if __name__ == "__main__":
    unittest.main()
