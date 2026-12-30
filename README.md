# NVClip

> **Download:** [**Download NVClip-Setup.exe (Latest Windows Installer)**](https://github.com/shennkie/NVClip/releases/latest/download/NVClip-Setup.exe)  
> Do **not** click the green **Code → Download ZIP** button — that only downloads raw source code, not the app installer. You can also browse all releases at [Releases](https://github.com/shennkie/NVClip/releases/latest).

**NVClip** is a lightweight, standalone Windows gameplay recorder built specifically for **NVIDIA RTX 40 and RTX 50 series GPUs**. It records high-quality AV1 video and separate game, voice chat, and microphone audio tracks with zero game hooks, zero DLL injection, and zero in-game overlays.

## System Requirements

- **OS:** Windows 11 (recommended for per-app audio capture) or Windows 10 64-bit
- **GPU:** NVIDIA GeForce **RTX 40 series** or **RTX 50 series** (hardware AV1 encoder required)
- **Driver:** NVIDIA Game Ready or Studio Driver **570.0 or newer**
- **RAM:** 16 GB or more recommended for longer Instant Replay buffers (kept in RAM so your SSD is not worn out while idle)

## Installing from GitHub Releases

1. Go to this project's **Releases** page on GitHub.
2. Download **`NVClip-Setup.exe`** from the latest release.
3. Run **`NVClip-Setup.exe`** and follow the one-click installer prompts.
   - If the Microsoft Visual C++ Runtime is missing on your PC, the installer adds it automatically.
4. Launch **NVClip** from your Start Menu or Desktop shortcut.

### Windows SmartScreen Notice

Because open-source releases are currently unsigned, Windows Defender SmartScreen may display a blue **"Windows protected your PC"** prompt the first time you run the installer.

- Click **"More info"**, then click **"Run anyway"**.

You can verify the download integrity using the `SHA256SUMS.txt` file attached to each GitHub Release.

## Quick Start

- **Instant Replay:** Turn on **Instant Replay**, pick how many minutes to keep in RAM (1–20 min), and press **F10** (rebindable) whenever something great happens to save the clip instantly.
- **Manual Recording:** Click **Start Recording** / **Stop Recording** to save directly to your clip folder.
- **Default Clip Folder:** `%USERPROFILE%\Videos\NVClip`
- **Settings File:** `%AppData%\NVClip\config.json`
- **Built-in Playback:** Click **Play / Slow-Mo** on any clip in the right-hand rail to scrub frame-by-frame or watch at 0.25x, 0.5x, or 1.0x speed.
- **Auto-Fit:** Click **Auto-Fit** anytime to apply safe quality and buffer settings for your GPU and free RAM.

> **Note:** If a game runs as **Administrator**, Windows may block global hotkeys like F10 while that game is focused. NVClip shows a clear warning when that happens.

## Building from Source (Developers)

Requirements:
- Visual Studio 2022 with **Desktop development with C++** (MSVC x64)
- CMake 3.24+
- Git and PowerShell 5.1+
- 7-Zip (recommended for extracting libmpv)
- Inno Setup 6 (optional, for building `NVClip-Setup.exe`)

```powershell
# 1. Download FFmpeg (LGPL), libmpv (LGPL), and VC++ Redistributable into deps/
.\scripts\fetch_deps.ps1

# 2. Configure & build Release
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel

# 3. Run unit tests
ctest --test-dir build -C Release --output-on-failure
```

The built app is located at `build\Release\NVClip.exe` with all required runtime DLLs copied beside it.
To build the installer locally with Inno Setup 6:

```powershell
& "C:\Program Files (x86)\Inno Setup 6\ISCC.exe" installer\setup.iss
```

## License & Third-Party Libraries

See [THIRD_PARTY_LICENSES.txt](THIRD_PARTY_LICENSES.txt) for license details covering FFmpeg (LGPL v2.1+), libmpv (LGPL v2.1+), Dear ImGui (MIT), nlohmann/json (MIT), nv-codec-headers (MIT), and the Microsoft Visual C++ Redistributable.
