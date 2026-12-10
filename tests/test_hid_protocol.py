"""Unit tests for Airoha RACE USB HID protocol parsing, safety guards, EQ 1..4, and reconnects."""

from __future__ import annotations

import unittest
from unittest.mock import MagicMock, patch

import hid_client as hc


def _pad62(prefix: bytes) -> bytes:
    assert len(prefix) <= 62
    return prefix + bytes(62 - len(prefix))


class TestRaceProtocolAndParsing(unittest.TestCase):
    def test_output_report_is_exactly_62_bytes(self) -> None:
        report = hc.TurtleHidClient.build_output_report(0x80, hc.RACE_READ_BATTERY)
        self.assertEqual(len(report), 62)
        self.assertEqual(report[0], 0x06)
        self.assertEqual(report[1], len(hc.RACE_READ_BATTERY))
        self.assertEqual(report[2], 0x80)
        self.assertEqual(report[3 : 3 + len(hc.RACE_READ_BATTERY)], hc.RACE_READ_BATTERY)
        self.assertTrue(all(b == 0 for b in report[3 + len(hc.RACE_READ_BATTERY) :]))

    def test_forbidden_0x0cce_command_is_blocked(self) -> None:
        unsafe_payload = bytes.fromhex("05 5A 02 00 CE 0C")
        with self.assertRaises(RuntimeError):
            hc.TurtleHidClient.build_output_report(0x80, unsafe_payload)

    def test_extract_race_buffer_respects_3_byte_hid_header(self) -> None:
        report = _pad62(bytes.fromhex("07 09 80 05 5D 05 00 D6 0C 00 00 5D"))
        race = hc.extract_race_buffer(report)
        self.assertEqual(race, bytes.fromhex("05 5D 05 00 D6 0C 00 00 5D"))

        self.assertEqual(hc.extract_race_buffer(b""), b"")
        self.assertEqual(hc.extract_race_buffer(_pad62(bytes.fromhex("06 05 80 01 02 03 04 05"))), b"")
        self.assertEqual(hc.extract_race_buffer(_pad62(bytes.fromhex("07 00 80"))), b"")

    def test_parse_battery_with_leading_ack_frame(self) -> None:
        # Exact trace captured from Stealth 600X Gen 2 USB (PID 0x004C)
        report = _pad62(
            bytes.fromhex("07 10 80 05 5B 03 00 D6 0C 00 05 5D 05 00 D6 0C 00 00 5D")
        )
        race = hc.extract_race_buffer(report)
        self.assertEqual(hc.parse_battery_response(race), 93)

    def test_parse_battery_rejects_out_of_range_and_empty(self) -> None:
        bad = bytes.fromhex("05 5D 05 00 D6 0C 00 00 65")  # 101%
        self.assertIsNone(hc.parse_battery_response(bad))
        self.assertIsNone(hc.parse_battery_response(b""))

    def test_parse_firmware_from_real_multiframe_trace(self) -> None:
        # Real dongle FW trace with leading 05 5C notification, 05 5B ACK, and length-prefixed UTF-8
        race = bytes.fromhex(
            "05 5C 03 00 80 2C 1C "
            "05 5B 03 00 07 1C 00 "
            "05 5D 0C 00 07 1C 00 00 07 31 2E 30 2E 34 2E 31"
        )
        self.assertEqual(hc.parse_firmware_response(race), "1.0.4.1")

    def test_parse_audio_params_and_eq_1_to_4_bounds(self) -> None:
        mic_race = bytes.fromhex("05 5B 06 00 01 09 21 00 00 1F")
        tones_race = bytes.fromhex("05 5B 06 00 01 09 20 00 00 0F")
        self.assertEqual(
            hc.parse_audio_param_response(mic_race, hc.SUBKEY_MIC_MONITOR, 0, 31), 31
        )
        self.assertEqual(
            hc.parse_audio_param_response(tones_race, hc.SUBKEY_TONES, 0, 15), 15
        )

        # EQ index 0 is invalid/forbidden; only 1..4 are valid presets.
        eq0_race = bytes.fromhex("05 5B 06 00 01 09 00 00 00 00")
        eq5_race = bytes.fromhex("05 5B 06 00 01 09 00 00 00 05")
        self.assertIsNone(
            hc.parse_audio_param_response(eq0_race, hc.SUBKEY_EQ, hc.EQ_PRESET_MIN, hc.EQ_PRESET_MAX)
        )
        self.assertIsNone(
            hc.parse_audio_param_response(eq5_race, hc.SUBKEY_EQ, hc.EQ_PRESET_MIN, hc.EQ_PRESET_MAX)
        )
        for preset in (1, 2, 3, 4):
            eq_race = bytes.fromhex(f"05 5B 06 00 01 09 00 00 00 0{preset}")
            self.assertEqual(
                hc.parse_audio_param_response(
                    eq_race, hc.SUBKEY_EQ, hc.EQ_PRESET_MIN, hc.EQ_PRESET_MAX
                ),
                preset,
            )


