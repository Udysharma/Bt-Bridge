from __future__ import annotations

import os
from pathlib import Path
import sys


def is_frozen() -> bool:
    return bool(getattr(sys, "frozen", False))


def resource_path(relative: str) -> Path:
    """Resolve bundled read-only resources for both source runs and PyInstaller builds."""
    if is_frozen() and hasattr(sys, "_MEIPASS"):
        return Path(sys._MEIPASS) / relative  # type: ignore[attr-defined]
    return Path(__file__).resolve().parent / relative


def user_data_dir() -> Path:
    """Writable directory for config.json (next to exe when writable, else %APPDATA%\\Bt-Bridge)."""
    if not is_frozen():
        return Path(__file__).resolve().parent

    exe_dir = Path(sys.executable).resolve().parent
    probe = exe_dir / ".bt_bridge_write_test"
    try:
        probe.write_text("ok", encoding="utf-8")
        probe.unlink(missing_ok=True)
        return exe_dir
    except Exception:
        appdata = Path(os.environ.get("APPDATA", str(Path.home()))) / "Bt-Bridge"
        appdata.mkdir(parents=True, exist_ok=True)
        return appdata
