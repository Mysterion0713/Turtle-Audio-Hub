"""Thread-safe persistent JSON configuration stored in ASCII-safe AppData."""

from __future__ import annotations

import json
import os
import threading
from typing import Any, Optional

DEFAULT_CONFIG: dict[str, Any] = {
    "clipping_detector_enabled": False,
}

_CONFIG_LOCK = threading.Lock()


def get_config_path(app_data_dir: Optional[str] = None) -> str:
    """Return the path to TurtleAudioHub config.json."""
    if app_data_dir:
        base_dir = app_data_dir
    else:
        local_app_data = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
        base_dir = os.path.join(local_app_data, "TurtleAudioHub")
    os.makedirs(base_dir, exist_ok=True)
    return os.path.join(base_dir, "config.json")


def load_config(path: Optional[str] = None) -> dict[str, Any]:
    """Load configuration merged with defaults; never raises on missing or malformed JSON."""
    cfg_path = path or get_config_path()
    result = dict(DEFAULT_CONFIG)
    with _CONFIG_LOCK:
        try:
            if os.path.isfile(cfg_path):
                with open(cfg_path, "r", encoding="utf-8") as fh:
                    raw = json.load(fh)
                if isinstance(raw, dict):
                    result.update(raw)
        except Exception:
            pass
    return result


def save_config(data: dict[str, Any], path: Optional[str] = None) -> bool:
    """Atomically write configuration dictionary to disk."""
    cfg_path = path or get_config_path()
    merged = dict(DEFAULT_CONFIG)
    merged.update(data)
    with _CONFIG_LOCK:
        try:
            parent = os.path.dirname(os.path.abspath(cfg_path))
            os.makedirs(parent, exist_ok=True)
            tmp_path = f"{cfg_path}.tmp"
            with open(tmp_path, "w", encoding="utf-8") as fh:
                json.dump(merged, fh, ensure_ascii=False, indent=2)
            os.replace(tmp_path, cfg_path)
            return True
        except Exception:
            return False


def get_setting(key: str, default: Any = None, path: Optional[str] = None) -> Any:
    """Read a single persisted setting with fallback to default."""
    cfg = load_config(path=path)
    if key in cfg:
        return cfg[key]
    return DEFAULT_CONFIG.get(key, default)


def set_setting(key: str, value: Any, path: Optional[str] = None) -> bool:
    """Update and persist a single setting."""
    cfg = load_config(path=path)
    cfg[key] = value
    return save_config(cfg, path=path)
