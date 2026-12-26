from __future__ import annotations

import mimetypes
from pathlib import Path
import re
import tempfile
import threading
import time
from typing import Any


def _safe_filename(name: str) -> str:
    base = Path(name or "audio.mp3").name
    cleaned = re.sub(r"[^A-Za-z0-9._ -]+", "_", base).strip(" ._")
    return cleaned or "audio.mp3"


class WifiMediaManager:
    """Stores one active media file uploaded from a phone over Wi-Fi for laptop playback."""

    def __init__(self) -> None:
        self._lock = threading.RLock()
        self._temp_dir = Path(tempfile.mkdtemp(prefix="bt_bridge_wifi_"))
        self._file_path: Path | None = None
        self._title = ""
        self._content_type = "audio/mpeg"
        self._media_id = 0
        self._command_id = 0
        self._command = ""  # "play" | "pause" | "restart" | "seek"
        self._command_value = 0.0
        self._playing = False
        self._current_time = 0.0
        self._duration = 0.0
        self._size = 0
        self._updated_at = 0.0

    def save_upload(self, filename: str, stream: Any, content_length: int) -> dict[str, Any]:
        safe_name = _safe_filename(filename)
        if content_length <= 0:
            return {"ok": False, "error": "Empty upload."}
        max_bytes = 350 * 1024 * 1024  # 350 MB limit
        if content_length > max_bytes:
            return {"ok": False, "error": "File is too large (max 350 MB)."}

        with self._lock:
            new_id = self._media_id + 1
            dest = self._temp_dir / f"track_{new_id}_{safe_name}"

        remaining = content_length
        try:
            with dest.open("wb") as f:
                while remaining > 0:
                    chunk = stream.read(min(65536, remaining))
                    if not chunk:
                        break
                    f.write(chunk)
                    remaining -= len(chunk)
        except Exception as exc:
            dest.unlink(missing_ok=True)
            return {"ok": False, "error": f"Upload failed: {exc}"}

        ctype, _ = mimetypes.guess_type(safe_name)
        if not ctype:
            ext = dest.suffix.lower()
            ctype = {
                ".m4a": "audio/mp4",
                ".mp3": "audio/mpeg",
                ".wav": "audio/wav",
                ".ogg": "audio/ogg",
                ".opus": "audio/ogg",
                ".flac": "audio/flac",
                ".aac": "audio/aac",
                ".mp4": "video/mp4",
                ".webm": "audio/webm",
            }.get(ext, "application/octet-stream")

        old_file = None
        with self._lock:
            old_file = self._file_path
            self._file_path = dest
            self._title = safe_name
            self._content_type = ctype
            self._media_id = new_id
            self._size = dest.stat().st_size
            self._command_id += 1
            self._command = "play"
            self._command_value = 0.0
            self._current_time = 0.0
            self._duration = 0.0
            self._playing = True
            self._updated_at = time.time()

        if old_file and old_file.exists():
            try:
                old_file.unlink()
            except Exception:
                pass

        return {"ok": True, "media_id": new_id, "title": safe_name, "size": self._size}

    def control(self, action: str, value: float = 0.0) -> dict[str, Any]:
        with self._lock:
            if action == "clear":
                old = self._file_path
                self._file_path = None
                self._title = ""
                self._size = 0
                self._playing = False
                self._current_time = 0.0
                self._duration = 0.0
                self._command_id += 1
                self._command = "clear"
                if old and old.exists():
                    try:
                        old.unlink()
                    except Exception:
                        pass
                return {"ok": True}

            if self._file_path is None:
                return {"ok": False, "error": "Send an audio file from your phone first."}
            if action not in ("play", "pause", "restart", "seek"):
                return {"ok": False, "error": f"Unknown action: {action}"}

            self._command_id += 1
            self._command = action
            self._command_value = max(0.0, float(value or 0.0))
            if action == "play":
                self._playing = True
            elif action == "pause":
                self._playing = False
            elif action == "restart":
                self._current_time = 0.0
                self._playing = True
            elif action == "seek":
                self._current_time = self._command_value
            self._updated_at = time.time()
            return {"ok": True}

    def report_progress(self, playing: bool, current_time: float, duration: float) -> dict[str, Any]:
        with self._lock:
            self._playing = bool(playing)
            self._current_time = max(0.0, float(current_time or 0.0))
            self._duration = max(0.0, float(duration or 0.0))
            self._updated_at = time.time()
            return {"ok": True}

    def get_media_file(self) -> tuple[Path | None, str, int]:
        with self._lock:
            if self._file_path and self._file_path.exists():
                return (self._file_path, self._content_type, self._size)
            return (None, "", 0)

    def get_state(self) -> dict[str, Any]:
        with self._lock:
            return {
                "has_media": bool(self._file_path and self._file_path.exists()),
                "media_id": self._media_id,
                "title": self._title,
                "size": self._size,
                "content_type": self._content_type,
                "playing": self._playing,
                "current_time": round(self._current_time, 2),
                "duration": round(self._duration, 2),
                "command_id": self._command_id,
                "command": self._command,
                "command_value": self._command_value,
            }

    def cleanup(self) -> None:
        with self._lock:
            p = self._file_path
            self._file_path = None
        if p and p.exists():
            try:
                p.unlink()
            except Exception:
                pass
        try:
            self._temp_dir.rmdir()
        except Exception:
            pass
