from __future__ import annotations

import atexit
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import socket
import subprocess
import sys
import threading
from typing import Any
from urllib.parse import unquote, urlparse
from urllib.request import urlopen
import webbrowser

from audio_engine import AudioBridgeEngine
from bt_receiver import BluetoothReceiverManager
from paths import is_frozen, resource_path
from wifi_audio_rx import WifiDiscoveryResponder
from wifi_media import WifiMediaManager


DEFAULT_PORT = int(os.environ.get("BT_BRIDGE_PORT", "8765"))
STATIC_INDEX = resource_path("static/index.html")
ICON_PATH = resource_path("assets/bt_bridge.ico")

engine = AudioBridgeEngine()
bt_receiver = BluetoothReceiverManager()
wifi_media = WifiMediaManager()
wifi_discovery: WifiDiscoveryResponder | None = None


def _safe_print(msg: str) -> None:
    if sys.stdout is not None:
        try:
            print(msg)
            sys.stdout.flush()
        except Exception:
            pass


def get_lan_ip() -> str:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("8.8.8.8", 80))
            return s.getsockname()[0]
    except Exception:
        return "127.0.0.1"


def _copy_to_clipboard(text: str) -> None:
    try:
        subprocess.run(
            ["clip"],
            input=text,
            text=True,
            creationflags=subprocess.CREATE_NO_WINDOW if hasattr(subprocess, "CREATE_NO_WINDOW") else 0,
            timeout=3,
        )
    except Exception:
        pass


def _is_existing_bridge(port: int) -> bool:
    try:
        with urlopen(f"http://127.0.0.1:{port}/api/state", timeout=0.8) as resp:
            if resp.status == 200:
                data = json.loads(resp.read().decode("utf-8"))
                return "audio" in data and "bt" in data and "wifi" in data
    except Exception:
        pass
    return False


def _find_available_port(preferred: int) -> int:
    for p in [preferred, *range(preferred + 1, preferred + 20)]:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            try:
                s.bind(("0.0.0.0", p))
                return p
            except OSError:
                continue
    return preferred


ACTIVE_PORT = DEFAULT_PORT
_cleaned_up = False


def cleanup() -> None:
    global _cleaned_up
    if _cleaned_up:
        return
    _cleaned_up = True
    if wifi_discovery is not None:
        wifi_discovery.stop()
    engine.stop()
    bt_receiver.disconnect()
    wifi_media.cleanup()


atexit.register(cleanup)


