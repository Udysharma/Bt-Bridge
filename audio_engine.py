from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field, asdict
import json
import math
from pathlib import Path
import threading
import time
from typing import Any

import numpy as np
import pyaudiowpatch as pyaudio

from paths import user_data_dir
from wifi_audio_rx import WifiUdpAudioReceiver, UDP_PORT as WIFI_UDP_PORT


CONFIG_PATH = user_data_dir() / "config.json"


def _strip_loopback_suffix(name: str) -> str:
    suffix = " [Loopback]"
    return name[:-len(suffix)] if name.endswith(suffix) else name


def _normalize_channels(data: np.ndarray, src_ch: int, dst_ch: int) -> np.ndarray:
    """Convert float32 interleaved PCM array (frames, src_ch) -> (frames, dst_ch)."""
    if src_ch == dst_ch:
        return data
    if src_ch == 1 and dst_ch == 2:
        return np.repeat(data, 2, axis=1)
    if src_ch >= 2 and dst_ch == 1:
        return np.mean(data[:, :2], axis=1, keepdims=True).astype(np.float32)
    if src_ch > dst_ch:
        return data[:, :dst_ch]
    pad = np.zeros((data.shape[0], dst_ch - src_ch), dtype=np.float32)
    return np.concatenate([data, pad], axis=1)


def _resample_linear(data: np.ndarray, src_rate: int, dst_rate: int) -> np.ndarray:
    """Fast linear interpolation resampling for (frames, channels) float32 arrays."""
    if src_rate == dst_rate or data.shape[0] == 0:
        return data
    n_in = data.shape[0]
    n_out = max(1, int(round(n_in * dst_rate / src_rate)))
    if n_in == 1:
        return np.repeat(data, n_out, axis=0)
    x_in = np.linspace(0.0, 1.0, n_in, endpoint=False, dtype=np.float64)
    x_out = np.linspace(0.0, 1.0, n_out, endpoint=False, dtype=np.float64)
    out = np.empty((n_out, data.shape[1]), dtype=np.float32)
    for ch in range(data.shape[1]):
        out[:, ch] = np.interp(x_out, x_in, data[:, ch])
    return out


class DelayRingBuffer:
    """Thread-safe ring buffer maintaining a target latency in frames with drift control."""

    def __init__(self, sample_rate: int, channels: int, delay_ms: float = 0.0, jitter_ms: float = 45.0):
        self.sample_rate = sample_rate
        self.channels = channels
        self.delay_ms = max(0.0, min(1000.0, float(delay_ms)))
        self.jitter_ms = max(25.0, float(jitter_ms))
        self._lock = threading.Lock()
        self._chunks: deque[np.ndarray] = deque()
        self._head_offset = 0
        self._buffered = 0
        self._primed = False
        self._fade_len = max(16, int(sample_rate * 0.004))

    def set_delay_ms(self, delay_ms: float) -> None:
        with self._lock:
            self.delay_ms = max(0.0, min(1000.0, float(delay_ms)))

    def _target_frames(self) -> int:
        return int(self.sample_rate * (self.delay_ms + self.jitter_ms) / 1000.0)

    def clear(self) -> None:
        with self._lock:
            self._chunks.clear()
            self._head_offset = 0
            self._buffered = 0
            self._primed = False

    def buffered_ms(self) -> float:
        with self._lock:
            return (self._buffered / self.sample_rate) * 1000.0 if self.sample_rate else 0.0

    def push(self, frames: np.ndarray) -> None:
        if frames.size == 0:
            return
        with self._lock:
            self._chunks.append(frames.copy())
            self._buffered += frames.shape[0]
            target = self._target_frames()
            # Keep drift tightly bounded so two BT earbuds never wander apart.
            max_frames = target + int(self.sample_rate * 0.040)
            if self._buffered > max_frames:
                to_drop = self._buffered - target
                self._drop_locked(to_drop)

    def _drop_locked(self, count: int) -> None:
        while count > 0 and self._chunks:
            head = self._chunks[0]
            avail = head.shape[0] - self._head_offset
            if avail <= count:
                self._chunks.popleft()
                self._head_offset = 0
                self._buffered -= avail
                count -= avail
            else:
                self._head_offset += count
                self._buffered -= count
                count = 0

    def pop(self, n_frames: int) -> np.ndarray:
        out = np.zeros((n_frames, self.channels), dtype=np.float32)
        with self._lock:
            target = self._target_frames()
            if not self._primed:
                if self._buffered < target:
                    return out
                self._primed = True

            # Keep buffer tightly locked to target delay (also responds fast when delay slider moves).
            if self._buffered > target + int(self.sample_rate * 0.030):
                trim = min(self._buffered - target, max(64, n_frames))
                self._drop_locked(trim)

            if self._buffered == 0:
                self._primed = False
                return out

            written = 0
            while written < n_frames and self._chunks:
                head = self._chunks[0]
                avail = head.shape[0] - self._head_offset
                take = min(avail, n_frames - written)
                out[written:written + take] = head[self._head_offset:self._head_offset + take]
                written += take
                self._head_offset += take
                self._buffered -= take
                if self._head_offset >= head.shape[0]:
                    self._chunks.popleft()
                    self._head_offset = 0

            if written < n_frames:
                # Underrun: brief fade out and re-prime on next data.
                fade = min(written, self._fade_len)
                if fade > 0:
                    ramp = np.linspace(1.0, 0.0, fade, dtype=np.float32)[:, None]
                    out[written - fade:written] *= ramp
                self._primed = False

            return out


