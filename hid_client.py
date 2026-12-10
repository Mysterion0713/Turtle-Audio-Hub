"""Thread-safe Airoha RACE (AB1565) over USB HID client for Turtle Beach Stealth 600 Gen 2 USB."""

from __future__ import annotations

import ctypes
from ctypes import (
    POINTER,
    Structure,
    byref,
    c_int32,
    c_int64,
    c_uint8,
    c_uint16,
    c_uint32,
    c_uint64,
    c_ulong,
    c_void_p,
)
from dataclasses import asdict, dataclass
from datetime import datetime
import os
import sys
import threading
import time
from typing import Any, Callable, Optional

import hid

VENDOR_ID = 0x10F5
USAGE_PAGE = 0xFF13
USAGE = 0x0001

OUTPUT_REPORT_ID = 0x06
INPUT_REPORT_ID = 0x07
REPORT_SIZE = 62
READ_DELAY_SEC = 0.20
FOLLOWUP_DELAY_SEC = 0.10

EQ_PRESET_MIN = 1
EQ_PRESET_MAX = 4

# Strictly blocked commands (0x0CCE freezes the HID endpoint).
FORBIDDEN_RACE_COMMAND_IDS = frozenset({0x0CCE})

# Verified Airoha RACE read payloads.
RACE_READ_BATTERY = bytes.fromhex("05 5A 03 00 D6 0C 00")
RACE_READ_FIRMWARE = bytes.fromhex("05 5A 03 00 07 1C 00")
RACE_READ_MIC_MONITOR = bytes.fromhex("05 5A 04 00 01 09 21 00")
RACE_READ_TONES = bytes.fromhex("05 5A 04 00 01 09 20 00")
RACE_READ_EQ = bytes.fromhex("05 5A 04 00 01 09 00 00")

CMD_ID_BATTERY = b"\xD6\x0C"
CMD_ID_FIRMWARE = b"\x07\x1C"
CMD_ID_AUDIO_GET = b"\x01\x09"
CMD_ID_AUDIO_SET = b"\x00\x09"

SUBKEY_MIC_MONITOR = b"\x21\x00"
SUBKEY_TONES = b"\x20\x00"
SUBKEY_EQ = b"\x00\x00"


@dataclass(frozen=True)
class DeviceProfile:
    """USB HID target profile for supported Turtle Beach Stealth 600 Gen 2 hardware."""

    pid: int
    name: str
    headset_recipient: int
    has_dongle: bool


# Priority order: wireless transmitters first, then direct USB-C headset connection.
SUPPORTED_PROFILES: tuple[DeviceProfile, ...] = (
    DeviceProfile(
        pid=0x004C,
        name="Stealth 600 Gen 2 Xbox/GIP Dongle",
        headset_recipient=0x80,
        has_dongle=True,
    ),
    DeviceProfile(
        pid=0x004B,
        name="Stealth 600 Gen 2 USB/PC Dongle",
        headset_recipient=0x80,
        has_dongle=True,
    ),
    DeviceProfile(
        pid=0x0049,
        name="Stealth 600 Gen 2 USB-C Direct",
        headset_recipient=0x00,
        has_dongle=False,
    ),
)

PROFILES_BY_PID: dict[int, DeviceProfile] = {p.pid: p for p in SUPPORTED_PROFILES}


@dataclass
class DetectedDevice:
    """Resolved HID interface path and its matching device profile."""

    path: bytes | str
    profile: DeviceProfile


@dataclass
class HeadsetState:
    """Snapshot of dongle and headset status exposed to the UI and system tray."""

    status: str = "no_dongle"  # "online" | "offline" | "no_dongle"
    status_label: str = "Донгл не знайдено"
    pid: Optional[int] = None
    pid_hex: Optional[str] = None
    device_name: Optional[str] = None
    connection_mode: Optional[str] = None  # "dongle" | "usb" | None
    xbox_gip_mode: bool = False
    battery: Optional[int] = None
    mic_monitor: Optional[int] = None
    tones: Optional[int] = None
    eq_preset: Optional[int] = None
    dongle_fw: Optional[str] = None
    headset_fw: Optional[str] = None
    updated_at: str = ""

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)


def is_xbox_gip_dongle_present() -> bool:
    """Check via Win32 cfgmgr32 whether any VID_10F5&PID_004C USB device is currently started."""
    if sys.platform != "win32":
        return False
    try:
        cfg = ctypes.windll.cfgmgr32
        devinst = c_uint32(0)
        # Fast path: default Stealth 600X Gen 2 USB instance ID.
        if (
            cfg.CM_Locate_DevNodeW(
                byref(devinst),
                r"USB\VID_10F5&PID_004C\0000000000000000",
                0,
            )
            == 0
        ):
            status = c_ulong(0)
            problem = c_ulong(0)
            if (
                cfg.CM_Get_DevNode_Status(
                    byref(status), byref(problem), devinst, 0
                )
                == 0
            ):
                if bool(status.value & 0x08):  # DN_STARTED
                    return True

        # General path: scan all present USB devices for VID_10F5&PID_004C regardless of serial.
        # CM_GETIDLIST_FILTER_ENUMERATOR (0x1) | CM_GETIDLIST_FILTER_PRESENT (0x100)
        flags = 0x00000101
        size = c_ulong(0)
        if cfg.CM_Get_Device_ID_List_SizeW(byref(size), "USB", flags) == 0 and size.value > 1:
            buf = ctypes.create_unicode_buffer(size.value)
            if cfg.CM_Get_Device_ID_ListW("USB", buf, size.value, flags) == 0:
                raw_text = ctypes.wstring_at(buf, size.value)
                for dev_id in raw_text.split("\x00"):
                    if not dev_id:
                        break
                    upper = dev_id.upper()
                    if "VID_10F5&PID_004C" in upper and "&MI_" not in upper and "&IGA_" not in upper:
                        return True
        return False
    except Exception:
        return False


class _GUID(Structure):
    """Win32/WinRT 128-bit GUID structure."""

    _fields_ = [
        ("Data1", c_uint32),
        ("Data2", c_uint16),
        ("Data3", c_uint16),
        ("Data4", c_uint8 * 8),
    ]

    @classmethod
    def from_str(cls, text: str) -> "_GUID":
        cleaned = text.strip("{}").replace("-", "")
        d1 = int(cleaned[0:8], 16)
        d2 = int(cleaned[8:12], 16)
        d3 = int(cleaned[12:16], 16)
        d4 = (c_uint8 * 8)(*(int(cleaned[16 + i * 2 : 18 + i * 2], 16) for i in range(8)))
        return cls(d1, d2, d3, d4)

    def __eq__(self, other: object) -> bool:
        if not isinstance(other, _GUID):
            return False
        return bytes(self) == bytes(other)


class _ComObject(Structure):
    _fields_ = [("lpVtbl", c_void_p)]