class TestClientStatesAndSafety(unittest.TestCase):
    def test_set_eq_preset_rejects_zero_and_out_of_bounds(self) -> None:
        client = hc.TurtleHidClient()
        for invalid in (0, -1, 5, 99):
            with self.assertRaises(ValueError):
                client.set_eq_preset(invalid)

    def test_no_dongle_and_xbox_gip_detection(self) -> None:
        client = hc.TurtleHidClient()
        with (
            patch("hid.enumerate", return_value=[]),
            patch("hid_client.is_xbox_gip_dongle_present", return_value=True),
            patch.object(client._gip_unlocker, "ensure_registered", return_value=True),
            patch.object(client._gip_unlocker, "poke_and_wait_for_hid", return_value=False) as poke,
        ):
            state = client.poll_state(force_full=True)
            self.assertEqual(state.status, "no_dongle")
            self.assertEqual(state.status_label, "Донгл не знайдено")
            self.assertTrue(state.xbox_gip_mode)
            poke.assert_called_once()

    def test_offline_headset_when_dongle_alive_but_no_battery_reply(self) -> None:
        client = hc.TurtleHidClient()
        entries = [
            {
                "vendor_id": 0x10F5,
                "product_id": 0x004C,
                "usage_page": 0xFF13,
                "usage": 0x0001,
                "path": b"LIVE_DONGLE",
            }
        ]

        def fake_dev_factory() -> MagicMock:
            dev = MagicMock()
            last = {}

            def write_fn(buf: bytes) -> int:
                last["buf"] = bytes(buf)
                return 62

            def get_in_fn(rep_id: int, size: int) -> list[int]:
                b = last["buf"]
                rcpt = b[2]
                cmd = b[7:9]
                if rcpt == 0x00 and cmd == b"\x07\x1C":
                    return list(
                        _pad62(
                            bytes.fromhex(
                                "07 10 00 05 5D 0C 00 07 1C 00 00 07 31 2E 30 2E 34 2E 31"
                            )
                        )
                    )
                # Powered-off headset returns empty report on rcpt=0x80
                return list(_pad62(bytes.fromhex("07 00 80")))

            dev.write.side_effect = write_fn
            dev.get_input_report.side_effect = get_in_fn
            return dev

        with (
            patch("hid.enumerate", return_value=entries),
            patch("hid.device", side_effect=fake_dev_factory),
            patch.object(client._gip_unlocker, "ensure_registered", return_value=True),
            patch("time.sleep", return_value=None),
        ):
            state = client.poll_state(force_full=True)
            self.assertEqual(state.status, "offline")
            self.assertEqual(state.status_label, "Offline")
            self.assertEqual(state.dongle_fw, "1.0.4.1")
            self.assertIsNone(state.battery)

    def test_hotplug_skips_stale_path_and_recovers_online(self) -> None:
        client = hc.TurtleHidClient()
        entries = [
            {
                "vendor_id": 0x10F5,
                "product_id": 0x004C,
                "usage_page": 0xFF13,
                "usage": 0x0001,
                "path": b"STALE_UNPLUGGED_PATH",
            },
            {
                "vendor_id": 0x10F5,
                "product_id": 0x004C,
                "usage_page": 0xFF13,
                "usage": 0x0001,
                "path": b"FRESH_LIVE_PATH",
            },
        ]

        def fake_dev_factory() -> MagicMock:
            dev = MagicMock()
            last = {}

            def open_fn(path: bytes) -> None:
                if path == b"STALE_UNPLUGGED_PATH":
                    raise OSError("Device disconnected")

            def write_fn(buf: bytes) -> int:
                last["buf"] = bytes(buf)
                return 62

            def get_in_fn(rep_id: int, size: int) -> list[int]:
                b = last["buf"]
                cmd = b[7:9]
                if cmd == b"\x07\x1C":
                    return list(
                        _pad62(
                            bytes.fromhex(
                                "07 10 00 05 5D 0C 00 07 1C 00 00 07 31 2E 30 2E 34 2E 31"
                            )
                        )
                    )
                if cmd == b"\xD6\x0C":
                    return list(
                        _pad62(bytes.fromhex("07 09 80 05 5D 05 00 D6 0C 00 00 58"))
                    )
                if cmd == b"\x01\x09":
                    sub = b[9:11]
                    val = 2 if sub == b"\x00\x00" else 7
                    return list(
                        _pad62(
                            bytes.fromhex(
                                f"07 0A 80 05 5B 06 00 01 09 {sub[0]:02X} {sub[1]:02X} 00 {val:02X}"
                            )
                        )
                    )
                return list(_pad62(bytes.fromhex("07 07 80 05 5B 03 00 00 09 00")))

            dev.open_path.side_effect = open_fn
            dev.write.side_effect = write_fn
            dev.get_input_report.side_effect = get_in_fn
            return dev

        with (
            patch("hid.enumerate", return_value=entries),
            patch("hid.device", side_effect=fake_dev_factory),
            patch.object(client._gip_unlocker, "ensure_registered", return_value=True),
            patch("time.sleep", return_value=None),
        ):
            state = client.poll_state(force_full=True)
            self.assertEqual(state.status, "online")
            self.assertEqual(state.battery, 88)
            self.assertEqual(state.eq_preset, 2)
            self.assertEqual(state.mic_monitor, 7)
            self.assertEqual(state.tones, 7)
            self.assertEqual(state.dongle_fw, "1.0.4.1")
            self.assertEqual(state.headset_fw, "1.0.4.1")


if __name__ == "__main__":
    unittest.main()
