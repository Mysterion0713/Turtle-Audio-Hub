"""Unit tests for config persistence, microphone clipping DSP/state machine, and USB tools."""

from __future__ import annotations

import array
import os
import tempfile
import time
import unittest
from unittest.mock import patch

import config
import mic_monitor
import usb_tools


class TestConfigPersistence(unittest.TestCase):
    def test_round_trip_config_persistence(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cfg_path = os.path.join(tmp, "config.json")
            self.assertFalse(config.get_setting("clipping_detector_enabled", False, path=cfg_path))
            self.assertTrue(config.set_setting("clipping_detector_enabled", True, path=cfg_path))
            self.assertTrue(config.get_setting("clipping_detector_enabled", False, path=cfg_path))
            loaded = config.load_config(path=cfg_path)
            self.assertEqual(loaded["clipping_detector_enabled"], True)


class TestMicClippingDspAndTracker(unittest.TestCase):
    def test_silence_does_not_clip(self) -> None:
        samples = [0] * 1600
        rms_dbfs, clip_ratio, is_clipping = mic_monitor.analyze_pcm16_samples(samples)
        self.assertLessEqual(rms_dbfs, -100.0)
        self.assertEqual(clip_ratio, 0.0)
        self.assertFalse(is_clipping)

    def test_loud_clean_audio_below_clip_threshold_does_not_clip(self) -> None:
        # Amplitude 20000 -> ~-4.3 dBFS (> -12 dBFS), but 0% clipped samples (< 31100)
        samples = [20000, -20000] * 800
        rms_dbfs, clip_ratio, is_clipping = mic_monitor.analyze_pcm16_samples(samples)
        self.assertGreater(rms_dbfs, -12.0)
        self.assertEqual(clip_ratio, 0.0)
        self.assertFalse(is_clipping)

    def test_quiet_brief_spike_below_rms_threshold_does_not_clip(self) -> None:
        # 2% clipped samples, but 98% zeros -> RMS is well below -12 dBFS (~-17 dBFS)
        samples = [32767] * 20 + [0] * 980
        rms_dbfs, clip_ratio, is_clipping = mic_monitor.analyze_pcm16_samples(samples)
        self.assertGreater(clip_ratio, 0.01)
        self.assertLess(rms_dbfs, -12.0)
        self.assertFalse(is_clipping)

    def test_sustained_clipped_signal_triggers_true(self) -> None:
        # Loud base + 5% samples >= 31100 -> RMS > -12 dBFS AND clip_ratio > 1%
        samples = [32000, -32000] * 40 + [14000, -14000] * 760
        raw = array.array("h", samples).tobytes()
        rms_dbfs, clip_ratio, is_clipping = mic_monitor.analyze_pcm16_bytes(raw)
        self.assertGreater(rms_dbfs, -12.0)
        self.assertGreater(clip_ratio, 0.01)
        self.assertTrue(is_clipping)

    def test_tracker_requires_continuous_duration_and_enforces_cooldown(self) -> None:
        tracker = mic_monitor.ClippingTracker(required_duration_sec=1.6, cooldown_sec=45.0)
        now = 100.0

        # 1.5s continuous clipping -> not yet triggered
        for _ in range(15):
            self.assertFalse(tracker.update(True, 0.1, now=now))
            now += 0.1

        # Clean chunk resets continuous accumulator
        self.assertFalse(tracker.update(False, 0.1, now=now))
        now += 0.1

        # Next 1.5s -> still not triggered
        for _ in range(15):
            self.assertFalse(tracker.update(True, 0.1, now=now))
            now += 0.1

        # Chunk 16 reaches 1.6s -> triggers alert
        self.assertTrue(tracker.update(True, 0.1, now=now))
        alert_ts = now

        # Continuous clipping during cooldown -> suppressed
        now = alert_ts + 20.0
        for _ in range(20):
            self.assertFalse(tracker.update(True, 0.1, now=now))
            now += 0.1

        # After 45s cooldown elapsed -> triggers again after 1.6s
        now = alert_ts + 46.0
        tracker.reset()
        fired = False
        for _ in range(17):
            if tracker.update(True, 0.1, now=now):
                fired = True
                break
            now += 0.1
        self.assertTrue(fired)

    def test_headset_mic_matching_covers_composite_and_xbox_gip(self) -> None:
        self.assertTrue(mic_monitor.is_headset_mic_match("Headset Microphone (Stealth 600", ""))
        self.assertTrue(mic_monitor.is_headset_mic_match("Turtle Beach Mic", ""))
        self.assertTrue(
            mic_monitor.is_headset_mic_match(
                "Headset Microphone (Xbox Contro",
                r"\\?\usb#vid_10f5&pid_004c&iga_00#7&1234#{6994ad04}",
            )
        )
        self.assertFalse(
            mic_monitor.is_headset_mic_match(
                "Microphone (Realtek(R) Audio)",
                r"\\?\hdaudio#func_01&ven_10ec#{6994ad04}",
            )
        )

    def test_monitor_pauses_when_offline_and_resumes_when_online(self) -> None:
        sessions_started: list[tuple[int, str]] = []

        def fake_capture(self_mon: mic_monitor.MicClippingMonitor, dev_id: int, dev_name: str) -> bool:
            sessions_started.append((dev_id, dev_name))
            self_mon._set_state("monitoring", device_name=dev_name, sample_rate=48000)
            while not self_mon._stop_event.is_set() and self_mon._should_capture():
                time.sleep(0.02)
            return False

        with (
            patch("mic_monitor.find_headset_mic_device", return_value=(1, "Stealth 600")),
            patch.object(mic_monitor.MicClippingMonitor, "_capture_session", fake_capture),
        ):
            mon = mic_monitor.MicClippingMonitor(enabled=True)
            mon.start()
            try:
                # Initially offline -> must remain paused and not start capture
                time.sleep(0.08)
                self.assertEqual(mon.get_status()["state"], "paused_offline")
                self.assertEqual(len(sessions_started), 0)

                # Headset comes Online -> starts capture
                mon.set_headset_online(True)
                deadline = time.time() + 1.5
                while time.time() < deadline and mon.get_status()["state"] != "monitoring":
                    time.sleep(0.02)
                self.assertEqual(mon.get_status()["state"], "monitoring")
                self.assertEqual(len(sessions_started), 1)

                # Headset goes Offline -> pauses capture immediately
                mon.set_headset_online(False)
                deadline = time.time() + 1.5
                while time.time() < deadline and mon.get_status()["state"] != "paused_offline":
                    time.sleep(0.02)
                self.assertEqual(mon.get_status()["state"], "paused_offline")
            finally:
                mon.stop()


class TestUsbTools(unittest.TestCase):
    def test_select_parent_dongle_ignores_child_interfaces_and_hid_nodes(self) -> None:
        candidates = [
            r"HID\VID_10F5&PID_004C&MI_03\8&12345&0&0000",
            r"USB\VID_10F5&PID_004C&MI_00\7&12345&0&0000",
            r"USB\VID_10F5&PID_004C&MI_01\7&12345&0&0001",
            r"USB\VID_10F5&PID_004C&MI_02\7&12345&0&0002",
            r"USB\VID_10F5&PID_004C&IGA_00\7&26F0F6A8&1&0000",
            r"USB\VID_10F5&PID_004C\0000000000000000",
            r"USB\VID_046D&PID_C539\5&11111&0&1",
        ]
        selected = usb_tools.select_parent_dongle_instance_id(candidates)
        self.assertEqual(selected, r"USB\VID_10F5&PID_004C\0000000000000000")

    def test_select_parent_dongle_supports_pid_004b_and_rejects_only_children(self) -> None:
        only_children = [
            r"USB\VID_10F5&PID_004C&MI_00\7&12345&0&0000",
            r"USB\VID_10F5&PID_004C&IGA_00\7&12345&0&0000",
            r"HID\VID_10F5&PID_004B&MI_03\8&12345&0&0000",
        ]
        self.assertIsNone(usb_tools.select_parent_dongle_instance_id(only_children))

        with_004b = only_children + [r"USB\VID_10F5&PID_004B\ABCDEF1234"]
        self.assertEqual(
            usb_tools.select_parent_dongle_instance_id(with_004b),
            r"USB\VID_10F5&PID_004B\ABCDEF1234",
        )

    def test_restart_dongle_reports_uac_cancel_and_success_hint(self) -> None:
        fake_id = r"USB\VID_10F5&PID_004C\0000000000000000"
        with (
            patch("usb_tools.find_parent_dongle_instance_id", return_value=fake_id),
            patch("usb_tools.is_admin", return_value=False),
            patch("usb_tools.os.path.isfile", return_value=True),
            patch("usb_tools.shell_execute_wait", return_value=(False, 1223, "cancelled")) as m_exec,
        ):
            res = usb_tools.restart_dongle()
            self.assertFalse(res["ok"])
            self.assertTrue(res["cancelled"])
            self.assertIn("UAC", res["message"])
            self.assertTrue(m_exec.call_args.kwargs["elevate"])
            self.assertIn(f'/restart-device "{fake_id}"', m_exec.call_args.kwargs["parameters"])

        with (
            patch("usb_tools.find_parent_dongle_instance_id", return_value=fake_id),
            patch("usb_tools.is_admin", return_value=True),
            patch("usb_tools.os.path.isfile", return_value=True),
            patch("usb_tools.shell_execute_wait", return_value=(True, 0, "ok")) as m_exec_ok,
        ):
            res_ok = usb_tools.restart_dongle()
            self.assertTrue(res_ok["ok"])
            self.assertFalse(m_exec_ok.call_args.kwargs["elevate"])
            self.assertIn("штангу мікрофона", res_ok["message"])


if __name__ == "__main__":
    unittest.main()