class AirohaGipUnlocker:
    """Pure-ctypes WinRT Windows.Gaming.Input.Custom unlocker for 10F5:004C Xbox GIP dongles.

    When plugged in or after a PC reboot, the Stealth 600X Gen 2 USB transmitter (10F5:004C)
    starts in Xbox GIP mode (dc1-controller.inf), where HID interface MI_03 (0xFF13) is disabled.
    Registering custom GIP interface {C91E76C0-1C6E-450B-8B33-5DB3947F6416}, subscribing to
    RawGameControllerAdded/Removed, and sending GIP Command (0), messageId 0x1B (27), payload
    [0x01, 0x02, 0x03, 0x04, 0x09] instructs the dongle to re-enumerate as a standard USB
    Composite Device with HID 0xFF13 enabled.
    """

    _instance: Optional["AirohaGipUnlocker"] = None
    _instance_lock = threading.Lock()

    # Standard COM / WinRT IIDs
    _S_OK = 0
    _E_NOINTERFACE = c_int32(0x80004002).value
    _IID_IUnknown = _GUID.from_str("00000000-0000-0000-C000-000000000046")
    _IID_IInspectable = _GUID.from_str("AF86E2E0-B12D-4C6A-9C5A-D7AA65101E90")
    _IID_IAgileObject = _GUID.from_str("94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90")
    _IID_IGameControllerFactoryManagerStatics = _GUID.from_str(
        "36CB66E3-D0A1-4986-A24C-40B137DEBA9E"
    )
    _IID_ICustomGameControllerFactory = _GUID.from_str(
        "69A0AE5E-758E-4CBE-ACE6-62155FE9126F"
    )
    _IID_IGameControllerProvider = _GUID.from_str("E6D73982-2996-4559-B16C-3E57D46E58D6")
    _IID_IGipGameControllerProvider = _GUID.from_str(
        "DBCF1E19-1AF5-45A8-BF02-A0EE50C823FC"
    )
    _IID_IGameController = _GUID.from_str("1BAF6522-5F64-42C5-8267-B9FE2215BFBD")
    _IID_IGameControllerInputSink = _GUID.from_str(
        "1FF6F922-C640-4C78-A820-9A715C558BCB"
    )
    _IID_IGipGameControllerInputSink = _GUID.from_str(
        "A2108ABF-09F1-43BC-A140-80F899EC36FB"
    )
    # Private WinRT COM aggregation interface queried by Windows.Gaming.Input.dll on custom controllers.
    _IID_IAggregableInspectable = _GUID.from_str(
        "06E58977-7684-4DC5-BAD1-CDA52A4AA06D"
    )
    _IID_IRawGameControllerStatics = _GUID.from_str(
        "EB8D0792-E95A-4B19-AFC7-0A59F8BF759E"
    )
    # WinRT parameterized IID for EventHandler<Windows.Gaming.Input.RawGameController>
    _IID_IEventHandler_RawGameController = _GUID.from_str(
        "00621C22-42E8-529F-9270-836B32931D72"
    )

    # Airoha GIP custom interface GUID and mode-switch payload
    _GUID_AIROHA_GIP = _GUID.from_str("C91E76C0-1C6E-450B-8B33-5DB3947F6416")
    _GIP_CLASS_COMMAND = 0
    _GIP_MSG_ID_SWITCH_HID = 0x1B
    _GIP_SWITCH_PAYLOAD = (c_uint8 * 5)(0x01, 0x02, 0x03, 0x04, 0x09)

    def __init__(self) -> None:
        self._reg_lock = threading.Lock()
        self._prov_lock = threading.Lock()
        self._registered = False
        self._raw_events_subscribed = False
        self._verbose = False
        self._recent_logs: list[str] = []
        self._keepalive: list[Any] = []
        self._controller_seen_event = threading.Event()
        self._unlock_sent_event = threading.Event()
        self._gip_removed_event = threading.Event()
        self._on_reconnected_callbacks: list[Callable[[], None]] = []
        self._raw_statics_ptr: int = 0
        self._active_gip_ptr: int = 0
        self._last_error: Optional[str] = None

    @classmethod
    def instance(cls) -> "AirohaGipUnlocker":
        with cls._instance_lock:
            if cls._instance is None:
                cls._instance = cls()
            return cls._instance

    def set_verbose(self, enabled: bool) -> None:
        self._verbose = bool(enabled)

    def get_diagnostics(self) -> dict[str, Any]:
        return {
            "registered": self._registered,
            "raw_events_subscribed": self._raw_events_subscribed,
            "controller_seen": self._controller_seen_event.is_set(),
            "unlock_sent": self._unlock_sent_event.is_set(),
            "gip_removed": self._gip_removed_event.is_set(),
            "last_error": self._last_error,
            "logs": list(self._recent_logs[-20:]),
        }

    def _log(self, msg: str) -> None:
        line = f"[{datetime.now().strftime('%H:%M:%S')}] {msg}"
        self._recent_logs.append(line)
        if len(self._recent_logs) > 50:
            self._recent_logs = self._recent_logs[-50:]
        if self._verbose:
            try:
                print(f"[GIP] {line}", flush=True)
            except Exception:
                pass
        try:
            local_app = os.environ.get("LOCALAPPDATA")
            if local_app:
                log_dir = os.path.join(local_app, "TurtleAudioHub")
                os.makedirs(log_dir, exist_ok=True)
                log_file = os.path.join(log_dir, "gip_unlock.log")
                if os.path.isfile(log_file) and os.path.getsize(log_file) > 32768:
                    os.remove(log_file)
                with open(log_file, "a", encoding="utf-8") as fh:
                    fh.write(line + "\n")
        except Exception:
            pass

    def add_reconnect_callback(self, callback: Callable[[], None]) -> None:
        if callback not in self._on_reconnected_callbacks:
            self._on_reconnected_callbacks.append(callback)

    @staticmethod
    def _init_thread_winrt() -> Optional[Any]:
        if sys.platform != "win32":
            return None
        try:
            combase = ctypes.windll.combase
            combase.RoInitialize.argtypes = [c_int32]
            combase.RoInitialize.restype = c_int32
            # RO_INIT_MULTITHREADED = 1 (accepts S_OK, S_FALSE, or RPC_E_CHANGED_MODE on STA threads)
            combase.RoInitialize(1)
            return combase
        except Exception:
            return None

    @staticmethod
    def _has_hid_target() -> bool:
        try:
            return any(
                d.get("usage_page") == USAGE_PAGE and d.get("product_id") in PROFILES_BY_PID
                for d in hid.enumerate(VENDOR_ID, 0)
            )
        except Exception:
            return False

    def ensure_registered(self) -> bool:
        """Register the immortal Airoha GIP factory and RawGameControllerAdded listener once."""
        if sys.platform != "win32":
            return False

        combase = self._init_thread_winrt()
        if combase is None:
            self._last_error = "RoInitialize unavailable"
            return False

        with self._reg_lock:
            if self._registered:
                return True

            try:
                combase.WindowsCreateString.argtypes = [
                    ctypes.c_wchar_p,
                    c_uint32,
                    POINTER(c_void_p),
                ]
                combase.WindowsCreateString.restype = c_int32
                combase.WindowsDeleteString.argtypes = [c_void_p]
                combase.WindowsDeleteString.restype = c_int32
                combase.RoGetActivationFactory.argtypes = [
                    c_void_p,
                    POINTER(_GUID),
                    POINTER(c_void_p),
                ]
                combase.RoGetActivationFactory.restype = c_int32

                fn_qi_t = ctypes.WINFUNCTYPE(
                    c_int32, c_void_p, POINTER(_GUID), POINTER(c_void_p)
                )
                fn_addref_t = ctypes.WINFUNCTYPE(c_ulong, c_void_p)
                fn_release_t = ctypes.WINFUNCTYPE(c_ulong, c_void_p)
                fn_getiids_t = ctypes.WINFUNCTYPE(
                    c_int32, c_void_p, POINTER(c_ulong), POINTER(c_void_p)
                )
                fn_getrcn_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, POINTER(c_void_p))
                fn_gettrust_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, POINTER(c_int32))
                fn_stub2_t = ctypes.WINFUNCTYPE(
                    c_int32, c_void_p, c_void_p, POINTER(c_void_p)
                )
                fn_stub1_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, c_void_p)
                fn_create_ctrl_t = ctypes.WINFUNCTYPE(
                    c_int32, c_void_p, c_void_p, POINTER(c_void_p)
                )
                fn_on_ctrl_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, c_void_p)
                fn_event_inv_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, c_void_p, c_void_p)
                fn_sink_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, c_uint64)
                fn_gip_key_t = ctypes.WINFUNCTYPE(
                    c_int32, c_void_p, c_uint64, c_uint8, c_uint8
                )
                fn_gip_msg_t = ctypes.WINFUNCTYPE(
                    c_int32,
                    c_void_p,
                    c_uint64,
                    c_int32,
                    c_uint8,
                    c_uint8,
                    c_uint32,
                    POINTER(c_uint8),
                )
                fn_get_u16_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, POINTER(c_uint16))
                fn_get_u8_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, POINTER(c_uint8))
                fn_send_gip_t = ctypes.WINFUNCTYPE(
                    c_int32, c_void_p, c_int32, c_uint8, c_uint32, POINTER(c_uint8)
                )

                ctrl_obj = _ComObject()
                agg_obj = _ComObject()
                sink_obj = _ComObject()
                gip_sink_obj = _ComObject()
                factory_obj = _ComObject()
                added_handler_obj = _ComObject()
                removed_handler_obj = _ComObject()

                def _guid_str(g: _GUID) -> str:
                    d4 = bytes(g.Data4)
                    return (
                        f"{g.Data1:08X}-{g.Data2:04X}-{g.Data3:04X}-"
                        f"{d4[0]:02X}{d4[1]:02X}-{d4[2]:02X}{d4[3]:02X}{d4[4]:02X}{d4[5]:02X}{d4[6]:02X}{d4[7]:02X}"
                    )

                def _send_once(gip_ptr: int, tag: str) -> int:
                    gip_vtbl = ctypes.cast(
                        ctypes.cast(gip_ptr, POINTER(c_void_p))[0],
                        POINTER(c_void_p),
                    )
                    hr_s = fn_send_gip_t(gip_vtbl[6])(
                        gip_ptr,
                        self._GIP_CLASS_COMMAND,
                        self._GIP_MSG_ID_SWITCH_HID,
                        len(self._GIP_SWITCH_PAYLOAD),
                        self._GIP_SWITCH_PAYLOAD,
                    )
                    self._log(
                        f"SendMessage({tag}, class=0, id=0x1B, 0102030409) "
                        f"-> HR=0x{hr_s & 0xFFFFFFFF:08X}"
                    )
                    if hr_s == self._S_OK:
                        self._unlock_sent_event.set()
                    return hr_s

                def _release_active_gip() -> None:
                    with self._prov_lock:
                        ptr = self._active_gip_ptr
                        self._active_gip_ptr = 0
                    if ptr:
                        try:
                            vt = ctypes.cast(
                                ctypes.cast(ptr, POINTER(c_void_p))[0], POINTER(c_void_p)
                            )
                            fn_release_t(vt[2])(ptr)
                        except Exception:
                            pass

                def ctrl_qi(this: int, riid_ptr: Any, ppv: Any) -> int:
                    iid = riid_ptr.contents
                    if iid in (
                        self._IID_IUnknown,
                        self._IID_IInspectable,
                        self._IID_IAgileObject,
                        self._IID_IGameController,
                    ):
                        ppv[0] = ctypes.addressof(ctrl_obj)
                        return self._S_OK
                    if iid == self._IID_IAggregableInspectable:
                        ppv[0] = ctypes.addressof(agg_obj)
                        return self._S_OK
                    if iid == self._IID_IGameControllerInputSink:
                        ppv[0] = ctypes.addressof(sink_obj)
                        return self._S_OK
                    if iid == self._IID_IGipGameControllerInputSink:
                        ppv[0] = ctypes.addressof(gip_sink_obj)
                        return self._S_OK
                    self._log(f"ctrl_qi unmatched IID={_guid_str(iid)}")
                    ppv[0] = None
                    return self._E_NOINTERFACE

                def fac_qi(this: int, riid_ptr: Any, ppv: Any) -> int:
                    iid = riid_ptr.contents
                    if iid in (
                        self._IID_IUnknown,
                        self._IID_IInspectable,
                        self._IID_IAgileObject,
                        self._IID_ICustomGameControllerFactory,
                    ):
                        ppv[0] = ctypes.addressof(factory_obj)
                        return self._S_OK
                    self._log(f"fac_qi unmatched IID={_guid_str(iid)}")
                    ppv[0] = None
                    return self._E_NOINTERFACE

                def make_eh_qi(target_obj: _ComObject) -> Any:
                    def _qi(this: int, riid_ptr: Any, ppv: Any) -> int:
                        iid = riid_ptr.contents
                        if iid in (
                            self._IID_IUnknown,
                            self._IID_IAgileObject,
                            self._IID_IEventHandler_RawGameController,
                        ):
                            ppv[0] = ctypes.addressof(target_obj)
                            return self._S_OK
                        ppv[0] = None
                        return self._E_NOINTERFACE

                    return _qi

                def addref_immortal(this: int) -> int:
                    return 2

                def release_immortal(this: int) -> int:
                    return 1

                def getiids_empty(this: int, cnt: Any, iids: Any) -> int:
                    cnt[0] = 0
                    iids[0] = None
                    return self._S_OK

                def getrcn_ctrl(this: int, hs: Any) -> int:
                    name = "TurtleAudioHub.AirohaGipController"
                    hstr = c_void_p(0)
                    combase.WindowsCreateString(name, len(name), byref(hstr))
                    hs[0] = hstr.value
                    return self._S_OK

                def getrcn_fac(this: int, hs: Any) -> int:
                    name = "TurtleAudioHub.AirohaGipFactory"
                    hstr = c_void_p(0)
                    combase.WindowsCreateString(name, len(name), byref(hstr))
                    hs[0] = hstr.value
                    return self._S_OK

                def gettrust_base(this: int, tl: Any) -> int:
                    tl[0] = 0
                    return self._S_OK

                def stub_out_null(this: int, out_p: Any) -> int:
                    if out_p:
                        ctypes.cast(out_p, POINTER(c_void_p))[0] = None
                    return self._S_OK

                def stub_event_add(this: int, handler: int, token_out: Any) -> int:
                    if token_out:
                        token_out[0] = None
                    return self._S_OK

                def stub_noop1(this: int, arg: int) -> int:
                    return self._S_OK

                def agg_set_outer(this: int, outer_ptr: int) -> int:
                    self._log(f"IAggregableInspectable.SetOuter(0x{outer_ptr or 0:X}) -> S_OK")
                    return self._S_OK

                def sink_resumed(this: int, ts: int) -> int:
                    self._log(f"IGameControllerInputSink.OnInputResumed(ts={ts})")
                    with self._prov_lock:
                        ptr = self._active_gip_ptr
                    if ptr and not self._gip_removed_event.is_set() and not self._has_hid_target():
                        try:
                            _send_once(ptr, "on_input_resumed")
                        except Exception:
                            pass
                    return self._S_OK

                def sink_suspended(this: int, ts: int) -> int:
                    self._log(f"IGameControllerInputSink.OnInputSuspended(ts={ts})")
                    return self._S_OK

                def gip_sink_key(this: int, ts: int, key_code: int, is_pressed: int) -> int:
                    return self._S_OK

                def gip_sink_msg(
                    this: int,
                    ts: int,
                    msg_class: int,
                    msg_id: int,
                    seq_id: int,
                    buf_size: int,
                    buf_ptr: Any,
                ) -> int:
                    return self._S_OK

                def dispatch_gip_switch(gip_ptr: int) -> None:
                    self._init_thread_winrt()
                    try:
                        # Retry SendMessage(Command=0, 0x1B, 0102030409) until GIP detaches or HID appears.
                        retry_delays = (0.35, 0.70, 1.00, 1.00, 1.00)
                        for attempt, delay in enumerate(retry_delays, start=1):
                            if self._gip_removed_event.wait(timeout=delay):
                                break
                            if self._has_hid_target():
                                break
                            _send_once(gip_ptr, f"retry={attempt}")
                    except Exception as exc:
                        self._last_error = f"dispatch_gip_switch: {exc}"
                        self._log(self._last_error)
                    finally:
                        try:
                            gip_vtbl = ctypes.cast(
                                ctypes.cast(gip_ptr, POINTER(c_void_p))[0],
                                POINTER(c_void_p),
                            )
                            fn_release_t(gip_vtbl[2])(gip_ptr)
                        except Exception:
                            pass

                    # Wait briefly for USB Composite HID 0xFF13 re-enumeration, then wake poller.
                    deadline = time.time() + 3.5
                    found_hid = False
                    while time.time() < deadline:
                        if self._has_hid_target():
                            found_hid = True
                            break
                        time.sleep(0.25)

                    self._log(f"Post-unlock HID 0xFF13 detected={found_hid}")
                    for cb in list(self._on_reconnected_callbacks):
                        try:
                            cb()
                        except Exception:
                            pass

                def on_create_controller(
                    this: int, provider_ptr: int, out_ctrl: Any
                ) -> int:
                    out_ctrl[0] = ctypes.addressof(ctrl_obj)
                    if not provider_ptr:
                        return self._S_OK
                    try:
                        prov_vtbl = ctypes.cast(
                            ctypes.cast(provider_ptr, POINTER(c_void_p))[0],
                            POINTER(c_void_p),
                        )
                        qi_fn = fn_qi_t(prov_vtbl[0])

                        vid_val = 0
                        pid_val = 0
                        conn_val = 0
                        base_prov = c_void_p(0)
                        if (
                            qi_fn(
                                provider_ptr,
                                byref(self._IID_IGameControllerProvider),
                                byref(base_prov),
                            )
                            == self._S_OK
                            and base_prov.value
                        ):
                            bp_vtbl = ctypes.cast(
                                ctypes.cast(base_prov.value, POINTER(c_void_p))[0],
                                POINTER(c_void_p),
                            )
                            vid = c_uint16(0)
                            pid = c_uint16(0)
                            conn = c_uint8(0)
                            hr_vid = fn_get_u16_t(bp_vtbl[8])(base_prov.value, byref(vid))
                            fn_get_u16_t(bp_vtbl[7])(base_prov.value, byref(pid))
                            fn_get_u8_t(bp_vtbl[10])(base_prov.value, byref(conn))
                            fn_release_t(bp_vtbl[2])(base_prov.value)
                            vid_val = vid.value
                            pid_val = pid.value
                            conn_val = conn.value
                            if hr_vid == self._S_OK and vid_val not in (0, VENDOR_ID):
                                self._log(
                                    f"Skipping non-Turtle Beach GIP provider VID=0x{vid_val:04X}"
                                )
                                return self._S_OK

                        self._log(
                            f"CreateGameController fired for GIP VID=0x{vid_val:04X} "
                            f"PID=0x{pid_val:04X} IsConnected={conn_val}"
                        )

                        gip_prov = c_void_p(0)
                        hr_gip = qi_fn(
                            provider_ptr,
                            byref(self._IID_IGipGameControllerProvider),
                            byref(gip_prov),
                        )
                        if hr_gip == self._S_OK and gip_prov.value:
                            self._controller_seen_event.set()
                            self._gip_removed_event.clear()
                            self._unlock_sent_event.clear()

                            # Keep a live AddRef'd handle on self._active_gip_ptr until Removed.
                            _release_active_gip()
                            gvt = ctypes.cast(
                                ctypes.cast(gip_prov.value, POINTER(c_void_p))[0],
                                POINTER(c_void_p),
                            )
                            fn_addref_t(gvt[1])(gip_prov.value)
                            with self._prov_lock:
                                self._active_gip_ptr = gip_prov.value

                            # Send synchronously inside CreateGameController just like EliteUSB.dll,
                            # unless HID 0xFF13 is already active.
                            if not self._has_hid_target():
                                _send_once(gip_prov.value, "sync_create")

                            threading.Thread(
                                target=dispatch_gip_switch,
                                args=(gip_prov.value,),
                                name="TAH-GipUnlock",
                                daemon=True,
                            ).start()
                        else:
                            self._log(
                                f"QI(IGipGameControllerProvider) failed HR=0x{hr_gip & 0xFFFFFFFF:08X}"
                            )
                    except Exception as exc:
                        self._last_error = f"on_create_controller: {exc}"
                        self._log(self._last_error)
                    return self._S_OK

                def on_controller_added(this: int, ctrl_ptr: int) -> int:
                    self._log("Factory.OnGameControllerAdded")
                    with self._prov_lock:
                        ptr = self._active_gip_ptr
                    if ptr and not self._gip_removed_event.is_set() and not self._has_hid_target():
                        try:
                            _send_once(ptr, "on_added")
                        except Exception:
                            pass
                    return self._S_OK

                def on_controller_removed(this: int, ctrl_ptr: int) -> int:
                    self._log("Factory.OnGameControllerRemoved (GIP detached)")
                    self._gip_removed_event.set()
                    _release_active_gip()
                    return self._S_OK

                def on_raw_added(this: int, sender: int, raw_ctrl: int) -> int:
                    self._log("RawGameControllerAdded event fired")
                    return self._S_OK

                def on_raw_removed(this: int, sender: int, raw_ctrl: int) -> int:
                    self._log("RawGameControllerRemoved event fired")
                    self._gip_removed_event.set()
                    _release_active_gip()
                    return self._S_OK

                ctrl_methods = [
                    fn_qi_t(ctrl_qi),
                    fn_addref_t(addref_immortal),
                    fn_release_t(release_immortal),
                    fn_getiids_t(getiids_empty),
                    fn_getrcn_t(getrcn_ctrl),
                    fn_gettrust_t(gettrust_base),
                    fn_stub2_t(stub_event_add),
                    fn_stub1_t(stub_noop1),
                    fn_stub2_t(stub_event_add),
                    fn_stub1_t(stub_noop1),
                    fn_stub2_t(stub_event_add),
                    fn_stub1_t(stub_noop1),
                    fn_stub1_t(stub_out_null),
                    fn_stub1_t(stub_out_null),
                    fn_stub1_t(stub_out_null),
                ]
                ctrl_vtbl = (c_void_p * len(ctrl_methods))(
                    *(ctypes.cast(fn, c_void_p) for fn in ctrl_methods)
                )
                ctrl_obj.lpVtbl = ctypes.cast(ctrl_vtbl, c_void_p)

                agg_methods = [
                    fn_qi_t(ctrl_qi),
                    fn_addref_t(addref_immortal),
                    fn_release_t(release_immortal),
                    fn_getiids_t(getiids_empty),
                    fn_getrcn_t(getrcn_ctrl),
                    fn_gettrust_t(gettrust_base),
                    fn_stub1_t(agg_set_outer),
                ]
                agg_vtbl = (c_void_p * len(agg_methods))(
                    *(ctypes.cast(fn, c_void_p) for fn in agg_methods)
                )
                agg_obj.lpVtbl = ctypes.cast(agg_vtbl, c_void_p)

                sink_methods = [
                    fn_qi_t(ctrl_qi),
                    fn_addref_t(addref_immortal),
                    fn_release_t(release_immortal),
                    fn_getiids_t(getiids_empty),
                    fn_getrcn_t(getrcn_ctrl),
                    fn_gettrust_t(gettrust_base),
                    fn_sink_t(sink_resumed),
                    fn_sink_t(sink_suspended),
                ]
                sink_vtbl = (c_void_p * len(sink_methods))(
                    *(ctypes.cast(fn, c_void_p) for fn in sink_methods)
                )
                sink_obj.lpVtbl = ctypes.cast(sink_vtbl, c_void_p)

                gip_sink_methods = [
                    fn_qi_t(ctrl_qi),
                    fn_addref_t(addref_immortal),
                    fn_release_t(release_immortal),
                    fn_getiids_t(getiids_empty),
                    fn_getrcn_t(getrcn_ctrl),
                    fn_gettrust_t(gettrust_base),
                    fn_gip_key_t(gip_sink_key),
                    fn_gip_msg_t(gip_sink_msg),
                ]
                gip_sink_vtbl = (c_void_p * len(gip_sink_methods))(
                    *(ctypes.cast(fn, c_void_p) for fn in gip_sink_methods)
                )
                gip_sink_obj.lpVtbl = ctypes.cast(gip_sink_vtbl, c_void_p)

                fac_methods = [
                    fn_qi_t(fac_qi),
                    fn_addref_t(addref_immortal),
                    fn_release_t(release_immortal),
                    fn_getiids_t(getiids_empty),
                    fn_getrcn_t(getrcn_fac),
                    fn_gettrust_t(gettrust_base),
                    fn_create_ctrl_t(on_create_controller),
                    fn_on_ctrl_t(on_controller_added),
                    fn_on_ctrl_t(on_controller_removed),
                ]
                fac_vtbl = (c_void_p * len(fac_methods))(
                    *(ctypes.cast(fn, c_void_p) for fn in fac_methods)
                )
                factory_obj.lpVtbl = ctypes.cast(fac_vtbl, c_void_p)

                added_methods = [
                    fn_qi_t(make_eh_qi(added_handler_obj)),
                    fn_addref_t(addref_immortal),
                    fn_release_t(release_immortal),
                    fn_event_inv_t(on_raw_added),
                ]
                added_vtbl = (c_void_p * len(added_methods))(
                    *(ctypes.cast(fn, c_void_p) for fn in added_methods)
                )
                added_handler_obj.lpVtbl = ctypes.cast(added_vtbl, c_void_p)

                removed_methods = [
                    fn_qi_t(make_eh_qi(removed_handler_obj)),
                    fn_addref_t(addref_immortal),
                    fn_release_t(release_immortal),
                    fn_event_inv_t(on_raw_removed),
                ]
                removed_vtbl = (c_void_p * len(removed_methods))(
                    *(ctypes.cast(fn, c_void_p) for fn in removed_methods)
                )
                removed_handler_obj.lpVtbl = ctypes.cast(removed_vtbl, c_void_p)

                self._keepalive.extend(
                    ctrl_methods
                    + agg_methods
                    + sink_methods
                    + gip_sink_methods
                    + fac_methods
                    + added_methods
                    + removed_methods
                )
                self._keepalive.extend(
                    [
                        ctrl_vtbl,
                        agg_vtbl,
                        sink_vtbl,
                        gip_sink_vtbl,
                        fac_vtbl,
                        added_vtbl,
                        removed_vtbl,
                        ctrl_obj,
                        agg_obj,
                        sink_obj,
                        gip_sink_obj,
                        factory_obj,
                        added_handler_obj,
                        removed_handler_obj,
                    ]
                )

                def activate(runtime_class: str, iid: _GUID) -> int:
                    hs = c_void_p(0)
                    if (
                        combase.WindowsCreateString(
                            runtime_class, len(runtime_class), byref(hs)
                        )
                        != self._S_OK
                    ):
                        return 0
                    out_ptr = c_void_p(0)
                    try:
                        hr = combase.RoGetActivationFactory(hs, byref(iid), byref(out_ptr))
                        if hr != self._S_OK:
                            self._log(
                                f"RoGetActivationFactory({runtime_class}) failed HR=0x{hr & 0xFFFFFFFF:08X}"
                            )
                            return 0
                        return out_ptr.value or 0
                    finally:
                        combase.WindowsDeleteString(hs)

                mgr_ptr = activate(
                    "Windows.Gaming.Input.Custom.GameControllerFactoryManager",
                    self._IID_IGameControllerFactoryManagerStatics,
                )
                if not mgr_ptr:
                    self._last_error = "Failed to activate GameControllerFactoryManager"
                    return False

                mgr_vtbl = ctypes.cast(
                    ctypes.cast(mgr_ptr, POINTER(c_void_p))[0], POINTER(c_void_p)
                )
                # Slot 6: RegisterCustomFactoryForGipInterface
                fn_reg_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, c_void_p, _GUID)
                hr_reg = fn_reg_t(mgr_vtbl[6])(
                    mgr_ptr, ctypes.addressof(factory_obj), self._GUID_AIROHA_GIP
                )
                self._keepalive.append(mgr_ptr)
                self._log(
                    f"RegisterCustomFactoryForGipInterface(C91E76C0-...) -> HR=0x{hr_reg & 0xFFFFFFFF:08X}"
                )

                self._raw_statics_ptr = activate(
                    "Windows.Gaming.Input.RawGameController",
                    self._IID_IRawGameControllerStatics,
                )
                if self._raw_statics_ptr:
                    self._keepalive.append(self._raw_statics_ptr)
                    raw_vtbl = ctypes.cast(
                        ctypes.cast(self._raw_statics_ptr, POINTER(c_void_p))[0],
                        POINTER(c_void_p),
                    )
                    fn_add_evt_t = ctypes.WINFUNCTYPE(
                        c_int32, c_void_p, c_void_p, POINTER(c_int64)
                    )
                    tok_add = c_int64(0)
                    tok_rem = c_int64(0)
                    # Slot 6: add_RawGameControllerAdded, Slot 8: add_RawGameControllerRemoved
                    hr_a = fn_add_evt_t(raw_vtbl[6])(
                        self._raw_statics_ptr,
                        ctypes.addressof(added_handler_obj),
                        byref(tok_add),
                    )
                    hr_r = fn_add_evt_t(raw_vtbl[8])(
                        self._raw_statics_ptr,
                        ctypes.addressof(removed_handler_obj),
                        byref(tok_rem),
                    )
                    self._raw_events_subscribed = (hr_a == self._S_OK) and (hr_r == self._S_OK)
                    self._log(
                        f"RawGameController events -> added=0x{hr_a & 0xFFFFFFFF:08X}, "
                        f"removed=0x{hr_r & 0xFFFFFFFF:08X}"
                    )

                self._registered = hr_reg == self._S_OK
                return self._registered
            except Exception as exc:
                self._last_error = f"ensure_registered: {exc}"
                self._log(self._last_error)
                return False

    def poke_and_wait_for_hid(self, wait_sec: float = 4.0) -> bool:
        """Trigger GIP device scan and wait for 10F5:004C to re-enumerate with HID 0xFF13."""
        if not self.ensure_registered():
            return False

        self._init_thread_winrt()
        try:
            if self._raw_statics_ptr:
                raw_vtbl = ctypes.cast(
                    ctypes.cast(self._raw_statics_ptr, POINTER(c_void_p))[0],
                    POINTER(c_void_p),
                )
                fn_get_raw_t = ctypes.WINFUNCTYPE(c_int32, c_void_p, POINTER(c_void_p))
                fn_rel_t = ctypes.WINFUNCTYPE(c_ulong, c_void_p)
                vec = c_void_p(0)
                if fn_get_raw_t(raw_vtbl[10])(self._raw_statics_ptr, byref(vec)) == self._S_OK:
                    if vec.value:
                        vec_vtbl = ctypes.cast(
                            ctypes.cast(vec.value, POINTER(c_void_p))[0],
                            POINTER(c_void_p),
                        )
                        fn_rel_t(vec_vtbl[2])(vec.value)
        except Exception as exc:
            self._last_error = f"poke_and_wait_for_hid: {exc}"
            self._log(self._last_error)

        # If an active GIP provider is still bound (e.g. during periodic 5s poll or manual Refresh),
        # re-send the switch command directly.
        with self._prov_lock:
            active_ptr = self._active_gip_ptr
        if active_ptr and not self._gip_removed_event.is_set() and not self._has_hid_target():
            try:
                gip_vtbl = ctypes.cast(
                    ctypes.cast(active_ptr, POINTER(c_void_p))[0], POINTER(c_void_p)
                )
                fn_send_gip_t = ctypes.WINFUNCTYPE(
                    c_int32, c_void_p, c_int32, c_uint8, c_uint32, POINTER(c_uint8)
                )
                hr_p = fn_send_gip_t(gip_vtbl[6])(
                    active_ptr,
                    self._GIP_CLASS_COMMAND,
                    self._GIP_MSG_ID_SWITCH_HID,
                    len(self._GIP_SWITCH_PAYLOAD),
                    self._GIP_SWITCH_PAYLOAD,
                )
                self._log(
                    f"SendMessage(poke_retry, class=0, id=0x1B, 0102030409) "
                    f"-> HR=0x{hr_p & 0xFFFFFFFF:08X}"
                )
                if hr_p != self._S_OK:
                    # Drop stale GIP provider handle (e.g. 0x80070006 E_HANDLE after detach).
                    with self._prov_lock:
                        if self._active_gip_ptr == active_ptr:
                            self._active_gip_ptr = 0
                    try:
                        fn_rel_t = ctypes.WINFUNCTYPE(c_ulong, c_void_p)
                        fn_rel_t(gip_vtbl[2])(active_ptr)
                    except Exception:
                        pass
            except Exception as exc:
                self._log(f"poke_retry SendMessage failed: {exc}")

        gip_present = is_xbox_gip_dongle_present()
        if not gip_present and not self._controller_seen_event.is_set():
            return False

        self._log(
            f"Waiting up to {wait_sec:.1f}s for 10F5:004C Xbox GIP -> HID 0xFF13 switch "
            f"(gip_present={gip_present}, seen={self._controller_seen_event.is_set()})"
        )
        deadline = time.time() + wait_sec
        while time.time() < deadline:
            if self._has_hid_target():
                self._log("HID 0xFF13 interface appeared!")
                return True
            time.sleep(0.25)
        return False


