"""Background Shared-Mode WinMM microphone clipping detector for Turtle Beach Stealth 600."""

from __future__ import annotations

import array
import ctypes
from ctypes import wintypes
import math
import sys
import threading
import time
from typing import Any, Callable, Optional, Sequence

# DSP clipping detection thresholds
CLIP_SAMPLE_THRESHOLD = 31100        # >= ~0.95 of full-scale int16 (32767)
RMS_THRESHOLD_DBFS = -12.0           # Sustained loud audio floor (dBFS)
CLIP_RATIO_THRESHOLD = 0.01          # > 1.0% of samples at or above clip threshold
CLIP_DURATION_SEC = 1.6              # Continuous clipping duration required (1.5-2.0 s)
ALERT_COOLDOWN_SEC = 45.0            # Minimum cooldown between alerts (30-60 s)

# Capture parameters
SAMPLE_RATES: tuple[int, ...] = (48000, 16000)
CHUNK_DURATION_MS = 100
BUFFER_COUNT = 4
STALL_TIMEOUT_SEC = 2.5
RECONNECT_WAIT_SEC = 4.0

# WinMM constants
WAVE_FORMAT_PCM = 1
CALLBACK_EVENT = 0x00050000
WHDR_DONE = 0x00000001
WHDR_PREPARED = 0x00000002
MMSYSERR_NOERROR = 0
DRV_QUERYDEVICEINTERFACE = 0x080C
DRV_QUERYDEVICEINTERFACESIZE = 0x080D
WAIT_OBJECT_0 = 0x00000000

HEADSET_NAME_KEYWORDS: tuple[str, ...] = ("stealth 600", "turtle beach")
HEADSET_INTERFACE_KEYWORD = "vid_10f5"

CLIPPING_ALERT_TITLE = "Виявлено кліпінг мікрофона"
CLIPPING_ALERT_MESSAGE = (
    "Мікрофон гарнітури перевантажений (кліпінг). "
    "Рекомендовано перезапустити USB-донгл у Turtle Audio Hub."
)


class WAVEFORMATEX(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("wFormatTag", wintypes.WORD),
        ("nChannels", wintypes.WORD),
        ("nSamplesPerSec", wintypes.DWORD),
        ("nAvgBytesPerSec", wintypes.DWORD),
        ("nBlockAlign", wintypes.WORD),
        ("wBitsPerSample", wintypes.WORD),
        ("cbSize", wintypes.WORD),
    ]


class WAVEINCAPSW(ctypes.Structure):
    _fields_ = [
        ("wMid", wintypes.WORD),
        ("wPid", wintypes.WORD),
        ("vDriverVersion", wintypes.UINT),
        ("szPname", ctypes.c_wchar * 32),
        ("dwFormats", wintypes.DWORD),
        ("wChannels", wintypes.WORD),
        ("wReserved1", wintypes.WORD),
    ]


class WAVEHDR(ctypes.Structure):
    _fields_ = [
        ("lpData", ctypes.c_void_p),
        ("dwBufferLength", wintypes.DWORD),
        ("dwBytesRecorded", wintypes.DWORD),
        ("dwUser", ctypes.c_size_t),
        ("dwFlags", wintypes.DWORD),
        ("dwLoops", wintypes.DWORD),
        ("lpNext", ctypes.c_void_p),
        ("reserved", ctypes.c_size_t),
    ]


def analyze_pcm16_samples(samples: Sequence[int]) -> tuple[float, float, bool]:
    """Compute (rms_dbfs, clip_ratio, is_clipping) for signed 16-bit PCM samples."""
    count = len(samples)
    if count == 0:
        return (-120.0, 0.0, False)

    sum_sq = 0
    clipped = 0
    threshold = CLIP_SAMPLE_THRESHOLD
    neg_threshold = -CLIP_SAMPLE_THRESHOLD

    for s in samples:
        sum_sq += s * s
        if s >= threshold or s <= neg_threshold:
            clipped += 1

    rms = math.sqrt(sum_sq / count)
    if rms <= 0.0:
        rms_dbfs = -120.0
    else:
        rms_dbfs = 20.0 * math.log10(rms / 32768.0)

    clip_ratio = clipped / count
    is_clipping = (rms_dbfs > RMS_THRESHOLD_DBFS) and (clip_ratio > CLIP_RATIO_THRESHOLD)
    return (rms_dbfs, clip_ratio, is_clipping)