class BridgeHandler(BaseHTTPRequestHandler):
    def log_message(self, format: str, *args: Any) -> None:
        return

    def _send_json(self, data: dict[str, Any], status: int = 200) -> None:
        raw = json.dumps(data).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def _read_json(self) -> dict[str, Any]:
        length = int(self.headers.get("Content-Length", "0") or "0")
        if length <= 0:
            return {}
        body = self.rfile.read(length).decode("utf-8")
        return json.loads(body) if body.strip() else {}

    def do_GET(self) -> None:
        path = urlparse(self.path).path
        if path in ("/", "/index.html"):
            if not STATIC_INDEX.exists():
                self.send_error(404, "index.html not found")
                return
            html = STATIC_INDEX.read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(html)))
            self.end_headers()
            self.wfile.write(html)
            return

        if path == "/api/qr.svg":
            lan_url = f"http://{get_lan_ip()}:{ACTIVE_PORT}"
            try:
                import io
                import segno
                qr = segno.make(lan_url, error="m")
                buf = io.BytesIO()
                qr.save(buf, kind="svg", scale=6, border=2, dark="#0c0f16", light="#eef2ff")
                svg = buf.getvalue()
                self.send_response(200)
                self.send_header("Content-Type", "image/svg+xml; charset=utf-8")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(svg)))
                self.end_headers()
                self.wfile.write(svg)
            except Exception as exc:
                self._send_json({"ok": False, "error": str(exc)}, status=500)
            return

        if path == "/api/state":
            self._send_json(
                {
                    "audio": engine.get_state(),
                    "bt": bt_receiver.get_state(),
                    "wifi": wifi_media.get_state(),
                    "lan_url": f"http://{get_lan_ip()}:{ACTIVE_PORT}",
                }
            )
            return

        if path == "/api/wifi/media":
            fpath, ctype, size = wifi_media.get_media_file()
            if not fpath:
                self.send_error(404, "No Wi-Fi media uploaded")
                return
            range_hdr = self.headers.get("Range")
            start, end = 0, size - 1
            status = 200
            if range_hdr and range_hdr.startswith("bytes="):
                spec = range_hdr[6:].split(",")[0].strip()
                parts = spec.split("-")
                if parts[0]:
                    start = int(parts[0])
                if len(parts) > 1 and parts[1]:
                    end = min(size - 1, int(parts[1]))
                if start >= size or start > end:
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{size}")
                    self.end_headers()
                    return
                status = 206
            length = end - start + 1
            self.send_response(status)
            self.send_header("Content-Type", ctype)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(length))
            if status == 206:
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
            self.end_headers()
            try:
                with fpath.open("rb") as f:
                    f.seek(start)
                    remaining = length
                    while remaining > 0:
                        chunk = f.read(min(65536, remaining))
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                        remaining -= len(chunk)
            except (BrokenPipeError, ConnectionResetError):
                pass
            return

        if path == "/api/devices":
            devices = engine.refresh_devices()
            self._send_json({"ok": True, "devices": devices, "audio": engine.get_state()})
            return

        if path == "/api/bt/devices":
            self._send_json(bt_receiver.list_devices())
            return

        self.send_error(404, "Not found")

    def do_POST(self) -> None:
        path = urlparse(self.path).path
        if path == "/api/wifi/upload":
            length = int(self.headers.get("Content-Length", "0") or "0")
            filename = unquote(self.headers.get("X-Filename", "audio.mp3"))
            res = wifi_media.save_upload(filename, self.rfile, length)
            self._send_json({**res, "wifi": wifi_media.get_state()}, status=200 if res.get("ok") else 400)
            return

        try:
            body = self._read_json()
        except Exception as exc:
            self._send_json({"ok": False, "error": f"Invalid JSON: {exc}"}, status=400)
            return

        if path == "/api/wifi/control":
            res = wifi_media.control(str(body.get("action", "")), float(body.get("value", 0.0) or 0.0))
            self._send_json({**res, "wifi": wifi_media.get_state()}, status=200 if res.get("ok") else 400)
            return

        if path == "/api/wifi/report":
            res = wifi_media.report_progress(
                bool(body.get("playing", False)),
                float(body.get("current_time", 0.0) or 0.0),
                float(body.get("duration", 0.0) or 0.0),
            )
            self._send_json(res)
            return

        if path == "/api/config":
            res = engine.update_config(body)
            self._send_json({**res, "audio": engine.get_state()}, status=200 if res.get("ok") else 400)
            return

        if path == "/api/start":
            res = engine.start()
            self._send_json({**res, "audio": engine.get_state()}, status=200 if res.get("ok") else 400)
            return

        if path == "/api/stop":
            res = engine.stop()
            self._send_json({**res, "audio": engine.get_state()})
            return

        if path == "/api/beep":
            slot_id = body.get("slot_id")
            slot_id = int(slot_id) if slot_id is not None else None
            self._send_json(engine.play_sync_click(slot_id=slot_id))
            return

        if path == "/api/resync":
            res = engine.resync()
            self._send_json({**res, "audio": engine.get_state()}, status=200 if res.get("ok") else 400)
            return

        if path == "/api/bt/connect":
            res = bt_receiver.connect(str(body.get("device_id", "")))
            self._send_json({**res, "bt": bt_receiver.get_state()}, status=200 if res.get("ok") else 400)
            return

        if path == "/api/bt/disconnect":
            res = bt_receiver.disconnect()
            self._send_json({**res, "bt": bt_receiver.get_state()})
            return

        if path == "/api/bt/open-settings":
            self._send_json(bt_receiver.open_bluetooth_settings())
            return

        self.send_error(404, "Not found")


def _load_tray_image() -> Any:
    from PIL import Image
    if ICON_PATH.exists():
        return Image.open(ICON_PATH)
    from generate_icon import make_icon_image
    return make_icon_image(64)


