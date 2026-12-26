from __future__ import annotations

import json
import socket
import struct
import threading
import time
from typing import Callable

import numpy as np


UDP_PORT = 8766
DISCOVER_PORT = 8767
DISCOVER_MAGIC = b"BTB_DISCOVER"
HEADER_FMT = "<4sIBBH"  # magic(4), sample_rate(u32), channels(u8), reserved(u8), seq(u16)
HEADER_SIZE = struct.calcsize(HEADER_FMT)
MAGIC = b"BTB1"


class WifiDiscoveryResponder:
    """Answers UDP broadcast discovery probes from the Bt-Bridge Android app."""

    def __init__(self, http_port: int = 8765, udp_port: int = UDP_PORT, listen_port: int = DISCOVER_PORT) -> None:
        self.http_port = http_port
        self.udp_port = udp_port
        self.listen_port = listen_port
        self._lock = threading.Lock()
        self._sock: socket.socket | None = None
        self._running = False

    def start(self) -> bool:
        with self._lock:
            if self._running:
                return True
            try:
                sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
                sock.bind(("0.0.0.0", self.listen_port))
                sock.settimeout(0.5)
                self._sock = sock
                self._running = True
                threading.Thread(target=self._loop, daemon=True).start()
                return True
            except Exception:
                self._running = False
                return False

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
        hostname = socket.gethostname()
        while True:
            with self._lock:
                if not self._running or self._sock is None:
                    break
                sock = self._sock
            try:
                data, addr = sock.recvfrom(512)
            except socket.timeout:
                continue
            except OSError:
                break

            if not data.startswith(DISCOVER_MAGIC):
                continue
            reply = json.dumps(
                {
                    "app": "Bt-Bridge",
                    "name": hostname,
                    "http_port": self.http_port,
                    "udp_port": self.udp_port,
                }
            ).encode("utf-8")
            try:
                sock.sendto(reply, addr)
            except OSError:
                pass


class WifiUdpAudioReceiver:
    """Receives live stereo Int16 PCM over UDP with sequence tracking and packet-loss concealment."""

    def __init__(self, on_audio: Callable[[np.ndarray, int, int], None], port: int = UDP_PORT) -> None:
        self.port = port
        self._on_audio = on_audio
        self._lock = threading.Lock()
        self._sock: socket.socket | None = None
        self._thread: threading.Thread | None = None
        self._running = False
        self._packets = 0
        self._lost_packets = 0
        self._out_of_order = 0
        self._concealed_packets = 0
        self._last_seq: int | None = None
        self._last_frame: np.ndarray | None = None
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
            self._last_seq = None
            self._last_frame = None
            self._packets = 0
            self._lost_packets = 0
            self._out_of_order = 0
            self._concealed_packets = 0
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

    def _emit_plc(self, missing_count: int, sample_rate: int, channels: int) -> None:
        """Simple packet-loss concealment: repeat last packet with gentle decay to avoid hard clicks."""
        if self._last_frame is None or missing_count <= 0:
            return
        to_fill = min(3, missing_count)
        for i in range(to_fill):
            decay = 0.65 ** (i + 1)
            plc = (self._last_frame * decay).astype(np.float32)
            self._concealed_packets += 1
            try:
                self._on_audio(plc, sample_rate, channels)
            except Exception:
                break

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
            magic, sample_rate, channels, _reserved, seq = struct.unpack_from(HEADER_FMT, data, 0)
            if magic != MAGIC or channels not in (1, 2) or sample_rate < 8000 or sample_rate > 96000:
                continue

            pcm_bytes = data[HEADER_SIZE:]
            usable = len(pcm_bytes) - (len(pcm_bytes) % (2 * channels))
            if usable <= 0:
                continue

            pcm_i16 = np.frombuffer(pcm_bytes, dtype=np.int16, count=usable // 2)
            pcm_f32 = (pcm_i16.astype(np.float32) / 32768.0).reshape((-1, channels))

            missing = 0
            drop_ooo = False
            with self._lock:
                if self._last_seq is not None:
                    delta = (seq - self._last_seq) & 0xFFFF
                    if delta == 0 or delta > 32768:
                        self._out_of_order += 1
                        drop_ooo = True
                    elif delta > 1:
                        missing = delta - 1
                        self._lost_packets += missing
                        self._last_seq = seq
                    else:
                        self._last_seq = seq
                else:
                    self._last_seq = seq

                if not drop_ooo:
                    self._packets += 1
                    self._last_rx_ts = time.monotonic()
                    self._sender_ip = addr[0]
                    self._sample_rate = int(sample_rate)
                    self._channels = int(channels)

            if drop_ooo:
                continue

            if missing > 0:
                self._emit_plc(missing, int(sample_rate), int(channels))

            self._last_frame = pcm_f32
            try:
                self._on_audio(pcm_f32, int(sample_rate), int(channels))
            except Exception:
                pass

    def get_state(self) -> dict[str, object]:
        with self._lock:
            receiving = self._running and (time.monotonic() - self._last_rx_ts) < 1.2
            total_expected = self._packets + self._lost_packets
            loss_pct = (self._lost_packets / total_expected * 100.0) if total_expected > 0 else 0.0
            return {
                "listening": self._running,
                "receiving": receiving,
                "port": self.port,
                "sender_ip": self._sender_ip if receiving else "",
                "sample_rate": self._sample_rate if receiving else 0,
                "channels": self._channels if receiving else 0,
                "packets": self._packets,
                "lost_packets": self._lost_packets,
                "concealed_packets": self._concealed_packets,
                "out_of_order": self._out_of_order,
                "loss_pct": round(loss_pct, 2),
                "error": self._error,
            }