def extract_race_buffer(report: bytes) -> bytes:
    """Extract the RACE payload slice from a 62-byte HID Input Report 0x07."""
    if not report or len(report) < 4:
        return b""
    if report[0] != INPUT_REPORT_ID:
        return b""
    race_len = report[1]
    if race_len <= 0:
        return b""
    end_idx = min(3 + race_len, len(report))
    return report[3:end_idx]


def find_race_frames(race: bytes, expected_cmd: Optional[bytes] = None) -> list[bytes]:
    """Scan a RACE buffer for valid response frames starting with 05 5D or 05 5B."""
    frames: list[bytes] = []
    length = len(race)
    idx = 0
    while idx + 6 <= length:
        if race[idx] == 0x05 and race[idx + 1] in (0x5D, 0x5B, 0x5C):
            frame_type = race[idx + 1]
            payload_len = race[idx + 2] | (race[idx + 3] << 8)
            if payload_len >= 2:
                frame_end = min(idx + 4 + payload_len, length)
                if frame_type in (0x5D, 0x5B):
                    frame = race[idx:frame_end]
                    if len(frame) >= 6 and (expected_cmd is None or frame[4:6] == expected_cmd):
                        frames.append(frame)
                if idx + 4 + payload_len <= length:
                    idx += 4 + payload_len
                    continue
        idx += 1
    return frames