def analyze_pcm16_bytes(raw_bytes: bytes) -> tuple[float, float, bool]:
    """Decode little-endian int16 PCM buffer and return (rms_dbfs, clip_ratio, is_clipping)."""
    usable_len = len(raw_bytes) - (len(raw_bytes) % 2)
    if usable_len <= 0:
        return (-120.0, 0.0, False)

    samples = array.array("h")
    samples.frombytes(raw_bytes[:usable_len])
    if sys.byteorder != "little":
        samples.byteswap()
    return analyze_pcm16_samples(samples)


class ClippingTracker:
    """Tracks continuous clipping duration and enforces notification cooldown."""

    def __init__(
        self,
        required_duration_sec: float = CLIP_DURATION_SEC,
        cooldown_sec: float = ALERT_COOLDOWN_SEC,
    ) -> None:
        self.required_duration_sec = float(required_duration_sec)
        self.cooldown_sec = float(cooldown_sec)
        self._continuous_sec = 0.0
        self._last_alert_monotonic: Optional[float] = None

    def reset(self) -> None:
        """Reset continuous clipping accumulator (preserves alert cooldown)."""
        self._continuous_sec = 0.0

    def update(self, is_clipping: bool, chunk_duration_sec: float, now: Optional[float] = None) -> bool:
        """Feed one chunk verdict and return True when a new alert should fire."""
        ts = time.monotonic() if now is None else float(now)
        if not is_clipping:
            self._continuous_sec = 0.0
            return False

        self._continuous_sec += max(0.0, float(chunk_duration_sec))
        if self._continuous_sec < self.required_duration_sec:
            return False

        if self._last_alert_monotonic is not None:
            if (ts - self._last_alert_monotonic) < self.cooldown_sec:
                return False

        self._last_alert_monotonic = ts
        self._continuous_sec = 0.0
        return True


def is_headset_mic_match(device_name: str, device_interface: str = "") -> bool:
    """Return True if a WinMM input endpoint belongs to the Turtle Beach headset."""
    name_low = (device_name or "").lower()
    iface_low = (device_interface or "").lower()
    if any(keyword in name_low for keyword in HEADSET_NAME_KEYWORDS):
        return True
    if HEADSET_INTERFACE_KEYWORD in iface_low:
        return True
    return False


def _configure_winmm_bindings() -> tuple[Any, Any]:
    """Load and configure ctypes signatures for winmm.dll and kernel32.dll."""
    winmm = ctypes.WinDLL("winmm")
    kernel32 = ctypes.WinDLL("kernel32")

    winmm.waveInGetNumDevs.argtypes = []
    winmm.waveInGetNumDevs.restype = wintypes.UINT

    winmm.waveInGetDevCapsW.argtypes = [ctypes.c_size_t, ctypes.POINTER(WAVEINCAPSW), wintypes.UINT]
    winmm.waveInGetDevCapsW.restype = wintypes.UINT

    winmm.waveInMessage.argtypes = [ctypes.c_void_p, wintypes.UINT, ctypes.c_size_t, ctypes.c_size_t]
    winmm.waveInMessage.restype = wintypes.UINT

    winmm.waveInOpen.argtypes = [
        ctypes.POINTER(ctypes.c_void_p),
        wintypes.UINT,
        ctypes.POINTER(WAVEFORMATEX),
        ctypes.c_size_t,
        ctypes.c_size_t,
        wintypes.DWORD,
    ]
    winmm.waveInOpen.restype = wintypes.UINT

    winmm.waveInPrepareHeader.argtypes = [ctypes.c_void_p, ctypes.POINTER(WAVEHDR), wintypes.UINT]
    winmm.waveInPrepareHeader.restype = wintypes.UINT

    winmm.waveInUnprepareHeader.argtypes = [ctypes.c_void_p, ctypes.POINTER(WAVEHDR), wintypes.UINT]
    winmm.waveInUnprepareHeader.restype = wintypes.UINT

    winmm.waveInAddBuffer.argtypes = [ctypes.c_void_p, ctypes.POINTER(WAVEHDR), wintypes.UINT]
    winmm.waveInAddBuffer.restype = wintypes.UINT

    winmm.waveInStart.argtypes = [ctypes.c_void_p]
    winmm.waveInStart.restype = wintypes.UINT

    winmm.waveInStop.argtypes = [ctypes.c_void_p]
    winmm.waveInStop.restype = wintypes.UINT

    winmm.waveInReset.argtypes = [ctypes.c_void_p]
    winmm.waveInReset.restype = wintypes.UINT

    winmm.waveInClose.argtypes = [ctypes.c_void_p]
    winmm.waveInClose.restype = wintypes.UINT

    kernel32.CreateEventW.argtypes = [
        ctypes.c_void_p,
        wintypes.BOOL,
        wintypes.BOOL,
        wintypes.LPCWSTR,
    ]
    kernel32.CreateEventW.restype = ctypes.c_void_p

    kernel32.WaitForSingleObject.argtypes = [ctypes.c_void_p, wintypes.DWORD]
    kernel32.WaitForSingleObject.restype = wintypes.DWORD

    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    kernel32.CloseHandle.restype = wintypes.BOOL

    return winmm, kernel32


