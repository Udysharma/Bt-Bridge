from __future__ import annotations

import socket
import struct
import threading
import time
from typing import Callable

import numpy as np


UDP_PORT = 8766
HEADER_FMT = "<4sIBBH"  # magic(4), sample_rate(u32), channels(u8), reserved(u8), seq(u16)
HEADER_SIZE = struct.calcsize(HEADER_FMT)
MAGIC = b"BTB1"


class WifiUdpAudioReceiver:
    """Receives low-latency live stereo Int16 PCM packets from the Bt-Bridge Android app over UDP."""

    def __init__(self, on_audio: Callable[[np.ndarray, int, int], None], port: int = UDP_PORT) -> None:
        self.port = port
        self._on_audio = on_audio
        self._lock = threading.Lock()
        self._sock: socket.socket | None = None
        self._thread: threading.Thread | None = None
        self._running = False
        self._packets = 0
        self._last_rx_ts = 0.0
        self._sender_ip = ""
        self._sample_rate = 48000
        self._channels = 2
        self._error: str | None = None

    def start(self) -> dict[str, object]:
        with self._lock:
            if self._running:
                return {"ok": True}
            self._error = None
            try:
                sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 262144)
                sock.bind(("0.0.0.0", self.port))
                sock.settimeout(0.4)
                self._sock = sock
                self._running = True
                self._thread = threading.Thread(target=self._loop, daemon=True)
                self._thread.start()
                return {"ok": True}
            except Exception as exc:
                self._error = str(exc)
                self._running = False
                return {"ok": False, "error": self._error}

    def stop(self) -> None:
        with self._lock:
            self._running = False
            sock = self._sock
            self._sock = None
        if sock is not None:
            try:
                sock.close()
            except Exception:
                pass

    def _loop(self) -> None:
        while True:
            with self._lock:
                if not self._running or self._sock is None:
                    break
                sock = self._sock
            try:
                data, addr = sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break

            if len(data) <= HEADER_SIZE:
                continue
            magic, sample_rate, channels, _reserved, _seq = struct.unpack_from(HEADER_FMT, data, 0)
            if magic != MAGIC or channels not in (1, 2) or sample_rate < 8000 or sample_rate > 96000:
                continue

            pcm_bytes = data[HEADER_SIZE:]
            usable = len(pcm_bytes) - (len(pcm_bytes) % (2 * channels))
            if usable <= 0:
                continue

            pcm_i16 = np.frombuffer(pcm_bytes, dtype=np.int16, count=usable // 2)
            pcm_f32 = (pcm_i16.astype(np.float32) / 32768.0).reshape((-1, channels))

            with self._lock:
                self._packets += 1
                self._last_rx_ts = time.monotonic()
                self._sender_ip = addr[0]
                self._sample_rate = int(sample_rate)
                self._channels = int(channels)

            try:
                self._on_audio(pcm_f32, int(sample_rate), int(channels))
            except Exception:
                pass

    def get_state(self) -> dict[str, object]:
        with self._lock:
            receiving = self._running and (time.monotonic() - self._last_rx_ts) < 1.2
            return {
                "listening": self._running,
                "receiving": receiving,
                "port": self.port,
                "sender_ip": self._sender_ip if receiving else "",
                "sample_rate": self._sample_rate if receiving else 0,
                "channels": self._channels if receiving else 0,
                "packets": self._packets,
                "error": self._error,
            }
