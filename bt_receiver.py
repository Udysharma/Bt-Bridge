from __future__ import annotations

import json
from pathlib import Path
import subprocess
import threading
from typing import Any

from paths import resource_path


PS_SCRIPT = resource_path("bt_receiver.ps1")


class BluetoothReceiverManager:
    """Wraps Windows WinRT AudioPlaybackConnection (A2DP Sink) via PowerShell."""

    def __init__(self) -> None:
        self._lock = threading.RLock()
        self._proc: subprocess.Popen[str] | None = None
        self._state = "idle"  # idle | connecting | connected | disconnected | error
        self._device_name = ""
        self._device_id = ""
        self._message = "Pair your phone with this laptop, then connect to stream phone audio here."
        self._devices: list[dict[str, str]] = []

    def list_devices(self) -> dict[str, Any]:
        try:
            res = subprocess.run(
                [
                    "powershell.exe",
                    "-NoProfile",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    str(PS_SCRIPT),
                    "-Mode",
                    "list",
                ],
                capture_output=True,
                text=True,
                timeout=12,
                creationflags=subprocess.CREATE_NO_WINDOW if hasattr(subprocess, "CREATE_NO_WINDOW") else 0,
            )
            lines = [ln.strip() for ln in (res.stdout or "").splitlines() if ln.strip()]
            payload = json.loads(lines[-1]) if lines else {"ok": False, "devices": []}
            if payload.get("ok"):
                raw = payload.get("devices") or []
                if isinstance(raw, dict):
                    raw = [raw]
                with self._lock:
                    self._devices = raw
                return {"ok": True, "devices": raw}
            return {"ok": False, "devices": [], "error": payload.get("message", "Could not list Bluetooth devices.")}
        except Exception as exc:
            return {"ok": False, "devices": [], "error": str(exc)}

    def connect(self, device_id: str) -> dict[str, Any]:
        self.disconnect()
        if not device_id:
            return {"ok": False, "error": "Select a paired phone first."}
        with self._lock:
            self._state = "connecting"
            self._device_id = device_id
            self._message = "Opening Bluetooth audio receiver..."
            proc = subprocess.Popen(
                [
                    "powershell.exe",
                    "-NoProfile",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    str(PS_SCRIPT),
                    "-Mode",
                    "connect",
                    "-DeviceId",
                    device_id,
                ],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                bufsize=1,
                creationflags=subprocess.CREATE_NO_WINDOW if hasattr(subprocess, "CREATE_NO_WINDOW") else 0,
            )
            self._proc = proc

        threading.Thread(target=self._reader_thread, args=(proc,), daemon=True).start()
        return {"ok": True}

    def _reader_thread(self, proc: subprocess.Popen[str]) -> None:
        assert proc.stdout is not None
        try:
            for line in proc.stdout:
                line = line.strip()
                if not line:
                    continue
                try:
                    msg = json.loads(line)
                except json.JSONDecodeError:
                    continue
                with self._lock:
                    if self._proc is not proc:
                        return
                    self._state = str(msg.get("state", self._state))
                    self._device_name = str(msg.get("name", self._device_name))
                    self._message = str(msg.get("message", self._message))
        finally:
            with self._lock:
                if self._proc is proc:
                    if self._state == "connecting":
                        stderr = (proc.stderr.read() if proc.stderr else "").strip()
                        self._state = "error"
                        self._message = stderr or "Bluetooth audio receiver exited unexpectedly."
                    elif self._state == "connected":
                        self._state = "disconnected"
                        self._message = "Bluetooth audio connection closed."
                    self._proc = None

    def disconnect(self) -> dict[str, Any]:
        with self._lock:
            proc = self._proc
            self._proc = None
            self._state = "idle"
            self._device_name = ""
            self._device_id = ""
            self._message = "Bluetooth receiver stopped."
        if proc is not None:
            try:
                if proc.stdin:
                    proc.stdin.write("STOP\n")
                    proc.stdin.flush()
            except Exception:
                pass
            try:
                proc.wait(timeout=2.5)
            except subprocess.TimeoutExpired:
                proc.kill()
        return {"ok": True}

    def open_bluetooth_settings(self) -> dict[str, Any]:
        try:
            subprocess.Popen(
                ["cmd.exe", "/c", "start", "", "ms-settings:bluetooth"],
                creationflags=subprocess.CREATE_NO_WINDOW if hasattr(subprocess, "CREATE_NO_WINDOW") else 0,
            )
            return {"ok": True}
        except Exception as exc:
            return {"ok": False, "error": str(exc)}

    def get_state(self) -> dict[str, Any]:
        with self._lock:
            return {
                "state": self._state,
                "device_name": self._device_name,
                "device_id": self._device_id,
                "message": self._message,
                "devices": list(self._devices),
            }