def find_headset_mic_device() -> Optional[tuple[int, str]]:
    """Find the WinMM waveIn device ID for the Turtle Beach Stealth 600 microphone."""
    if sys.platform != "win32":
        return None
    try:
        winmm, _ = _configure_winmm_bindings()
        count = int(winmm.waveInGetNumDevs())
        for dev_id in range(count):
            caps = WAVEINCAPSW()
            if winmm.waveInGetDevCapsW(dev_id, ctypes.byref(caps), ctypes.sizeof(caps)) != MMSYSERR_NOERROR:
                continue

            iface_str = ""
            iface_size = wintypes.DWORD(0)
            if (
                winmm.waveInMessage(
                    ctypes.c_void_p(dev_id),
                    DRV_QUERYDEVICEINTERFACESIZE,
                    ctypes.addressof(iface_size),
                    0,
                )
                == MMSYSERR_NOERROR
                and iface_size.value > 2
            ):
                char_count = (iface_size.value // 2) + 2
                iface_buf = ctypes.create_unicode_buffer(char_count)
                if (
                    winmm.waveInMessage(
                        ctypes.c_void_p(dev_id),
                        DRV_QUERYDEVICEINTERFACE,
                        ctypes.addressof(iface_buf),
                        iface_size.value,
                    )
                    == MMSYSERR_NOERROR
                ):
                    iface_str = iface_buf.value

            if is_headset_mic_match(caps.szPname, iface_str):
                return (dev_id, caps.szPname)
    except Exception:
        return None
    return None


class MicClippingMonitor:
    """Resilient background WinMM Shared-Mode monitor with offline pause and auto-reconnect."""

    def __init__(
        self,
        enabled: bool = False,
        on_clipping: Optional[Callable[[dict[str, Any]], None]] = None,
        on_state_change: Optional[Callable[[dict[str, Any]], None]] = None,
    ) -> None:
        self._lock = threading.Lock()
        self._stop_event = threading.Event()
        self._wake_event = threading.Event()
        self._thread: Optional[threading.Thread] = None

        self._enabled = bool(enabled)
        self._headset_online = False
        self._pause_until = 0.0

        self._on_clipping = on_clipping
        self._on_state_change = on_state_change
        self._tracker = ClippingTracker()

        self._state = "disabled" if not self._enabled else "paused_offline"
        self._device_name = ""
        self._sample_rate = 0
        self._last_clip_at = ""
        self._last_rms_dbfs = -120.0
        self._last_clip_ratio = 0.0

    def start(self) -> None:
        """Start the background monitor thread (idempotent)."""
        with self._lock:
            if self._thread is not None and self._thread.is_alive():
                return
            self._stop_event.clear()
            self._thread = threading.Thread(
                target=self._run_loop,
                name="TAH-MicClipMonitor",
                daemon=True,
            )
            self._thread.start()

    def stop(self) -> None:
        """Stop capturing and join the background thread cleanly."""
        self._stop_event.set()
        self._wake_event.set()
        thread = self._thread
        if thread is not None and thread.is_alive() and thread is not threading.current_thread():
            thread.join(timeout=3.0)

    def set_enabled(self, enabled: bool) -> dict[str, Any]:
        """Enable or disable background clipping detection."""
        with self._lock:
            self._enabled = bool(enabled)
            if not self._enabled:
                self._tracker.reset()
        self._wake_event.set()
        self._update_idle_state()
        return self.get_status()

    def set_headset_online(self, online: bool) -> None:
        """Synchronize capture activity with headset wireless Online/Offline status."""
        changed = False
        with self._lock:
            new_val = bool(online)
            if self._headset_online != new_val:
                self._headset_online = new_val
                changed = True
                if not new_val:
                    self._tracker.reset()
        if changed:
            self._wake_event.set()
            self._update_idle_state()

    def pause_for_reset(self, seconds: float = 5.0) -> None:
        """Temporarily release the microphone handle during a USB dongle reset."""
        with self._lock:
            self._pause_until = max(self._pause_until, time.monotonic() + max(0.5, float(seconds)))
            self._tracker.reset()
        self._wake_event.set()
        self._set_state("reconnecting")

    def get_status(self) -> dict[str, Any]:
        """Return JSON-serializable monitor status for the UI."""
        with self._lock:
            state = self._state
            labels = {
                "disabled": "Вимкнено",
                "paused_offline": "Пауза (гарнітура Offline)",
                "searching": "Пошук мікрофона…",
                "monitoring": "Активний",
                "reconnecting": "Перепідключення…",
            }
            return {
                "enabled": self._enabled,
                "state": state,
                "state_label": labels.get(state, state),
                "device_name": self._device_name,
                "sample_rate": self._sample_rate,
                "last_clip_at": self._last_clip_at,
                "last_rms_dbfs": round(self._last_rms_dbfs, 1),
                "last_clip_ratio_pct": round(self._last_clip_ratio * 100.0, 2),
            }

    def _should_capture(self) -> bool:
        with self._lock:
            if not self._enabled or not self._headset_online:
                return False
            if time.monotonic() < self._pause_until:
                return False
            return True

    def _update_idle_state(self) -> None:
        with self._lock:
            if not self._enabled:
                target = "disabled"
            elif time.monotonic() < self._pause_until:
                target = "reconnecting"
            elif not self._headset_online:
                target = "paused_offline"
            else:
                return
        self._set_state(target)

    def _set_state(
        self,
        new_state: str,
        device_name: Optional[str] = None,
        sample_rate: Optional[int] = None,
    ) -> None:
        changed = False
        with self._lock:
            if self._state != new_state:
                self._state = new_state
                changed = True
            if device_name is not None and self._device_name != device_name:
                self._device_name = device_name
                changed = True
            if sample_rate is not None and self._sample_rate != sample_rate:
                self._sample_rate = sample_rate
                changed = True

        if changed and self._on_state_change is not None:
            try:
                self._on_state_change(self.get_status())
            except Exception:
                pass

    def _wait_interruptible(self, seconds: float) -> None:
        deadline = time.monotonic() + max(0.0, seconds)
        while not self._stop_event.is_set():
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return
            self._wake_event.wait(timeout=min(0.25, remaining))
            if self._wake_event.is_set():
                self._wake_event.clear()
                return

    def _run_loop(self) -> None:
        while not self._stop_event.is_set():
            with self._lock:
                enabled = self._enabled
                online = self._headset_online
                pause_remaining = self._pause_until - time.monotonic()

            if not enabled:
                self._set_state("disabled", device_name="", sample_rate=0)
                self._wake_event.wait(timeout=1.0)
                self._wake_event.clear()
                continue

            if pause_remaining > 0:
                self._set_state("reconnecting", sample_rate=0)
                self._wait_interruptible(pause_remaining)
                continue

            if not online:
                self._set_state("paused_offline", sample_rate=0)
                self._wake_event.wait(timeout=1.0)
                self._wake_event.clear()
                continue

            found = find_headset_mic_device()
            if found is None:
                self._set_state("searching", device_name="", sample_rate=0)
                self._wait_interruptible(RECONNECT_WAIT_SEC)
                continue

            dev_id, dev_name = found
            device_failed = self._capture_session(dev_id, dev_name)
            if device_failed and not self._stop_event.is_set() and self._should_capture():
                self._set_state("reconnecting", sample_rate=0)
                self._wait_interruptible(RECONNECT_WAIT_SEC)

    def _capture_session(self, dev_id: int, dev_name: str) -> bool:
        """Run one Shared-Mode waveIn capture session. Returns True on device error/disconnect."""
        if sys.platform != "win32":
            return True

        winmm, kernel32 = _configure_winmm_bindings()
        h_event = kernel32.CreateEventW(None, False, False, None)
        if not h_event:
            return True

        h_wave_in = ctypes.c_void_p(0)
        opened_rate = 0
        raw_buffers: list[ctypes.Array[ctypes.c_char]] = []
        headers: list[WAVEHDR] = []
        prepared_headers: list[WAVEHDR] = []
        device_failed = False

        try:
            for rate in SAMPLE_RATES:
                wfx = WAVEFORMATEX()
                wfx.wFormatTag = WAVE_FORMAT_PCM
                wfx.nChannels = 1
                wfx.nSamplesPerSec = rate
                wfx.wBitsPerSample = 16
                wfx.nBlockAlign = 2
                wfx.nAvgBytesPerSec = rate * 2
                wfx.cbSize = 0

                res = winmm.waveInOpen(
                    ctypes.byref(h_wave_in),
                    wintypes.UINT(dev_id),
                    ctypes.byref(wfx),
                    ctypes.c_size_t(h_event),
                    0,
                    CALLBACK_EVENT,
                )
                if res == MMSYSERR_NOERROR and h_wave_in.value:
                    opened_rate = rate
                    break

            if not h_wave_in.value or opened_rate == 0:
                return True

            samples_per_chunk = max(160, (opened_rate * CHUNK_DURATION_MS) // 1000)
            chunk_bytes = samples_per_chunk * 2
            chunk_sec = samples_per_chunk / float(opened_rate)

            for _ in range(BUFFER_COUNT):
                buf = ctypes.create_string_buffer(chunk_bytes)
                hdr = WAVEHDR()
                hdr.lpData = ctypes.addressof(buf)
                hdr.dwBufferLength = chunk_bytes
                hdr.dwBytesRecorded = 0
                hdr.dwFlags = 0

                if winmm.waveInPrepareHeader(h_wave_in, ctypes.byref(hdr), ctypes.sizeof(hdr)) != MMSYSERR_NOERROR:
                    return True
                raw_buffers.append(buf)
                headers.append(hdr)
                prepared_headers.append(hdr)

                if winmm.waveInAddBuffer(h_wave_in, ctypes.byref(hdr), ctypes.sizeof(hdr)) != MMSYSERR_NOERROR:
                    return True

            if winmm.waveInStart(h_wave_in) != MMSYSERR_NOERROR:
                return True

            self._tracker.reset()
            self._set_state("monitoring", device_name=dev_name, sample_rate=opened_rate)
            last_buffer_ts = time.monotonic()

            while not self._stop_event.is_set() and self._should_capture():
                wait_res = kernel32.WaitForSingleObject(h_event, 350)
                if self._stop_event.is_set() or not self._should_capture():
                    break

                processed_any = False
                if wait_res == WAIT_OBJECT_0:
                    for buf, hdr in zip(raw_buffers, headers):
                        if not (hdr.dwFlags & WHDR_DONE):
                            continue
                        processed_any = True
                        last_buffer_ts = time.monotonic()
                        recorded = min(int(hdr.dwBytesRecorded), len(buf))
                        if recorded >= 2:
                            rms_dbfs, clip_ratio, is_clipping = analyze_pcm16_bytes(buf.raw[:recorded])
                            with self._lock:
                                self._last_rms_dbfs = rms_dbfs
                                self._last_clip_ratio = clip_ratio

                            actual_sec = (recorded // 2) / float(opened_rate)
                            if self._tracker.update(is_clipping, actual_sec or chunk_sec):
                                self._fire_clipping_alert(rms_dbfs, clip_ratio)

                        if self._stop_event.is_set() or not self._should_capture():
                            break

                        hdr.dwBytesRecorded = 0
                        hdr.dwFlags &= ~WHDR_DONE
                        add_res = winmm.waveInAddBuffer(h_wave_in, ctypes.byref(hdr), ctypes.sizeof(hdr))
                        if add_res != MMSYSERR_NOERROR:
                            device_failed = True
                            break

                if device_failed:
                    break

                if not processed_any and (time.monotonic() - last_buffer_ts) >= STALL_TIMEOUT_SEC:
                    device_failed = True
                    break

            return device_failed
        except Exception:
            return True
        finally:
            if h_wave_in.value:
                try:
                    winmm.waveInStop(h_wave_in)
                except Exception:
                    pass
                try:
                    winmm.waveInReset(h_wave_in)
                except Exception:
                    pass
                for hdr in prepared_headers:
                    try:
                        winmm.waveInUnprepareHeader(h_wave_in, ctypes.byref(hdr), ctypes.sizeof(hdr))
                    except Exception:
                        pass
                try:
                    winmm.waveInClose(h_wave_in)
                except Exception:
                    pass
            try:
                kernel32.CloseHandle(h_event)
            except Exception:
                pass

    def _fire_clipping_alert(self, rms_dbfs: float, clip_ratio: float) -> None:
        now_label = time.strftime("%H:%M:%S")
        with self._lock:
            self._last_clip_at = now_label
        event_data = {
            "title": CLIPPING_ALERT_TITLE,
            "message": CLIPPING_ALERT_MESSAGE,
            "timestamp": now_label,
            "rms_dbfs": round(rms_dbfs, 1),
            "clip_ratio_pct": round(clip_ratio * 100.0, 2),
        }
        if self._on_clipping is not None:
            try:
                self._on_clipping(event_data)
            except Exception:
                pass
        if self._on_state_change is not None:
            try:
                self._on_state_change(self.get_status())
            except Exception:
                pass