def parse_battery_response(race: bytes) -> Optional[int]:
    """Parse battery charge percentage (0..100) from RACE 0x0CD6 response."""
    frames = find_race_frames(race, CMD_ID_BATTERY)
    for frame in frames:
        if len(frame) >= 9 and frame[:8] == b"\x05\x5D\x05\x00\xD6\x0C\x00\x00":
            level = frame[8]
            if 0 <= level <= 100:
                return level
    for frame in frames:
        if frame[1] == 0x5D and len(frame) >= 9 and frame[6] == 0x00:
            level = frame[8]
            if 0 <= level <= 100:
                return level
    return None


def parse_firmware_response(race: bytes) -> Optional[str]:
    """Parse UTF-8 firmware version string from RACE 0x1C07 response."""
    frames = find_race_frames(race, CMD_ID_FIRMWARE)
    ordered = sorted(frames, key=lambda f: 0 if f[1] == 0x5D else 1)
    for frame in ordered:
        if len(frame) <= 6:
            continue
        raw = frame[6:]
        trimmed = raw.lstrip(b"\x00").rstrip(b"\x00")
        if not trimmed:
            continue
        if len(trimmed) > 1 and trimmed[0] == len(trimmed) - 1:
            first_char = chr(trimmed[0])
            if trimmed[0] < 0x20 or first_char not in "0123456789vV":
                trimmed = trimmed[1:]
        cleaned_bytes = bytes(b for b in trimmed if 0x20 <= b < 0x7F or b >= 0x80)
        text = cleaned_bytes.decode("utf-8", errors="ignore").strip()
        if text:
            return text
    return None