def _run_native_window(server: ThreadingHTTPServer, local_url: str, lan_url: str, use_tray: bool) -> None:
    import webview

    quitting = {"value": False}
    tray_holder: dict[str, Any] = {"icon": None}

    window = webview.create_window(
        title="Bt-Bridge",
        url=local_url,
        width=920,
        height=780,
        min_size=(620, 540),
        background_color="#0c0f16",
        text_select=True,
    )

    def on_closing() -> bool:
        # Hide to tray when tray is active so audio keeps playing seamlessly.
        if use_tray and tray_holder["icon"] is not None and not quitting["value"]:
            window.hide()
            return False
        return True

    window.events.closing += on_closing

    if use_tray:
        try:
            import pystray

            def on_show(_icon: Any, _item: Any) -> None:
                window.show()
                try:
                    window.restore()
                except Exception:
                    pass

            def on_copy_lan(_icon: Any, _item: Any) -> None:
                _copy_to_clipboard(lan_url)

            def on_quit(icon: Any, _item: Any) -> None:
                quitting["value"] = True
                icon.stop()
                try:
                    window.destroy()
                except Exception:
                    pass
                threading.Thread(target=server.shutdown, daemon=True).start()

            menu = pystray.Menu(
                pystray.MenuItem("Open Bt-Bridge", on_show, default=True),
                pystray.MenuItem(f"Copy Phone URL ({lan_url})", on_copy_lan),
                pystray.Menu.SEPARATOR,
                pystray.MenuItem("Quit", on_quit),
            )
            icon = pystray.Icon("Bt-Bridge", _load_tray_image(), "Bt-Bridge", menu)
            tray_holder["icon"] = icon
            threading.Thread(target=icon.run, daemon=True).start()
        except Exception as exc:
            _safe_print(f"Tray unavailable ({exc}); close button will exit app.")

    server_thread = threading.Thread(target=server.serve_forever, daemon=True)
    server_thread.start()
    try:
        webview.start(icon=str(ICON_PATH) if ICON_PATH.exists() else None, gui="edgechromium")
    finally:
        quitting["value"] = True
        if tray_holder["icon"] is not None:
            try:
                tray_holder["icon"].stop()
            except Exception:
                pass
        try:
            server.shutdown()
        except Exception:
            pass
        cleanup()
        server.server_close()


def _run_headless_with_tray(server: ThreadingHTTPServer, local_url: str, lan_url: str) -> None:
    import pystray

    def on_open(_icon: Any, _item: Any) -> None:
        webbrowser.open(local_url)

    def on_copy_lan(_icon: Any, _item: Any) -> None:
        _copy_to_clipboard(lan_url)

    def on_quit(icon: Any, _item: Any) -> None:
        icon.stop()
        threading.Thread(target=server.shutdown, daemon=True).start()

    menu = pystray.Menu(
        pystray.MenuItem("Open Bt-Bridge", on_open, default=True),
        pystray.MenuItem(f"Copy Phone URL ({lan_url})", on_copy_lan),
        pystray.Menu.SEPARATOR,
        pystray.MenuItem("Quit", on_quit),
    )
    tray = pystray.Icon("Bt-Bridge", _load_tray_image(), f"Bt-Bridge ({local_url})", menu)

    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        tray.run()
    finally:
        cleanup()
        server.server_close()


def main() -> None:
    global ACTIVE_PORT
    args = set(sys.argv[1:])
    headless = ("--headless" in args) or ("--no-window" in args)
    open_browser = ("--browser" in args) and ("--no-browser" not in args)
    use_tray = "--no-tray" not in args

    if _is_existing_bridge(DEFAULT_PORT):
        if open_browser:
            webbrowser.open(f"http://127.0.0.1:{DEFAULT_PORT}")
        elif not headless:
            try:
                import webview
                webview.create_window(
                    title="Bt-Bridge",
                    url=f"http://127.0.0.1:{DEFAULT_PORT}",
                    width=920,
                    height=780,
                    min_size=(620, 540),
                    background_color="#0c0f16",
                )
                webview.start(icon=str(ICON_PATH) if ICON_PATH.exists() else None, gui="edgechromium")
                return
            except Exception:
                pass
        _safe_print(f"Bt-Bridge is already running at http://127.0.0.1:{DEFAULT_PORT}")
        return

    ACTIVE_PORT = _find_available_port(DEFAULT_PORT)
    lan_ip = get_lan_ip()
    local_url = f"http://127.0.0.1:{ACTIVE_PORT}"
    lan_url = f"http://{lan_ip}:{ACTIVE_PORT}"

    server = ThreadingHTTPServer(("0.0.0.0", ACTIVE_PORT), BridgeHandler)
    global wifi_discovery
    wifi_discovery = WifiDiscoveryResponder(http_port=ACTIVE_PORT, udp_port=8766)
    wifi_discovery.start()
    _safe_print("Bt-Bridge is running!")
    _safe_print(f"  Desktop UI: {local_url}")
    _safe_print(f"  Phone UI  : {lan_url}")

    if not headless:
        try:
            _run_native_window(server, local_url, lan_url, use_tray=use_tray)
            return
        except Exception as exc:
            _safe_print(f"Native window unavailable ({exc}); falling back to server mode.")

    if open_browser:
        threading.Timer(0.35, lambda: webbrowser.open(local_url)).start()

    if use_tray and is_frozen():
        try:
            _run_headless_with_tray(server, local_url, lan_url)
            return
        except Exception as exc:
            _safe_print(f"Tray unavailable ({exc}); running headless.")

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        _safe_print("\nStopping Bt-Bridge...")
    finally:
        cleanup()
        server.server_close()


if __name__ == "__main__":
    main()