@dataclass
class OutputSlotConfig:
    id: int
    enabled: bool = False
    device_name: str = ""
    volume: float = 1.0
    delay_ms: float = 0.0
    muted: bool = False
    balance: float = 0.0  # -1.0 (full left) .. 0.0 (center) .. +1.0 (full right)
    channel_mode: str = "stereo"  # "stereo" | "mono" | "left" | "right"


@dataclass
class BridgeConfig:
    source_name: str = ""
    source_kind: str = "loopback"  # "loopback" | "input" | "wifi"
    outputs: list[OutputSlotConfig] = field(
        default_factory=lambda: [
            OutputSlotConfig(id=0, enabled=True, device_name="", volume=1.0, delay_ms=0.0, muted=False),
            OutputSlotConfig(id=1, enabled=False, device_name="", volume=1.0, delay_ms=0.0, muted=False),
        ]
    )
    profiles: dict[str, dict[str, Any]] = field(default_factory=dict)


class OutputStreamWorker:
    def __init__(
        self,
        pa: pyaudio.PyAudio,
        slot: OutputSlotConfig,
        device_info: dict[str, Any],
        frames_per_buffer: int = 512,
    ):
        self.slot_id = slot.id
        self.device_index = int(device_info["index"])
        self.device_name = str(device_info["name"])
        self.sample_rate = int(round(device_info["defaultSampleRate"]))
        self.channels = max(1, min(2, int(device_info["maxOutputChannels"])))
        self.volume = float(slot.volume)
        self.muted = bool(slot.muted)
        self.balance = max(-1.0, min(1.0, float(slot.balance)))
        self.channel_mode = str(slot.channel_mode) if slot.channel_mode in ("stereo", "mono", "left", "right") else "stereo"
        self.buffer = DelayRingBuffer(self.sample_rate, self.channels, delay_ms=slot.delay_ms)
        self.level = 0.0
        self.error: str | None = None
        self._closed = False
        self._pa = pa
        self._stream = pa.open(
            format=pyaudio.paFloat32,
            channels=self.channels,
            rate=self.sample_rate,
            output=True,
            output_device_index=self.device_index,
            frames_per_buffer=frames_per_buffer,
            stream_callback=self._callback,
        )

    def update_params(
        self,
        volume: float,
        delay_ms: float,
        muted: bool,
        balance: float = 0.0,
        channel_mode: str = "stereo",
    ) -> None:
        self.volume = max(0.0, min(1.5, float(volume)))
        self.muted = bool(muted)
        self.balance = max(-1.0, min(1.0, float(balance)))
        self.channel_mode = channel_mode if channel_mode in ("stereo", "mono", "left", "right") else "stereo"
        self.buffer.set_delay_ms(delay_ms)

    def push_audio(self, pcm: np.ndarray, src_rate: int, src_channels: int) -> None:
        if self._closed or pcm.size == 0:
            return
        converted = _normalize_channels(pcm, src_channels, self.channels)
        converted = _resample_linear(converted, src_rate, self.sample_rate)
        self.buffer.push(converted)

    def _callback(self, _in_data: bytes | None, frame_count: int, _time_info: dict[str, float], _status: int):
        if self._closed:
            return (np.zeros((frame_count, self.channels), dtype=np.float32).tobytes(), pyaudio.paComplete)
        chunk = self.buffer.pop(frame_count)
        if self.muted or self.volume <= 0.0001:
            chunk.fill(0.0)
            self.level *= 0.7
        else:
            if self.channels == 2:
                if self.channel_mode == "mono":
                    mid = 0.5 * (chunk[:, 0] + chunk[:, 1])
                    chunk[:, 0] = mid
                    chunk[:, 1] = mid
                elif self.channel_mode == "left":
                    chunk[:, 1] = 0.0
                elif self.channel_mode == "right":
                    chunk[:, 0] = 0.0
                if abs(self.balance) > 0.01:
                    # Constant-headroom balance: attenuate opposite side smoothly.
                    gain_l = 1.0 if self.balance <= 0.0 else max(0.0, 1.0 - self.balance)
                    gain_r = 1.0 if self.balance >= 0.0 else max(0.0, 1.0 + self.balance)
                    chunk[:, 0] *= gain_l
                    chunk[:, 1] *= gain_r
            if abs(self.volume - 1.0) > 0.001:
                chunk = np.clip(chunk * self.volume, -1.0, 1.0)
            else:
                np.clip(chunk, -1.0, 1.0, out=chunk)
            rms = float(np.sqrt(np.mean(chunk * chunk))) if chunk.size else 0.0
            self.level = max(rms, self.level * 0.78)
        return (chunk.astype(np.float32, copy=False).tobytes(), pyaudio.paContinue)

    def start(self) -> None:
        self._stream.start_stream()

    def close(self) -> None:
        self._closed = True
        try:
            if self._stream.is_active():
                self._stream.stop_stream()
            self._stream.close()
        except Exception:
            pass