def parse_audio_param_response(
    race: bytes,
    subkey: bytes,
    min_val: int,
    max_val: int,
) -> Optional[int]:
    """Parse byte [9] inside the matching RACE 0x0901 response frame."""
    frames = find_race_frames(race, CMD_ID_AUDIO_GET)
    ordered = sorted(frames, key=lambda f: 0 if f[1] == 0x5D else 1)
    for frame in ordered:
        if len(frame) >= 10 and subkey in frame[6:9]:
            value = frame[9]
            if min_val <= value <= max_val:
                return value
    return None


class TurtleHidClient:
    """Thread-safe controller for Turtle Beach Stealth 600 Gen 2 USB over Airoha RACE."""

    def __init__(self, on_gip_reconnected: Optional[Callable[[], None]] = None) -> None:
        self._lock = threading.Lock()
        self._state_lock = threading.Lock()
        self._write_seq = 0
        self._cached_headset_fw: Optional[str] = None
        self._cached_dongle_fw: Optional[str] = None
        self._cached_pid: Optional[int] = None
        self._last_state = HeadsetState(updated_at=self._now_str())
        self._gip_unlocker = AirohaGipUnlocker.instance()
        if on_gip_reconnected is not None:
            self._gip_unlocker.add_reconnect_callback(on_gip_reconnected)

    @staticmethod
    def _now_str() -> str:
        return datetime.now().strftime("%H:%M:%S")

    def reset_connection(self) -> None:
        """Drop all cached device/firmware metadata so the next operation re-enumerates fresh."""
        self._cached_pid = None
        self._cached_dongle_fw = None
        self._cached_headset_fw = None

    @staticmethod
    def _validate_race_safety(race_bytes: bytes) -> None:
        if len(race_bytes) < 6:
            raise ValueError("RACE payload must be at least 6 bytes long.")
        if len(race_bytes) > REPORT_SIZE - 3:
            raise ValueError("RACE payload exceeds 62-byte HID report capacity.")
        cmd_id = race_bytes[4] | (race_bytes[5] << 8)
        if cmd_id in FORBIDDEN_RACE_COMMAND_IDS:
            raise RuntimeError(f"Blocked forbidden RACE command 0x{cmd_id:04X}.")

    @classmethod
    def build_output_report(cls, recipient: int, race_bytes: bytes) -> bytes:
        """Construct an exact 62-byte Output Report 0x06 wrapping a RACE payload."""
        cls._validate_race_safety(race_bytes)
        header = bytes([OUTPUT_REPORT_ID, len(race_bytes), recipient & 0xFF])
        padding_len = REPORT_SIZE - len(header) - len(race_bytes)
        report = header + race_bytes + bytes(padding_len)
        if len(report) != REPORT_SIZE:
            raise ValueError(f"Invalid output report size: {len(report)} != {REPORT_SIZE}")
        return report

    @staticmethod
    def _is_path_openable(path: bytes | str) -> bool:
        """Verify that a candidate HID interface path can actually be opened right now."""
        probe = hid.device()
        try:
            probe.open_path(path)
            return True
        except Exception:
            return False
        finally:
            try:
                probe.close()
            except Exception:
                pass

    def detect_device(self) -> Optional[DetectedDevice]:
        """Run a fresh hid.enumerate(0x10F5, 0) scan and return a live openable 0xFF13 interface."""
        try:
            entries = hid.enumerate(VENDOR_ID, 0)
            if not entries:
                entries = [
                    d for d in hid.enumerate() if d.get("vendor_id") == VENDOR_ID
                ]
        except Exception:
            self.reset_connection()
            return None

        # Group all candidate paths by PID, preferring usage == 0x0001 first.
        candidates_by_pid: dict[int, list[tuple[int, bytes | str]]] = {}
        for info in entries:
            pid = info.get("product_id")
            usage_page = info.get("usage_page")
            usage = info.get("usage", 0)
            path = info.get("path")
            if pid in PROFILES_BY_PID and usage_page == USAGE_PAGE and path:
                priority = 0 if usage == USAGE else 1
                candidates_by_pid.setdefault(pid, []).append((priority, path))

        for profile in SUPPORTED_PROFILES:
            raw_candidates = candidates_by_pid.get(profile.pid)
            if not raw_candidates:
                continue
            ordered_paths = [p for _, p in sorted(raw_candidates, key=lambda item: item[0])]
            for candidate_path in ordered_paths:
                if self._is_path_openable(candidate_path):
                    return DetectedDevice(path=candidate_path, profile=profile)

        return None

    def transact_raw(
        self,
        recipient: int,
        race_bytes: bytes,
        expect_data_frame: bool = True,
        device: Optional[DetectedDevice] = None,
    ) -> tuple[Optional[bytes], Optional[bytes]]:
        """Execute a single thread-safe HID write + get_input_report transaction.

        Opens the HID device solely for this transaction and guarantees closure.
        On any failure, resets cached state and attempts one fresh re-enumeration.
        """
        out_report = self.build_output_report(recipient, race_bytes)

        with self._lock:
            for attempt in range(2):
                target = (device if (attempt == 0 and device is not None) else self.detect_device())
                if target is None:
                    self.reset_connection()
                    return None, None

                dev = hid.device()
                try:
                    dev.open_path(target.path)
                    written = dev.write(out_report)
                    if written < 0:
                        self.reset_connection()
                        device = None
                        continue

                    time.sleep(READ_DELAY_SEC)
                    raw_in = dev.get_input_report(INPUT_REPORT_ID, REPORT_SIZE)
                    if not raw_in:
                        return None, None

                    report = bytes(raw_in)
                    race = extract_race_buffer(report)

                    if (
                        expect_data_frame
                        and race
                        and not any(f[1] == 0x5D for f in find_race_frames(race))
                        and any(f[1] == 0x5B for f in find_race_frames(race))
                    ):
                        time.sleep(FOLLOWUP_DELAY_SEC)
                        followup_in = dev.get_input_report(INPUT_REPORT_ID, REPORT_SIZE)
                        if followup_in:
                            followup_report = bytes(followup_in)
                            followup_race = extract_race_buffer(followup_report)
                            if followup_race:
                                report = followup_report
                                race = followup_race

                    return report, race
                except (OSError, IOError, ValueError):
                    self.reset_connection()
                    device = None
                    continue
                finally:
                    try:
                        dev.close()
                    except Exception:
                        pass

            return None, None

    def read_battery(self, device: Optional[DetectedDevice] = None) -> Optional[int]:
        """Read headset battery level (0..100%). Returns None when headset is offline."""
        target = device or self.detect_device()
        if target is None:
            return None
        _, race = self.transact_raw(
            recipient=target.profile.headset_recipient,
            race_bytes=RACE_READ_BATTERY,
            expect_data_frame=True,
            device=target,
        )
        if not race:
            return None
        return parse_battery_response(race)

    def read_firmware(
        self,
        recipient: int,
        device: Optional[DetectedDevice] = None,
    ) -> Optional[str]:
        """Read UTF-8 firmware version string for dongle (0x00) or headset (0x80 / 0x00)."""
        target = device or self.detect_device()
        if target is None:
            return None
        _, race = self.transact_raw(
            recipient=recipient,
            race_bytes=RACE_READ_FIRMWARE,
            expect_data_frame=True,
            device=target,
        )
        if not race:
            return None
        return parse_firmware_response(race)

    def read_mic_monitor(self, device: Optional[DetectedDevice] = None) -> Optional[int]:
        """Read Mic Monitor / Sidetone level (0..31)."""
        target = device or self.detect_device()
        if target is None:
            return None
        _, race = self.transact_raw(
            recipient=target.profile.headset_recipient,
            race_bytes=RACE_READ_MIC_MONITOR,
            expect_data_frame=False,
            device=target,
        )
        if not race:
            return None
        return parse_audio_param_response(race, SUBKEY_MIC_MONITOR, 0, 31)

    def read_tones(self, device: Optional[DetectedDevice] = None) -> Optional[int]:
        """Read Tones / Voice Prompts volume level (0..15)."""
        target = device or self.detect_device()
        if target is None:
            return None
        _, race = self.transact_raw(
            recipient=target.profile.headset_recipient,
            race_bytes=RACE_READ_TONES,
            expect_data_frame=False,
            device=target,
        )
        if not race:
            return None
        return parse_audio_param_response(race, SUBKEY_TONES, 0, 15)

    def read_eq_preset(self, device: Optional[DetectedDevice] = None) -> Optional[int]:
        """Read active EQ preset index (strictly 1..4)."""
        target = device or self.detect_device()
        if target is None:
            return None
        _, race = self.transact_raw(
            recipient=target.profile.headset_recipient,
            race_bytes=RACE_READ_EQ,
            expect_data_frame=False,
            device=target,
        )
        if not race:
            return None
        return parse_audio_param_response(race, SUBKEY_EQ, EQ_PRESET_MIN, EQ_PRESET_MAX)

    def set_mic_monitor(self, level: int) -> bool:
        """Set Mic Monitor / Sidetone level (0..31)."""
        clamped = max(0, min(31, int(level)))
        payload = bytes([0x05, 0x5A, 0x05, 0x00, 0x00, 0x09, 0x21, 0x00, clamped])
        ok = self._write_audio_param(payload)
        if ok:
            with self._state_lock:
                self._write_seq += 1
                self._last_state.mic_monitor = clamped
                self._last_state.updated_at = self._now_str()
        return ok

    def set_tones(self, level: int) -> bool:
        """Set Tones / Voice Prompts level (0..15)."""
        clamped = max(0, min(15, int(level)))
        payload = bytes([0x05, 0x5A, 0x05, 0x00, 0x00, 0x09, 0x20, 0x00, clamped])
        ok = self._write_audio_param(payload)
        if ok:
            with self._state_lock:
                self._write_seq += 1
                self._last_state.tones = clamped
                self._last_state.updated_at = self._now_str()
        return ok

    def set_eq_preset(self, preset: int) -> bool:
        """Set EQ preset index (strictly 1..4; index 0 is invalid and forbidden)."""
        idx = int(preset)
        if idx < EQ_PRESET_MIN or idx > EQ_PRESET_MAX:
            raise ValueError(
                f"Invalid EQ preset index {idx}: only {EQ_PRESET_MIN}..{EQ_PRESET_MAX} are allowed (0 is forbidden)."
            )
        payload = bytes([0x05, 0x5A, 0x05, 0x00, 0x00, 0x09, 0x00, 0x00, idx])
        ok = self._write_audio_param(payload)
        if ok:
            with self._state_lock:
                self._write_seq += 1
                self._last_state.eq_preset = idx
                self._last_state.updated_at = self._now_str()
        return ok

    def _write_audio_param(self, payload: bytes) -> bool:
        target = self.detect_device()
        if target is None:
            self.reset_connection()
            return False
        report, race = self.transact_raw(
            recipient=target.profile.headset_recipient,
            race_bytes=payload,
            expect_data_frame=False,
            device=target,
        )
        if report is None:
            self.reset_connection()
            return False
        if race:
            ack_frames = find_race_frames(race, CMD_ID_AUDIO_SET)
            if ack_frames:
                return True
        return True

    def get_cached_state(self) -> HeadsetState:
        """Return the latest cached state without hitting the USB HID bus."""
        with self._state_lock:
            return HeadsetState(**self._last_state.to_dict())

    def poll_state(self, force_full: bool = False) -> HeadsetState:
        """Poll current dongle and headset status safely with fresh HID enumeration."""
        if force_full:
            self.reset_connection()

        with self._state_lock:
            seq_before = self._write_seq
            prev_state = HeadsetState(**self._last_state.to_dict())

        # Ensure WinRT GIP listener is active so hot-plugged 10F5:004C Xbox dongles auto-switch to HID.
        self._gip_unlocker.ensure_registered()

        # Always run a fresh hid.enumerate(0x10F5, 0) scan without reusing stale paths.
        target = self.detect_device()
        if target is None:
            # Attempt automatic Xbox GIP -> USB Composite HID unlock if 10F5:004C is in GIP mode.
            if self._gip_unlocker.poke_and_wait_for_hid(wait_sec=3.5):
                target = self.detect_device()

        if target is None:
            self.reset_connection()
            gip_active = is_xbox_gip_dongle_present()
            new_state = HeadsetState(
                status="no_dongle",
                status_label="Донгл не знайдено",
                xbox_gip_mode=gip_active,
                updated_at=self._now_str(),
            )
            with self._state_lock:
                self._last_state = new_state
            return HeadsetState(**new_state.to_dict())

        profile = target.profile
        if self._cached_pid != profile.pid:
            self.reset_connection()
            self._cached_pid = profile.pid

        connection_mode = "dongle" if profile.has_dongle else "usb"
        dongle_fw: Optional[str] = None

        if profile.has_dongle:
            dongle_fw = self.read_firmware(recipient=0x00, device=target)
            if dongle_fw is None:
                # Re-enumerate fresh in case the dongle disconnected or re-enumerated mid-poll.
                target = self.detect_device()
                if target is None:
                    self.reset_connection()
                    new_state = HeadsetState(
                        status="no_dongle",
                        status_label="Донгл не знайдено",
                        xbox_gip_mode=is_xbox_gip_dongle_present(),
                        updated_at=self._now_str(),
                    )
                    with self._state_lock:
                        self._last_state = new_state
                    return HeadsetState(**new_state.to_dict())
                profile = target.profile
                dongle_fw = self._cached_dongle_fw
            else:
                self._cached_dongle_fw = dongle_fw

        battery = self.read_battery(device=target)
        if battery is None:
            self._cached_headset_fw = None
            # Verify dongle is still present after failed wireless battery read.
            if self.detect_device() is None:
                self.reset_connection()
                new_state = HeadsetState(
                    status="no_dongle",
                    status_label="Донгл не знайдено",
                    xbox_gip_mode=is_xbox_gip_dongle_present(),
                    updated_at=self._now_str(),
                )
                with self._state_lock:
                    self._last_state = new_state
                return HeadsetState(**new_state.to_dict())

            new_state = HeadsetState(
                status="offline",
                status_label="Offline",
                pid=profile.pid,
                pid_hex=f"0x{profile.pid:04X}",
                device_name=profile.name,
                connection_mode=connection_mode,
                dongle_fw=dongle_fw,
                headset_fw=None,
                updated_at=self._now_str(),
            )
            with self._state_lock:
                self._last_state = new_state
            return HeadsetState(**new_state.to_dict())

        need_full = (
            force_full
            or prev_state.status != "online"
            or self._cached_headset_fw is None
        )

        if need_full or self._cached_headset_fw is None:
            fw = self.read_firmware(recipient=profile.headset_recipient, device=target)
            if fw:
                self._cached_headset_fw = fw

        mic_monitor = self.read_mic_monitor(device=target)
        tones = self.read_tones(device=target)
        eq_preset = self.read_eq_preset(device=target)

        with self._state_lock:
            user_wrote_during_poll = self._write_seq != seq_before
            current = self._last_state

            final_mic = (
                current.mic_monitor
                if user_wrote_during_poll and current.mic_monitor is not None
                else (mic_monitor if mic_monitor is not None else prev_state.mic_monitor)
            )
            final_tones = (
                current.tones
                if user_wrote_during_poll and current.tones is not None
                else (tones if tones is not None else prev_state.tones)
            )
            final_eq = (
                current.eq_preset
                if user_wrote_during_poll and current.eq_preset is not None
                else (eq_preset if eq_preset is not None else prev_state.eq_preset)
            )

            new_state = HeadsetState(
                status="online",
                status_label="Online",
                pid=profile.pid,
                pid_hex=f"0x{profile.pid:04X}",
                device_name=profile.name,
                connection_mode=connection_mode,
                xbox_gip_mode=False,
                battery=battery,
                mic_monitor=final_mic,
                tones=final_tones,
                eq_preset=final_eq,
                dongle_fw=dongle_fw,
                headset_fw=self._cached_headset_fw,
                updated_at=self._now_str(),
            )
            self._last_state = new_state
            return HeadsetState(**new_state.to_dict())
