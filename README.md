# MacLDACPlayer

**Native macOS Hi-Res LDAC (24-bit / 96 kHz, up to 990 kbps) Bluetooth Transmitter, Audiophile Music Player & Sony WH-1000XM4 Hardware DSP Controller.**

macOS natively limits Bluetooth audio to AAC (~256 kbps) and SBC. **MacLDACPlayer** bypasses macOS `IOBluetooth` and CoreAudio's Bluetooth stack completely by claiming a Realtek RTL8761BU USB Bluetooth dongle directly in user-space (`libusb` + `BlueKitchen BTstack` + `AOSP libldac`) — **without `sudo`**.

> **Headphone Compatibility Note:**  
> This project was **specifically developed, tuned, and reverse-engineered around the Sony WH-1000XM4** (including full native hardware DSP control). However, the core **24-bit / 96 kHz LDAC (up to 990 kbps)** transmitter, Hi-Res FLAC/DSD player, macOS System Audio virtual output, and AVRCP volume/media controls **work with any LDAC-capable Bluetooth headphone, earbud, or Bluetooth DAC** (e.g., Sony WH/WF series, Technics, Sennheiser, Soundcore, Edifier, FiiO BTR, Qudelix-5K, etc.).  
> *(For non-WH-1000XM4 devices, simply ignore the **Sony XM4 DSP** tab; note that the macOS virtual output device currently uses the label `WH-1000XM4 (LDAC)` even when streaming to other LDAC headphones.)*

---

## Key Features

- **True 24-bit / 96 kHz LDAC (up to 990 kbps HQ):**
  - Direct A2DP Source with Sony LDAC vendor-specific SEP (`Vendor ID: 0x0000012D`, `Codec ID: 0x00AA`).
  - Sample-accurate `mach_absolute_time()` pacing (`5.333 ms` per RTP packet), real-time `990k HQ / 660k SQ / 330k MQ / ABR Auto` switching, and live `Pkts/s`, `Stalls`, `Drop`, and Multipoint detection.
  - Bluetooth Master-role lock, Sniff/Page-Scan suppression during streaming, Anti-App Nap (`latencyCritical`), and macOS Real-Time thread scheduling (`THREAD_TIME_CONSTRAINT_POLICY`) for smooth 990 kbps playback.
- **Dual-Mode Audio Pipeline:**
  - **Hi-Res Player:** Native FLAC, DSD (`.dsf`/`.dff` DSD64/128/256), ALAC, WAV, AIFF, MP3, OGG, OPUS via FFmpeg. Includes **Tracks & Albums Grid view**, Retina 320px cover art (embedded + folder fallback), recursive **Add Folder**, Artist/Album sorting, live search, Shuffle/Repeat, keyboard shortcuts, Auto-Next, and automatic playlist persistence.
  - **System Audio → LDAC 990 kbps:** Custom CoreAudio HAL Virtual Output Driver (`WH-1000XM4 (LDAC)`, 96 kHz / 32-bit Float, lock-free unity-gain pass-through) recognized by **Apple Music Hi-Res Lossless**, Tidal, Spotify, and YouTube.
- **3-Way Hardware Volume Sync & Touch Controls (AVRCP 1.4+):**
  - macOS Keyboard Volume Keys / Control Center ↔ MacLDACPlayer Slider ↔ Headphone Internal Amplifier (`0–127`), keeping PCM at 100% unity gain with zero double attenuation.
  - Headphone touch/media controls (Play/Pause, Next/Prev, Volume Up/Down) work in both Hi-Res Player and System Audio modes.
- **Native Sony WH-1000XM4 Hardware DSP Control (MDR v1 RFCOMM):**
  - **Real Hardware 6-Band EQ + Clear Bass** (`58 01 FF 06 ...`) — writes directly to the WH-1000XM4 QN1 DSP & EEPROM (zero software EQ on Mac; persists across devices including Sony Sound Connect on iOS/Android).
  - **ANC / Wind Reduction / Ambient Sound (1–20 + Focus on Voice)** & **NC Optimizer Calibration Trigger** (`88 02 01`).
  - **DSEE Extreme™ Toggle** (`E8 02`) + **Real-Time Hardware DSP Indicator** (`14 00 → 15/17`), **Battery %**, and **Firmware Version** (`02 02 → 03 02`).

---

## Requirements

- **macOS 14.2+** (tested on Apple Silicon `arm64`)
- **Realtek RTL8761BU** USB Bluetooth 5.0/5.3 Dongle (`VID: 0x0bda`, `PID: 0x8771`)
- **Any LDAC-capable Bluetooth headphone / DAC** (built & verified on **Sony WH-1000XM4**; Multipoint must be OFF on WH-1000XM4 to expose LDAC)
- *(For building from source only)* Homebrew packages: `cmake`, `libusb`, `ffmpeg`

---

## Quick Start

### Option 1: Prebuilt App (Recommended)
Download the latest standalone `.zip` from [Releases](https://github.com/HakimMui/MacLDACPlayer/releases) (no Homebrew required), move `MacLDACPlayer.app` to `/Applications`, and run once if Gatekeeper blocks it:

```bash
xattr -cr /Applications/MacLDACPlayer.app
```

### Option 2: Build from Source

```bash
# 1. Install build dependencies (Homebrew)
brew install cmake libusb ffmpeg

# 2. Fetch BTstack, AOSP libldac, and Realtek RTL8761BU firmware
./scripts/setup_deps.sh

# 3. Build C Core Engine, CoreAudio HAL Driver, and standalone MacLDACPlayer.app
./scripts/build_app.sh

# 4. Launch MacLDACPlayer
open build/MacLDACPlayer.app
```

> To enable macOS **System Audio → LDAC**, open the **System Audio** tab inside the app and click **Install Virtual Output** (installs `MacLDACAudio.driver` into `/Library/Audio/Plug-Ins/HAL/`).
