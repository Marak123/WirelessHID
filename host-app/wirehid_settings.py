from __future__ import annotations

import json
import sys
from dataclasses import asdict, dataclass
from pathlib import Path


ROOT = Path(sys.executable).resolve().parent if getattr(sys, "frozen", False) else Path(__file__).resolve().parent
RUNTIME_DIR = ROOT / "runtime"
SETTINGS_PATH = RUNTIME_DIR / "settings.json"


@dataclass(slots=True)
class HostSettings:
    monitor_label: str = ""
    capture_keyboard: bool = True
    capture_mouse: bool = True
    swallow_keyboard: bool = True
    swallow_mouse_buttons: bool = True
    transport_mode: str = "auto"
    client_host: str = "127.0.0.1"
    client_port: int = 39891
    ble_target: str = "WireHID"
    ble_last_address: str = ""
    start_hidden: bool = False

    @classmethod
    def load(cls) -> "HostSettings":
        if not SETTINGS_PATH.exists():
            return cls()

        try:
            payload = json.loads(SETTINGS_PATH.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            return cls()

        current = cls()
        values = {}
        for field_name in asdict(current):
            values[field_name] = payload.get(field_name, getattr(current, field_name))
        return cls(**values)

    def save(self) -> None:
        RUNTIME_DIR.mkdir(parents=True, exist_ok=True)
        SETTINGS_PATH.write_text(json.dumps(asdict(self), indent=2), encoding="utf-8")
