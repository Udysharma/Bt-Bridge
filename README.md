<div align="center">

<img src="assets/bt_bridge.png" alt="Bt-Bridge Logo" width="96" height="96" />

# Bt-Bridge

**Use two Bluetooth earbuds (same or different brands) at the same time on Windows 11.**

Native desktop app with zero browser redirects, real-time sync delay control, left/right balance, Bluetooth phone audio receiver, and built-in Wi-Fi song streaming.

[![Windows 11](https://img.shields.io/badge/Platform-Windows%2011%20(x64)-0078D4?style=flat-square&logo=windows)](https://github.com/Udysharma/Bt-Bridge/releases/latest)
[![Release](https://img.shields.io/github/v/release/Udysharma/Bt-Bridge?style=flat-square&color=2dd4a0)](https://github.com/Udysharma/Bt-Bridge/releases/latest)
[![License: MIT](https://img.shields.io/badge/License-MIT-5b8cff?style=flat-square)](LICENSE)
[![Python 3.14](https://img.shields.io/badge/Python-3.14-3776AB?style=flat-square&logo=python&logoColor=white)](requirements.txt)

[**Download Windows Installer (`Bt-Bridge-Setup.exe`)**](https://github.com/Udysharma/Bt-Bridge/releases/latest) · [**Portable `.exe`**](https://github.com/Udysharma/Bt-Bridge/releases/latest) · [**Android App (`Bt-Bridge.apk`)**](https://github.com/Udysharma/Bt-Bridge/releases/latest) · [**Report an Issue**](https://github.com/Udysharma/Bt-Bridge/issues)

</div>

---

## Why Bt-Bridge?

Most phones don't support dual Bluetooth audio across different earbud brands, and Windows only sends system audio to **one** output device at a time. **Bt-Bridge** turns your Windows 11 laptop into a clean dual-earbud audio hub — with a native dark-mode desktop window and a phone-friendly remote control over your local Wi-Fi.

```mermaid
flowchart LR
    P["Phone (Optional)<br/>BT Audio or Wi-Fi File"] -->|Bluetooth A2DP Sink<br/>or Wi-Fi Upload| L["Windows 11 Laptop<br/>(Bt-Bridge Desktop App)"]
    L -->|Windows Default<br/>Zero Speaker Bleed| A["Earbud Pair A<br/>(Brand 1)"]
    L -->|WASAPI Loopback<br/>+ Sync Delay & Balance| B["Earbud Pair B<br/>(Brand 2)"]
    P -.->|Phone Remote UI<br/>Same Wi-Fi| L
```

## Features

| Feature | What it does |
| :--- | :--- |
| **Native Desktop App** | Runs in its own sleek dark-mode window (WebView2) — no Chrome/Edge redirect and no console popup |
| **Windows Installer & Tray** | Installs cleanly with Start Menu/Desktop shortcuts, Add/Remove Programs uninstaller, and system tray controls |
| **Dual Bluetooth Earbud Routing** | Captures Windows audio via WASAPI loopback and mirrors it to a second pair (or two pairs via VB-Cable) in real time |
| **Zero Laptop Speaker Bleed** | Set Earbud A as Windows Default & Source — speakers stay completely silent with zero echo |
| **Drift-Bounded Sync Delay** | Per-output delay offset (`0–800 ms`) with quick presets (`0 / 60 / 120 / 180 ms`), fine `-5 / +5 ms` nudge, and **Resync Buffers** |
| **Test Pair & Sync Click** | Plays distinct chimes to identify which physical earbud is Pair A vs Pair B and align them by ear |
| **Balance & Channel Mode** | Independent volume (`0–150%`), mute, **Left / Right balance**, and **Stereo / Mono / Left Only / Right Only** modes |
| **Bluetooth Phone Receiver** | Uses Windows' native WinRT `AudioPlaybackConnection` to stream phone audio straight into your laptop |
| **Wi-Fi Phone Audio Player** | Upload & play `MP3 / M4A / WAV / OGG / FLAC / MP4 / WebM` files from your phone over Wi-Fi (byte-range seeking + synced remote) to cut Bluetooth load from 3 streams → 2 |
| **Phone Remote Control** | Open the LAN URL shown in the header on your phone to tune delay, volume, balance, and playback from the couch |

---

## Install (Recommended)

1. Go to the [**latest release**](https://github.com/Udysharma/Bt-Bridge/releases/latest) and download **`Bt-Bridge-Setup.exe`** *(or grab the standalone portable **`Bt-Bridge.exe`** — no installation required)*.
2. Run **`Bt-Bridge-Setup.exe`** — no Python or admin rights required (uses Windows 11's built-in WebView2 runtime).
3. Launch **Bt-Bridge** from the Start Menu or Desktop shortcut.

> **SmartScreen note:** Because the installer is not EV code-signed yet, Windows SmartScreen may show *"Windows protected your PC"*. Click **More info → Run anyway** (or build it yourself from source below).

---

## Quick Setup Guide

### 1. Pair your Bluetooth devices
Turn **Bluetooth ON** on your laptop and pair:
- **Earbud A** (Brand 1)
- **Earbud B** (Brand 2)
- *(Optional)* Your **phone** if you want to stream phone audio via Bluetooth

### 2. Avoid echo & laptop speaker sound
1. Set **Earbud A** as your **Windows Default Output**.
2. In **Bt-Bridge**, pick **System Audio (Loopback)** → select **Earbud A** as **Source**.
3. Enable **Output 1**, select **Earbud B** (always choose `Headphones (...)`, **not** `Headset (...)`), and click **Start Bridge**.
4. Leave **Output 2** off (Earbud A already gets audio directly from Windows).

### 3. Align both earbuds
1. Click **Test Pair** to confirm which physical pair is which.
2. Click **Play Sync Click** and nudge **Sync Delay Offset (ms)** until both earbuds click together.
   - *Tip:* Put the **slower** earbud on Windows Default (Source) and add delay to the **faster** earbud on Output 1.

### 4. Stream audio from your phone
- **Wi-Fi (fewest dropouts):** Open the **Phone Remote** URL (`http://<laptop-ip>:8765`) on your phone → **Send Song / Audio File**. Disconnect phone Bluetooth so your laptop's Bluetooth chip only handles 2 streams instead of 3.
- **Live Spotify / YouTube / Reels over Wi-Fi:** Install free **AudioRelay** (Android + Windows) on **5 GHz Wi-Fi**, disconnect phone Bluetooth, and let `Bt-Bridge` split both earbuds.
- **Direct Phone Bluetooth:** In Step 1, click **Scan Phones** → select your phone → **Connect Phone**. Set your phone's Bluetooth output to your laptop name.

---

## System Tray

Clicking the window close button (`×`) keeps **Bt-Bridge** running in your **Windows System Tray** so audio doesn't drop. Right-click the tray icon to:
- **Open Bt-Bridge** — bring the window back
- **Copy Phone URL** — copy your LAN remote control URL
- **Quit** — cleanly stop the audio bridge, disconnect phone Bluetooth, and exit

---

## Troubleshooting

<details>
<summary><strong>Audio is choppy or drops out occasionally</strong></summary>

Running 1 incoming phone Bluetooth stream + 2 outgoing earbud streams on a single laptop Bluetooth chip runs 3 audio streams on one radio. Try:
- Switching Wi-Fi to **5 GHz** (2.4 GHz Wi-Fi interferes with Bluetooth)
- Playing music/video directly on the laptop or via the **Wi-Fi Player** / **AudioRelay** and disconnecting phone Bluetooth
</details>

<details>
<summary><strong>Sound is coming out of the laptop speakers too</strong></summary>

Make sure your **Windows Default Output** is set to **Earbud A** (`Headphones (...)`), not `Speakers (Realtek Audio)`, and set Bt-Bridge **Source** to match Earbud A.
</details>

<details>
<summary><strong>Audio sounds muffled or mono</strong></summary>

Pick the **`Headphones (...)`** endpoint instead of **`Headset (...)`** (Hands-Free Telephony profile lowers Bluetooth audio quality).
</details>

<details>
<summary><strong>One earbud lags behind the other</strong></summary>

Different earbuds have different internal radio latencies that Windows cannot read automatically. Use **Play Sync Click** and nudge **Sync Delay Offset** (`-20 / -5 / +5 / +20 ms`), or click **Resync Buffers**. If the pair on Output 1 is already slower than Windows Default, swap which earbud is set as Windows Default.
</details>

<details>
<summary><strong>Want independent delay sliders for BOTH earbuds?</strong></summary>

Install free **VB-Cable**, set `CABLE Input` as Windows Default and Bt-Bridge **Source**, then enable **both** Output 1 and Output 2 for your two earbud pairs.
</details>

---

## Build from Source

```powershell
# 1. Clone and set up venv
git clone https://github.com/Udysharma/Bt-Bridge.git
cd Bt-Bridge
py -3.14 -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r requirements.txt

# 2. Run in dev mode (opens native desktop window)
.\.venv\Scripts\python.exe server.py

# 3. Generate icon & build portable dist\Bt-Bridge.exe
.\.venv\Scripts\python.exe generate_icon.py
.\.venv\Scripts\pyinstaller.exe --noconfirm --clean --onefile --noconsole `
    --name "Bt-Bridge" `
    --icon "assets\bt_bridge.ico" `
    --add-data "static\index.html;static" `
    --add-data "bt_receiver.ps1;." `
    --add-data "assets\bt_bridge.ico;assets" `
    --collect-all pyaudiowpatch `
    --collect-all webview `
    --hidden-import pystray._win32 `
    --hidden-import PIL.Image `
    --hidden-import PIL.ImageDraw `
    --hidden-import PIL.ImageFont `
    server.py

# 4. Build Windows installer release\Bt-Bridge-Setup.exe (requires Inno Setup 6)
iscc installer.iss
```

## Project Structure

| File | Purpose |
| :--- | :--- |
| `server.py` | Local HTTP/JSON server, native WebView2 desktop window, system tray, and single-instance guard |
| `audio_engine.py` | WASAPI loopback multi-output router, resampling, drift-bounded delay buffers, balance & sync click |
| `bt_receiver.ps1` / `bt_receiver.py` | Windows WinRT `AudioPlaybackConnection` helper for phone Bluetooth audio input |
| `wifi_media.py` | Wi-Fi media upload store with HTTP byte-range (`206`) seeking and remote playback sync |
| `static/index.html` | Self-contained dark-mode UI (desktop app + mobile remote) |
| `paths.py` | Resource and writable `config.json` path helper for source and frozen `.exe` runs |
| `generate_icon.py` | Generates `assets/bt_bridge.ico` and `assets/bt_bridge.png` |
| `installer.iss` | Inno Setup 6 script for building `Bt-Bridge-Setup.exe` |

## License

Licensed under the [MIT License](LICENSE) © 2026 Uday Sharma.