class AudioBridgeEngine:
    def __init__(self) -> None:
        self._lock = threading.RLock()
        self._config = self._load_config()
        self._running = False
        self._error: str | None = None
        self._pa: pyaudio.PyAudio | None = None
        self._in_stream = None
        self._src_rate = 48000
        self._src_channels = 2
        self._src_device_info: dict[str, Any] | None = None
        self._src_level = 0.0
        self._workers: dict[int, OutputStreamWorker] = {}
        self._device_cache: dict[str, Any] = {"loopbacks": [], "inputs": [], "outputs": [], "default_output": ""}
        self._last_audio_ts = 0.0
        self._wifi_rx = WifiUdpAudioReceiver(on_audio=self._on_wifi_pcm, port=WIFI_UDP_PORT)
        self.refresh_devices()

    def _load_config(self) -> BridgeConfig:
        if CONFIG_PATH.exists():
            try:
                raw = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
                outputs = [
                    OutputSlotConfig(
                        id=int(o.get("id", idx)),
                        enabled=bool(o.get("enabled", idx == 0)),
                        device_name=str(o.get("device_name", "")),
                        volume=max(0.0, min(1.5, float(o.get("volume", 1.0)))),
                        delay_ms=max(0.0, min(1000.0, float(o.get("delay_ms", 0.0)))),
                        muted=bool(o.get("muted", False)),
                        balance=max(-1.0, min(1.0, float(o.get("balance", 0.0)))),
                        channel_mode=str(o.get("channel_mode", "stereo"))
                        if str(o.get("channel_mode", "stereo")) in ("stereo", "mono", "left", "right")
                        else "stereo",
                    )
                    for idx, o in enumerate(raw.get("outputs", []))
                ]
                while len(outputs) < 2:
                    outputs.append(OutputSlotConfig(id=len(outputs), enabled=False))
                profiles = raw.get("profiles") if isinstance(raw.get("profiles"), dict) else {}
                return BridgeConfig(
                    source_name=str(raw.get("source_name", "")),
                    source_kind=str(raw.get("source_kind", "loopback")),
                    outputs=outputs[:2],
                    profiles=profiles,
                )
            except Exception:
                pass
        return BridgeConfig()

    def _save_config(self) -> None:
        try:
            CONFIG_PATH.write_text(json.dumps(asdict(self._config), indent=2), encoding="utf-8")
        except Exception:
            pass

    def _enumerate_with_fresh_pa(self) -> dict[str, Any]:
        pa = pyaudio.PyAudio()
        try:
            wasapi = pa.get_host_api_info_by_type(pyaudio.paWASAPI)
            wasapi_idx = int(wasapi["index"])
            default_out_idx = int(wasapi["defaultOutputDevice"])
            default_out_name = ""
            if default_out_idx >= 0:
                default_out_name = str(pa.get_device_info_by_index(default_out_idx)["name"])

            loopbacks = []
            for lb in pa.get_loopback_device_info_generator():
                loopbacks.append(
                    {
                        "index": int(lb["index"]),
                        "name": str(lb["name"]),
                        "base_name": _strip_loopback_suffix(str(lb["name"])),
                        "channels": int(lb["maxInputChannels"]),
                        "sample_rate": int(round(lb["defaultSampleRate"])),
                        "is_default": _strip_loopback_suffix(str(lb["name"])) == default_out_name,
                    }
                )

            outputs = []
            inputs = []
            for i in range(pa.get_device_count()):
                d = pa.get_device_info_by_index(i)
                if int(d["hostApi"]) != wasapi_idx or d.get("isLoopbackDevice"):
                    continue
                entry = {
                    "index": int(d["index"]),
                    "name": str(d["name"]),
                    "channels": int(d["maxOutputChannels"] if d["maxOutputChannels"] > 0 else d["maxInputChannels"]),
                    "sample_rate": int(round(d["defaultSampleRate"])),
                    "is_default": int(d["index"]) == default_out_idx,
                }
                if d["maxOutputChannels"] > 0:
                    outputs.append(entry)
                elif d["maxInputChannels"] > 0:
                    inputs.append(entry)

            # Put default output first in loopbacks for nicer UX.
            loopbacks.sort(key=lambda x: (not x["is_default"], x["name"].lower()))
            outputs.sort(key=lambda x: (not x["is_default"], x["name"].lower()))
            inputs.sort(key=lambda x: x["name"].lower())

            return {
                "loopbacks": loopbacks,
                "inputs": inputs,
                "outputs": outputs,
                "default_output": default_out_name,
            }
        finally:
            pa.terminate()

    def refresh_devices(self) -> dict[str, Any]:
        with self._lock:
            was_running = self._running
            if was_running:
                self.stop()
            self._device_cache = self._enumerate_with_fresh_pa()

            # Smart defaults if current config names aren't present.
            loopback_names = {d["name"] for d in self._device_cache["loopbacks"]}
            input_names = {d["name"] for d in self._device_cache["inputs"]}
            output_names = {d["name"] for d in self._device_cache["outputs"]}

            if self._config.source_kind == "loopback":
                if self._config.source_name not in loopback_names and self._device_cache["loopbacks"]:
                    default_lb = next(
                        (d for d in self._device_cache["loopbacks"] if d["is_default"]),
                        self._device_cache["loopbacks"][0],
                    )
                    self._config.source_name = default_lb["name"]
            elif self._config.source_kind == "input":
                if self._config.source_name not in input_names:
                    if self._device_cache["inputs"]:
                        self._config.source_name = self._device_cache["inputs"][0]["name"]
                    elif self._device_cache["loopbacks"]:
                        self._config.source_kind = "loopback"
                        self._config.source_name = self._device_cache["loopbacks"][0]["name"]

            src_base = _strip_loopback_suffix(self._config.source_name)
            for slot in self._config.outputs:
                if slot.device_name not in output_names:
                    # Pick a non-source output when auto-filling slot 0.
                    candidates = [d["name"] for d in self._device_cache["outputs"] if d["name"] != src_base]
                    if slot.id == 0 and candidates:
                        slot.device_name = candidates[0]
                    elif slot.id == 1 and len(candidates) > 1:
                        slot.device_name = candidates[1]
                    else:
                        slot.device_name = ""

            self._save_config()
            return self._device_cache

    def _find_device_by_name(self, pa: pyaudio.PyAudio, name: str, kind: str) -> dict[str, Any] | None:
        wasapi = pa.get_host_api_info_by_type(pyaudio.paWASAPI)
        wasapi_idx = int(wasapi["index"])
        if kind == "loopback":
            for lb in pa.get_loopback_device_info_generator():
                if str(lb["name"]) == name:
                    return dict(lb)
            return None
        for i in range(pa.get_device_count()):
            d = pa.get_device_info_by_index(i)
            if int(d["hostApi"]) != wasapi_idx or d.get("isLoopbackDevice"):
                continue
            if str(d["name"]) != name:
                continue
            if kind == "output" and d["maxOutputChannels"] > 0:
                return dict(d)
            if kind == "input" and d["maxInputChannels"] > 0:
                return dict(d)
        return None

    def _input_callback(self, in_data: bytes | None, _frame_count: int, _time_info: dict[str, float], _status: int):
        if not in_data or not self._running:
            return (None, pyaudio.paContinue)
        samples = np.frombuffer(in_data, dtype=np.float32)
        if samples.size == 0:
            return (None, pyaudio.paContinue)
        frames = samples.reshape((-1, self._src_channels))
        rms = float(np.sqrt(np.mean(frames * frames))) if frames.size else 0.0
        self._src_level = max(rms, self._src_level * 0.78)
        self._last_audio_ts = time.monotonic()

        for worker in list(self._workers.values()):
            worker.push_audio(frames, self._src_rate, self._src_channels)
        return (None, pyaudio.paContinue)

    def _on_wifi_pcm(self, frames: np.ndarray, sample_rate: int, channels: int) -> None:
        if not self._running or self._config.source_kind != "wifi":
            return
        self._src_rate = sample_rate
        self._src_channels = channels
        rms = float(np.sqrt(np.mean(frames * frames))) if frames.size else 0.0
        self._src_level = max(rms, self._src_level * 0.78)
        self._last_audio_ts = time.monotonic()
        for worker in list(self._workers.values()):
            worker.push_audio(frames, sample_rate, channels)

    def start(self) -> dict[str, Any]:
        with self._lock:
            self.stop()
            self._error = None
            pa = pyaudio.PyAudio()
            try:
                enabled_slots = [s for s in self._config.outputs if s.enabled and s.device_name]
                if not enabled_slots:
                    raise RuntimeError("Enable at least one output earbud before starting the bridge.")

                src_info = None
                if self._config.source_kind != "wifi":
                    src_info = self._find_device_by_name(pa, self._config.source_name, self._config.source_kind)
                    if not src_info:
                        raise RuntimeError(f"Source device not found: {self._config.source_name}. Click Refresh Devices.")
                    self._src_device_info = src_info
                    self._src_rate = int(round(src_info["defaultSampleRate"]))
                    self._src_channels = max(1, min(2, int(src_info["maxInputChannels"])))
                else:
                    self._src_device_info = None
                    self._src_rate = 48000
                    self._src_channels = 2

                workers: dict[int, OutputStreamWorker] = {}
                for slot in enabled_slots:
                    out_info = self._find_device_by_name(pa, slot.device_name, "output")
                    if not out_info:
                        raise RuntimeError(f"Output device not found: {slot.device_name}. Turn it on & Refresh Devices.")
                    worker = OutputStreamWorker(pa, slot, out_info)
                    workers[slot.id] = worker

                self._pa = pa
                self._workers = workers
                for w in self._workers.values():
                    w.start()

                self._running = True
                if self._config.source_kind == "wifi":
                    rx_res = self._wifi_rx.start()
                    if not rx_res.get("ok"):
                        raise RuntimeError(f"Could not start Wi-Fi UDP audio receiver on port {WIFI_UDP_PORT}: {rx_res.get('error')}")
                else:
                    assert src_info is not None
                    self._in_stream = pa.open(
                        format=pyaudio.paFloat32,
                        channels=self._src_channels,
                        rate=self._src_rate,
                        input=True,
                        input_device_index=int(src_info["index"]),
                        frames_per_buffer=512,
                        stream_callback=self._input_callback,
                    )
                    self._in_stream.start_stream()
                self._save_config()
                return {"ok": True}
            except Exception as exc:
                self._running = False
                self._wifi_rx.stop()
                for w in list(self._workers.values()):
                    w.close()
                self._workers.clear()
                if self._in_stream:
                    try:
                        self._in_stream.close()
                    except Exception:
                        pass
                    self._in_stream = None
                try:
                    pa.terminate()
                except Exception:
                    pass
                self._pa = None
                self._error = str(exc)
                return {"ok": False, "error": self._error}

    def stop(self) -> dict[str, Any]:
        with self._lock:
            self._running = False
            self._wifi_rx.stop()
            if self._in_stream is not None:
                try:
                    if self._in_stream.is_active():
                        self._in_stream.stop_stream()
                    self._in_stream.close()
                except Exception:
                    pass
                self._in_stream = None
            for worker in list(self._workers.values()):
                worker.close()
            self._workers.clear()
            if self._pa is not None:
                try:
                    self._pa.terminate()
                except Exception:
                    pass
                self._pa = None
            self._src_level = 0.0
            return {"ok": True}

    def update_config(self, payload: dict[str, Any]) -> dict[str, Any]:
        restart_needed = False
        with self._lock:
            if "source_name" in payload and str(payload["source_name"]) != self._config.source_name:
                self._config.source_name = str(payload["source_name"])
                restart_needed = True
            if "source_kind" in payload:
                kind = str(payload["source_kind"])
                if kind in ("loopback", "input", "wifi") and kind != self._config.source_kind:
                    self._config.source_kind = kind
                    restart_needed = True

            if "outputs" in payload and isinstance(payload["outputs"], list):
                for item in payload["outputs"]:
                    slot_id = int(item.get("id", -1))
                    slot = next((s for s in self._config.outputs if s.id == slot_id), None)
                    if not slot:
                        continue
                    if "enabled" in item and bool(item["enabled"]) != slot.enabled:
                        slot.enabled = bool(item["enabled"])
                        restart_needed = True
                    if "device_name" in item and str(item["device_name"]) != slot.device_name:
                        new_dev = str(item["device_name"])
                        slot.device_name = new_dev
                        restart_needed = True
                        # Auto-restore saved sync profile when switching to a known earbud pair.
                        prof = self._config.profiles.get(new_dev)
                        if isinstance(prof, dict):
                            if "volume" not in item and "volume" in prof:
                                slot.volume = max(0.0, min(1.5, float(prof["volume"])))
                            if "delay_ms" not in item and "delay_ms" in prof:
                                slot.delay_ms = max(0.0, min(1000.0, float(prof["delay_ms"])))
                            if "balance" not in item and "balance" in prof:
                                slot.balance = max(-1.0, min(1.0, float(prof["balance"])))
                            if "channel_mode" not in item and prof.get("channel_mode") in ("stereo", "mono", "left", "right"):
                                slot.channel_mode = str(prof["channel_mode"])
                    if "volume" in item:
                        slot.volume = max(0.0, min(1.5, float(item["volume"])))
                    if "delay_ms" in item:
                        slot.delay_ms = max(0.0, min(1000.0, float(item["delay_ms"])))
                    if "muted" in item:
                        slot.muted = bool(item["muted"])
                    if "balance" in item:
                        slot.balance = max(-1.0, min(1.0, float(item["balance"])))
                    if "channel_mode" in item and str(item["channel_mode"]) in ("stereo", "mono", "left", "right"):
                        slot.channel_mode = str(item["channel_mode"])
                    if slot.device_name:
                        self._config.profiles[slot.device_name] = {
                            "volume": slot.volume,
                            "delay_ms": slot.delay_ms,
                            "balance": slot.balance,
                            "channel_mode": slot.channel_mode,
                        }
                    if slot.id in self._workers:
                        self._workers[slot.id].update_params(
                            slot.volume,
                            slot.delay_ms,
                            slot.muted,
                            slot.balance,
                            slot.channel_mode,
                        )

            self._save_config()
            if restart_needed and self._running:
                return self.start()
            return {"ok": True}

    def resync(self) -> dict[str, Any]:
        """Clear and re-prime all active output buffers simultaneously to eliminate accumulated drift."""
        with self._lock:
            if not self._running:
                return {"ok": False, "error": "Start the bridge first to resync."}
            for w in self._workers.values():
                w.buffer.clear()
            return {"ok": True}

    def play_sync_click(self, slot_id: int | None = None) -> dict[str, Any]:
        """Play a crisp double-tick on one specific output (to identify pairs) or on all outputs."""
        def _build_double_click(rate: int, channels: int, pitch_shift: float = 1.0) -> np.ndarray:
            dur = 0.45
            n = int(rate * dur)
            t = np.arange(n, dtype=np.float32) / rate
            sig = np.zeros(n, dtype=np.float32)
            for start, freq in ((0.02, 1000.0 * pitch_shift), (0.20, 1500.0 * pitch_shift)):
                m = (t >= start) & (t < start + 0.045)
                dt = t[m] - start
                env = np.exp(-dt * 95.0) * np.minimum(1.0, dt * 800.0)
                sig[m] += 0.65 * np.sin(2.0 * math.pi * freq * dt) * env
            sig = np.clip(sig, -1.0, 1.0)
            return np.repeat(sig[:, None], channels, axis=1)

        with self._lock:
            src_kind = self._config.source_kind
            src_base = _strip_loopback_suffix(self._config.source_name)
            running = self._running
            workers = dict(self._workers)

        def _worker() -> None:
            # Identify a specific earbud pair directly (ignores loopback so only that pair chimes).
            if slot_id is not None:
                w = workers.get(int(slot_id))
                if w is not None:
                    pitch = 0.85 if int(slot_id) == 0 else 1.25
                    w.buffer.push(_build_double_click(w.sample_rate, w.channels, pitch))
                    return
                return

            if src_kind == "loopback" and src_base:
                pa = pyaudio.PyAudio()
                try:
                    out_info = self._find_device_by_name(pa, src_base, "output")
                    if out_info:
                        rate = int(round(out_info["defaultSampleRate"]))
                        ch = max(1, min(2, int(out_info["maxOutputChannels"])))
                        pcm = _build_double_click(rate, ch)
                        stream = pa.open(
                            format=pyaudio.paFloat32,
                            channels=ch,
                            rate=rate,
                            output=True,
                            output_device_index=int(out_info["index"]),
                        )
                        stream.write(pcm.tobytes())
                        stream.stop_stream()
                        stream.close()
                        return
                except Exception:
                    pass
                finally:
                    pa.terminate()

            if running and workers:
                for w in workers.values():
                    pcm = _build_double_click(w.sample_rate, w.channels)
                    w.buffer.push(pcm)

        threading.Thread(target=_worker, daemon=True).start()
        return {"ok": True}

    def get_state(self) -> dict[str, Any]:
        with self._lock:
            # Decay source meter when idle (WASAPI loopback emits nothing during silence).
            if self._running and (time.monotonic() - self._last_audio_ts) > 0.15:
                self._src_level *= 0.72

            src_base = _strip_loopback_suffix(self._config.source_name) if self._config.source_kind == "loopback" else ""
            outputs_state = []
            for slot in self._config.outputs:
                worker = self._workers.get(slot.id)
                same_as_source = bool(src_base and slot.device_name == src_base)
                outputs_state.append(
                    {
                        **asdict(slot),
                        "level": round(min(1.0, worker.level * 2.2), 3) if worker else 0.0,
                        "buffered_ms": round(worker.buffer.buffered_ms(), 1) if worker else 0.0,
                        "sample_rate": worker.sample_rate if worker else 0,
                        "active": bool(worker and self._running),
                        "same_as_source": same_as_source,
                    }
                )

            return {
                "running": self._running,
                "error": self._error,
                "source_name": self._config.source_name,
                "source_kind": self._config.source_kind,
                "source_level": round(min(1.0, self._src_level * 2.2), 3),
                "source_sample_rate": self._src_rate if self._running else 0,
                "wifi_rx": self._wifi_rx.get_state(),
                "profile_count": len(self._config.profiles),
                "outputs": outputs_state,
                "devices": self._device_cache,
            }
