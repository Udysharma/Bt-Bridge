<div align="center">

<img src="assets/bt_bridge.png" alt="Bt-Bridge Logo" width="96" height="96" />

# Bt-Bridge (`cpp` branch — Native C++20 Engine)

**Ultra-lightweight native C++20 dual Bluetooth earbud audio bridge for Windows 11.**

Zero Python, zero NumPy, zero PortAudio, zero PowerShell subprocesses — compiles to a **`282 KB`** standalone binary using direct **WASAPI + MMCSS Pro Audio**, **C++/WinRT**, and **WinSock2**.

> Looking for the default **Python + WebView2 Desktop App & Installer** version? Switch to the [`main` branch](https://github.com/Udysharma/Bt-Bridge/tree/main).

[![Windows 11](https://img.shields.io/badge/Platform-Windows%2011%20(x64)-0078D4?style=flat-square&logo=windows)](https://github.com/Udysharma/Bt-Bridge/tree/cpp)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square&logo=cplusplus)](cpp/CMakeLists.txt)
[![Binary Size](https://img.shields.io/badge/Size-282%20KB-2dd4a0?style=flat-square)](#benchmark-vs-python-main)
[![License: MIT](https://img.shields.io/badge/License-MIT-5b8cff?style=flat-square)](LICENSE)

</div>

---

## Benchmark vs Python (`main`)

| Metric | Python (`main`) | Native C++20 (`cpp`) |
| :--- | :---: | :---: |
| **Executable size** | `31.7 MB` | **`282 KB` (`0.28 MB`)** — **113× smaller** |
| **Live server RAM** | PyInstaller + Python + NumPy | **`11.09 MB`** |
| **Ring buffer push+pop** | NumPy / GIL path | **`1.17 µs` / `10.67 ms` audio block** |
| **Audio threads** | PortAudio wrapper | **Direct WASAPI + MMCSS `Pro Audio` priority** |
| **Phone BT receiver** | PowerShell subprocess | **Direct C++/WinRT `AudioPlaybackConnection`** |
| **UDP `8766` Wi-Fi input** | Python socket | **Direct WinSock2 UDP (`BTB1` protocol)** |

Compatible with the same `static/index.html` UI and `Bt-Bridge.apk` Android app on the same Wi-Fi.

## Build & Test (MSVC + CMake + Windows SDK)

```powershell
# Configure & build Release binary
cmd.exe /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" && cmake -S cpp -B cpp\build -G "Visual Studio 18 2026" -A x64 && cmake --build cpp\build --config Release'

# Run full C++20 self-test suite (JSON, DSP, RingBuffer, UDP, WinRT, WASAPI, WiFi Media)
.\cpp\build\Release\bt-bridge-cpp.exe --self-test

# Launch server (serves UI on http://127.0.0.1:8765 and LAN IP for phone remote)
.\cpp\build\Release\bt-bridge-cpp.exe
```

## C++ Source Structure

| File | Purpose |
| :--- | :--- |
| `cpp/CMakeLists.txt` | C++20 MSVC build configuration (links `ole32`, `avrt`, `mmdevapi`, `propsys`, `ws2_32`, `windowsapp`, `shell32`) |
| `cpp/main.cpp` | WinSock2 HTTP/1.1 REST server + `--self-test` suite |
| `cpp/audio_engine.hpp` / `.cpp` | Direct WASAPI loopback capture & multi-output render with MMCSS `Pro Audio` priority |
| `cpp/bt_receiver.hpp` / `.cpp` | Direct C++/WinRT `AudioPlaybackConnection` phone Bluetooth receiver |
| `cpp/wifi_audio_rx.hpp` / `.cpp` | Direct WinSock2 UDP `8766` live PCM receiver (`BTB1` protocol for `Bt-Bridge.apk`) |
| `cpp/dsp.hpp` | Preallocated `DelayRingBuffer` (zero hot-path allocations), resampling, L/R balance & channel mode |
| `cpp/json.hpp` | Minimal zero-dependency JSON parser & serializer |
| `cpp/wifi_media.hpp` | Wi-Fi uploaded media store with byte-range (`206`) seeking |

## License

Licensed under the [MIT License](LICENSE) © 2026 Uday Sharma.
