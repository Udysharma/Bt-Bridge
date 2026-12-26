# Bt-Bridge

Use **two Bluetooth earbuds (same or different brands)** at the same time on Windows 11 using your laptop as an audio bridge — with **zero laptop speaker bleed**, **independent volume/balance/sync delay**, **Bluetooth phone audio receiver**, and **Wi-Fi phone song playback**.

## Download & Run (No Python Needed)
Download `Bt-Bridge.exe` from the [Releases](https://github.com/Udysharma/Bt-Bridge/releases) page and double-click it:
- Opens `http://localhost:8765` in your browser automatically
- Runs cleanly in the **Windows System Tray** (`Open Bt-Bridge`, `Copy Phone URL`, `Quit`)
- Prints/shows your **Phone Remote** LAN URL (`http://<laptop-ip>:8765`) for controlling delay, balance, volume, and Wi-Fi playback from your phone

## Run from Source
```powershell
py -3.14 -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r requirements.txt
.\.venv\Scripts\python.exe server.py
```
Or double-click `run.bat`.

## Quick Setup (Zero Echo, Silent Laptop Speakers)
1. Turn **Bluetooth ON** and pair **Earbud A**, **Earbud B** (and optionally your **Phone**).
2. **Audio from your laptop or phone:**
   - **Wi-Fi (recommended, cuts Bluetooth drops):** Open the Phone Remote URL on your phone → **Send Song / Audio File** (keep `http://localhost:8765` open on your laptop). Disconnect phone Bluetooth so Bluetooth only carries the 2 earbud streams.
   - **Live Spotify / YouTube / Reels over Wi-Fi:** Use free **AudioRelay** (Android + Windows) on 5 GHz Wi-Fi, disconnect phone Bluetooth, and let `Bt-Bridge` split both earbuds.
   - **Direct Phone Bluetooth:** In Step 1, click **Scan Phones** → select your phone → **Connect Phone** (uses Windows' native WinRT `AudioPlaybackConnection`).
3. **Bridge to both earbuds:**
   - Set **Earbud A** as your **Windows Default Output** and as **Source** (`System Audio (Loopback)`) so laptop speakers stay silent and Earbud A has zero echo.
   - Enable **Output 1**, select **Earbud B** (`Headphones (...)`, not `Headset (...)`), and click **Start Bridge**.
   - Use **Test Pair**, **Play Sync Click**, **Resync Buffers**, **Sync Delay Offset (ms)**, and **Left / Right Balance / Channel Mode** to align both pairs.

## Build the Windows `.exe`
```powershell
.\.venv\Scripts\python.exe generate_icon.py
.\.venv\Scripts\pyinstaller.exe --noconfirm --clean --onefile --noconsole `
    --name "Bt-Bridge" `
    --icon "assets\bt_bridge.ico" `
    --add-data "static\index.html;static" `
    --add-data "bt_receiver.ps1;." `
    --add-data "assets\bt_bridge.ico;assets" `
    --collect-all pyaudiowpatch `
    --hidden-import pystray._win32 `
    --hidden-import PIL.Image `
    --hidden-import PIL.ImageDraw `
    --hidden-import PIL.ImageFont `
    server.py
```

## Files
- `audio_engine.py` — WASAPI loopback multi-output router with linear resampling, drift-bounded delay ring buffers, per-output balance & channel mode, and sync click test
- `bt_receiver.ps1` / `bt_receiver.py` — WinRT `AudioPlaybackConnection` helper for receiving Bluetooth audio from a paired phone
- `wifi_media.py` — Uploaded Wi-Fi media manager with HTTP byte-range (`206`) seeking and remote playback sync
- `server.py` — Stdlib `ThreadingHTTPServer`, JSON API, single-instance guard, and Windows system tray integration
- `static/index.html` — Self-contained dark-mode control UI (desktop + phone remote)
- `paths.py` — Resource & writable config path helper for source and frozen PyInstaller runs
- `generate_icon.py` — Generates `assets/bt_bridge.ico`
