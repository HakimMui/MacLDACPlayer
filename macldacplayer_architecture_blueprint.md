# Project Specification: MacLDACPlayer (macOS Hi-Res LDAC Transmitter)

## 1. Executive Summary & Hardware Feasibility
**MacLDACPlayer** is a native macOS desktop audio player (SwiftUI frontend + C/C++ low-level audio & Bluetooth engine) engineered to bypass macOS's native CoreAudio/IOBluetooth stack (which is strictly locked to AAC and SBC) and stream **24-bit / 96kHz LDAC (up to 990 kbps)** directly to a **Sony WH-1000XM4** headphone.

### Hardware Verification (`VID: 0x0bda`, `PID: 0x8771`)
* **Chipset:** Realtek **RTL8761B / RTL8761BU** (Bluetooth 5.0 Dual-Mode + EDR).
* **Why This Dongle Works:** Unlike standalone USB DAC/Transmitter dongles (which rely on proprietary firmware on the dongle itself), the RTL8761B exposes a raw **USB HCI (Host Controller Interface)** (`Class: 0xE0 Wireless, SubClass: 0x01 RF, Protocol: 0x01 Bluetooth`).
* **Architectural Advantage:** All heavy lifting—FLAC decoding, 24-bit PCM resampling (if needed), Sony LDAC encoding (`libldac`), AVDTP signaling, and RTP packetization—runs on the **Apple Silicon CPU** in user-space. The Orico/Realtek dongle simply acts as a high-speed **2.4 GHz EDR (Enhanced Data Rate, up to 3 Mbps) radio transceiver**, which easily accommodates LDAC's maximum `990 kbps` (~0.99 Mbps) payload overhead.

---

## 2. System Architecture & Data Flow

```text
+-----------------------------------------------------------------------------------+
|                               macOS User-Space App                                |
|                                                                                   |
|  [SwiftUI Frontend] <---> [C Bridging Layer (bridge.h)]                           |
|                                  |                                                |
|                                  v                                                |
|  [Audio Decoder Thread (FFmpeg)] ---> [Lock-Free SPSC PCM RingBuffer (24-bit)]    |
|                                                 |                                 |
|                                                 v (High-Priority Pacing Timer)    |
|                                        [Sony libldac Encoder]                     |
|                                        (128 samples -> LDAC frames)               |
|                                                 |                                 |
|                                                 v                                 |
|                                        [RTP + LDAC Media Packetizer]              |
|                                        (MTU-aware frame packing)                  |
|                                                 |                                 |
|                                                 v                                 |
|                                        [BTstack User-Space Stack]                 |
|                                        (L2CAP / AVDTP / SDP / GAP)                |
+-------------------------------------------------|---------------------------------+
                                                  | (libusb Bulk/Interrupt Endpoints)
                                                  v
+-----------------------------------------------------------------------------------+
|                        macOS Kernel / IOKit USB Passthrough                       |
|                   (Detached from IOUSBHostInterface via libusb)                   |
+-------------------------------------------------|---------------------------------+
                                                  | (USB 1.1 / 2.0 Full Speed 12Mb/s)
                                                  v
+-----------------------------------------------------------------------------------+
|                   Orico Bluetooth 5.0 Dongle (Realtek RTL8761B)                   |
|              [Firmware Patch: rtl8761bu_fw.bin + rtl8761bu_config.bin]            |
|                         2.4 GHz Bluetooth EDR Radio (3 Mbps)                      |
+-------------------------------------------------|---------------------------------+
                                                  | (Wireless A2DP / LDAC 990 kbps)
                                                  v
+-----------------------------------------------------------------------------------+
|                                 Sony WH-1000XM4                                   |
|               (Internal DAC + S-Master HX / DSP -> 40mm Drivers)                 |
+-----------------------------------------------------------------------------------+
```

---

## 3. Low-Level Protocol Specifications

### A. USB & Realtek RTL8761B Initialization (`usb_dongle.c`)
1. **Device Filtering:** Scan `libusb` context specifically for `idVendor == 0x0bda` and `idProduct == 0x8771`.
2. **Kernel Detach:** Call `libusb_set_auto_detach_kernel_driver(dev_handle, 1)` and claim Interface `0` (HCI Commands/Events/ACL Data).
3. **USB Endpoints:**
   * `0x81` (Interrupt IN): HCI Events
   * `0x02` (Bulk OUT): ACL Data TX (Audio packets)
   * `0x82` (Bulk IN): ACL Data RX
   * `0x00` (Control EP0): HCI Commands
4. **Firmware Injection (`btstack_chipset_realtek`):**
   * Read local chip version via `HCI_VSC_READ_ROM_VERSION`.
   * Load `rtl8761bu_fw.bin` and `rtl8761bu_config.bin` into memory, append config to firmware, and fragment into `252-byte` HCI Vendor-Specific Download commands (`Opcode: 0xFC20`).
   * Reset controller (`HCI_RESET`) to activate Bluetooth 5.0 + EDR baseband.

### B. AVDTP Vendor-Specific Codec Negotiation (`a2dp_ldac_src.c`)
During AVDTP `GET_CAPABILITIES` and `SET_CONFIGURATION`, the engine registers a local **Stream End Point (SEP)** with `AVDTP_MEDIA_TYPE_AUDIO` and `AVDTP_CODEC_NON_A2DP`:

| Field | Byte Offset | Value (Hex) | Description |
| :--- | :--- | :--- | :--- |
| **Media Type** | Byte 0 | `0x00` | Audio (`0x00 << 4`) |
| **Media Codec Type** | Byte 1 | `0xFF` | Non-A2DP Vendor Specific |
| **Vendor ID** | Bytes 2–5 | `0x2D, 0x01, 0x00, 0x00` | Sony Corporation (`0x0000012D`, Little Endian) |
| **Codec ID** | Bytes 6–7 | `0xAA, 0x00` | LDAC (`0x00AA`, Little Endian) |
| **Sampling Frequency** | Byte 8 | `0x3F` (Cap) / `0x01` (96k) | Bitmask: `0x20`=44.1k, `0x10`=48k, `0x08`=88.2k, `0x04`=96k |
| **Channel Mode** | Byte 9 | `0x07` (Cap) / `0x01` (Stereo) | Bitmask: `0x04`=Mono, `0x02`=Dual Channel, `0x01`=Stereo |

### C. LDAC Encoding & RTP Media Packet Framing
1. **Encoder Setup (`libldacBT_enc`):**
   * `ldacBT_init_handle_encode(hLdac, mtu, eqmid, cm, fmt, sf)`
   * `mtu`: Negotiated AVDTP L2CAP Output MTU (typically `679` bytes for 2-DH5 EDR packets, or `1021` bytes for 3-DH5).
   * `eqmid`: `LDACBT_EQMID_HQ` (`0` = 990 kbps @ 96kHz / 909 kbps @ 88.2kHz).
   * `fmt`: `LDACBT_SMPL_FMT_S24` (3 bytes per sample, packed) or `LDACBT_SMPL_FMT_S32` (4 bytes per sample, padded).
2. **Frame Accumulation:**
   * At `96kHz` / `88.2kHz`, `libldac` consumes **128 stereo samples** (`1.333 ms` of audio) per encode call.
   * Multiple LDAC encoded frames (typically `2` to `5` frames depending on MTU and bitrate) are packed into a single RTP payload until `frame_size` approaches `MTU - 13` bytes.
3. **RTP + LDAC Header Layout (13 Bytes):**
   * **Bytes 0–11:** Standard 12-byte RTP Header (`V=2, P=0, X=0, CC=0, M=0, PT=96 (0x60)`, Big-Endian `Sequence Number`, Big-Endian `Timestamp` incremented by `128 * frame_count`, `SSRC`).
   * **Byte 12:** **LDAC Media Packet Header** (`0x00 | (frame_count & 0x0F)` — lower 4 bits indicate the number of LDAC frames inside this RTP packet).
   * **Bytes 13+:** Raw concatenated LDAC encoded frames.

### D. Real-Time Audio Pacing & Buffer Management (`audio_decoder.c`)
* **Thread Separation:**
  * **Producer Thread (FFmpeg):** Decodes FLAC/ALAC/WAV into `AV_SAMPLE_FMT_S32` (shifted to 24-bit valid bits) and pushes into a **Lock-Free Single-Producer Single-Consumer (SPSC) RingBuffer** (sized for 2 seconds of 96kHz stereo PCM = `1,536,000` bytes).
  * **Consumer Timer (BTstack RunLoop):** Uses `btstack_run_loop_set_timer` / `mach_absolute_time()` drift-compensated pacing. Every `~5.33 ms` (for 4 frames of 128 samples @ 96kHz), it checks `avdtp_source_stream_send_media_packet` readiness, encodes PCM from the RingBuffer, and dispatches the L2CAP packet.
* **Backpressure Handling:** If the RTL8761B HCI ACL TX buffer queue (`num_completed_packets`) saturates due to RF interference, the engine temporarily steps down `eqmid` from `HQ (990 kbps)` -> `SQ (660 kbps)` via `ldacBT_alter_eqmid_priority()` rather than dropping audio frames.

---

## 4. Directory & File Architecture

```text
MacLDACPlayer/
├── BLUEPRINT.md                  # This architectural specification
├── CMakeLists.txt                # Master build script (libldac + btstack + core_engine)
├── scripts/
│   └── setup_deps.sh             # Automated Homebrew, git clone & Realtek firmware fetcher
├── third_party/
│   ├── btstack/                  # bluekitchen/btstack (User-space Bluetooth stack)
│   ├── ldacBT/                   # EHfive/ldacBT (Sony AOSP libldac CMake wrapper)
│   └── realtek_fw/
│       ├── rtl8761bu_fw.bin      # Realtek RTL8761B patch binary
│       └── rtl8761bu_config.bin  # Realtek RTL8761B RF/UART config binary
├── core_engine/                  # C/C++ Low-Level Audio & Bluetooth Engine
│   ├── btstack_config.h          # BTstack compile-time flags (ENABLE_AVDTP_SOURCE, etc.)
│   ├── usb_dongle.c              # libusb VID:PID claimer & Realtek chipset boot
│   ├── a2dp_ldac_src.c           # GAP pairing, SDP, AVDTP LDAC SEP & RTP streamer
│   ├── audio_decoder.c           # FFmpeg decoder + SPSC lock-free ringbuffer
│   ├── engine_main.c             # Engine lifecycle, state machine & callbacks
│   └── bridge.h                  # Pure C ABI exposed to SwiftUI via Bridging Header
└── ui_macos/                     # Native macOS SwiftUI Application
    ├── MacLDACApp.swift          # App entry point & lifecycle cleanup
    ├── EngineBridge.swift        # ObservableObject wrapping bridge.h C callbacks
    ├── ContentView.swift         # Main split-view layout (Devices + Player)
    ├── DongleSidebarView.swift   # RTL8761B status, BT scan list, WH-1000XM4 connect
    └── PlayerMainView.swift      # Playlist, FLAC metadata, Telemetry HUD, EQMID picker
```

---

## 5. Master `CMakeLists.txt` Blueprint

```cmake
cmake_minimum_required(VERSION 3.20)
project(MacLDACPlayer C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_OSX_ARCHITECTURES "arm64")

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED libusb-1.0)
pkg_check_modules(FFMPEG REQUIRED libavformat libavcodec libavutil libswresample)

# 1. Build libldac (Sony LDAC Encoder)
add_subdirectory(third_party/ldacBT)

# 2. Gather BTstack Core + Classic + AVDTP + Libusb Transport + Realtek Chipset
set(BTSTACK_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/btstack)
file(GLOB BTSTACK_SRC
    "${BTSTACK_ROOT}/src/*.c"
    "${BTSTACK_ROOT}/src/classic/*.c"
    "${BTSTACK_ROOT}/platform/posix/*.c"
    "${BTSTACK_ROOT}/platform/libusb/*.c"
    "${BTSTACK_ROOT}/chipset/realtek/*.c"
)
# Exclude unused platform files if any conflict
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*btstack_stdin_posix\\.c$")

include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/core_engine
    ${BTSTACK_ROOT}/src
    ${BTSTACK_ROOT}/src/classic
    ${BTSTACK_ROOT}/platform/posix
    ${BTSTACK_ROOT}/platform/libusb
    ${BTSTACK_ROOT}/chipset/realtek
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ldacBT/inc
    ${LIBUSB_INCLUDE_DIRS}
    ${FFMPEG_INCLUDE_DIRS}
)

# 3. Core Static Library (for SwiftUI App)
add_library(ldac_core STATIC
    ${BTSTACK_SRC}
    core_engine/usb_dongle.c
    core_engine/a2dp_ldac_src.c
    core_engine/audio_decoder.c
    core_engine/engine_main.c
)

target_link_libraries(ldac_core
    ldacBT_enc
    ${LIBUSB_LIBRARIES}
    ${FFMPEG_LIBRARIES}
    "-framework CoreFoundation"
    "-framework IOKit"
)

# 4. Headless CLI Test Binary (Phase 2 Verification)
add_executable(ldac_cli_test
    core_engine/cli_test_main.c
)
target_link_libraries(ldac_cli_test ldac_core)
```

---

## 6. C-to-Swift Bridging Interface (`core_engine/bridge.h`)

```c
#ifndef BRIDGE_H
#define BRIDGE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LDAC_QUALITY_HQ_990 = 0, // 990 kbps (96kHz) / 909 kbps (88.2kHz)
    LDAC_QUALITY_SQ_660 = 1, // 660 kbps (96kHz) / 606 kbps (88.2kHz)
    LDAC_QUALITY_MQ_330 = 2, // 330 kbps (96kHz) / 303 kbps (88.2kHz)
    LDAC_QUALITY_ABR    = 3  // Adaptive Bitrate
} ldac_quality_t;

typedef enum {
    ENGINE_STATE_IDLE = 0,
    ENGINE_STATE_DONGLE_READY,
    ENGINE_STATE_SCANNING,
    ENGINE_STATE_CONNECTING,
    ENGINE_STATE_CONNECTED_READY,
    ENGINE_STATE_STREAMING,
    ENGINE_STATE_ERROR
} engine_state_t;

typedef struct {
    char mac_addr[18];
    char name[128];
    int8_t rssi;
    bool is_paired;
} bt_device_info_t;

typedef struct {
    uint32_t sample_rate;     // e.g., 96000
    uint8_t bit_depth;        // e.g., 24
    uint32_t active_bitrate;  // e.g., 990000
    uint64_t position_ms;
    uint64_t duration_ms;
    uint32_t buffer_fill_pct; // RingBuffer health (0-100%)
} stream_telemetry_t;

// Callbacks invoked from C engine -> Swift UI
typedef void (*on_state_changed_cb)(engine_state_t state, const char* message);
typedef void (*on_device_found_cb)(bt_device_info_t device);
typedef void (*on_telemetry_cb)(stream_telemetry_t telemetry);

// Lifecycle & Dongle Control
bool engine_init(const char* fw_dir_path, on_state_changed_cb state_cb, on_device_found_cb dev_cb, on_telemetry_cb tel_cb);
void engine_shutdown(void);

// Bluetooth GAP / A2DP Control
void bt_start_scan(void);
void bt_stop_scan(void);
void bt_connect_device(const char* mac_addr);
void bt_disconnect_device(void);

// Audio Playback & LDAC Quality Control
bool audio_load_file(const char* file_path);
void audio_play(void);
void audio_pause(void);
void audio_seek(uint64_t position_ms);
void audio_set_ldac_quality(ldac_quality_t quality);

#ifdef __cplusplus
}
#endif
#endif // BRIDGE_H
```

---

## 7. Detailed Implementation Roadmap

### Phase 1: Environment, Dependencies & Realtek Firmware Setup
1. Execute `scripts/setup_deps.sh`:
   * Install `cmake`, `pkg-config`, `libusb`, and `ffmpeg` via Homebrew.
   * Clone `bluekitchen/btstack` and `EHfive/ldacBT` into `third_party/`.
   * Fetch `rtl8761bu_fw.bin` and `rtl8761bu_config.bin` from `linux-firmware` git repository into `third_party/realtek_fw/`.
2. Verify dongle presence via `system_profiler SPUSBDataType` confirming `0x0bda:0x8771` is enumerated.

### Phase 2: Headless CLI Verification (`ldac_cli_test`)
1. Implement `core_engine/btstack_config.h` enabling `ENABLE_CLASSIC`, `ENABLE_AVDTP_SOURCE`, `ENABLE_LOG_INFO`, `HAVE_POSIX_FILE_IO`, and `NVM_NUM_LINK_KEYS 16`.
2. Implement `usb_dongle.c` + `a2dp_ldac_src.c` to:
   * Claim `0x0bda:0x8771` via `libusb` and upload Realtek firmware.
   * Discover **Sony WH-1000XM4** (in pairing mode), complete SSP (Secure Simple Pairing), and save Link Keys to `/tmp/macldac_tlv.db` so subsequent connections are instant without re-pairing.
   * Open AVDTP signaling & media channels with Codec `0x0000012D : 0x00AA` (`96kHz`, `Stereo`, `990kbps`).
3. Run `sudo ./build/ldac_cli_test /path/to/test_96khz_24bit.flac` and verify audio playback on WH-1000XM4.

### Phase 3: Native macOS SwiftUI Application (`ui_macos/`)
1. Generate an Xcode macOS App project (`MacLDACPlayer.xcodeproj`) linking `libldac_core.a` and setting `Objective-C Bridging Header` to `core_engine/bridge.h`.
2. Disable App Sandbox (`com.apple.security.app-sandbox = NO`) in `.entitlements` so the app can directly access `libusb` IOKit USB interfaces without sandbox restrictions.
3. Build the SwiftUI views:
   * **Header HUD:** Live codec badge (`LDAC • 24-bit / 96.0 kHz • 990 kbps`) + RingBuffer health bar.
   * **Dongle & Device Drawer:** Displays RTL8761B firmware status, nearby Bluetooth audio sinks, and one-click connect to saved WH-1000XM4.
   * **Hi-Res Track Queue:** Supports drag-and-drop `.flac`, `.wav`, `.alac`, `.aiff`, `.dsf`, `.dff` files with native sample rate detection.

---

## 9. Extended Features: Sony MDR v1 RFCOMM DSP, Battery & Multipoint Telemetry
* **Persistent Link Keys (`usb_dongle.c`):** Uses `btstack_tlv_posix` at `~/Library/Application Support/MacLDACPlayer/btstack_<MAC>.tlv` with SSP Just Works (`IO_CAPABILITY_NO_INPUT_NO_OUTPUT`) and `bt_forget_device` support.
* **Multipoint Auto-Detection (`a2dp_ldac_src.c`):** Inspects AVDTP `GET_ALL_CAPABILITIES` for Sony LDAC (`0x0000012D:0x00AA`). If missing while connected to WH-1000XM4, sets `multipoint_warning = true` in `stream_telemetry_t`.
* **Sony MDR v1 over RFCOMM (`sony_mdr.c`):** Queries SDP for UUID `96CC203E-5068-46AD-B32D-E316F5E069BA` upon connection, runs `300ms` init retry handshake (`0x00 0x00`), and exposes live **Battery % / Charging**, **6-Band Hardware EQ + Clear Bass (`-10..+10`)**, and **ANC / Wind Reduction / Ambient Sound (`1..20` + Voice Focus)** controls.

---

## 8. Crucial macOS Operational Notes & Edge Cases
1. **macOS Native Bluetooth Isolation:** Before connecting from `MacLDACPlayer`, ensure the **Sony WH-1000XM4** is **not connected** in macOS's native System Settings > Bluetooth menu. If macOS's internal Broadcom/Apple Bluetooth chip connects to the XM4 first, it will lock the headset into AAC mode.
2. **USB Kernel Driver Detachment:** If `libusb_claim_interface` returns `LIBUSB_ERROR_ACCESS` on macOS Ventura/Sonoma/Sequoia, run the binary with `sudo` during development. For non-root GUI execution, ensure `IOBluetooth` does not grab `0x0bda:0x8771` (macOS natively ignores secondary USB Bluetooth dongles unless forced via `nvram bluetoothHostControllerSwitchBehavior`, which leaves `0x0bda:0x8771` free for `libusb`!).
3. **RF Interference & 990 kbps Stability:** USB 3.0 ports on MacBooks emit 2.4 GHz broadband noise that can degrade mini Bluetooth dongle range. Use a short **USB-C to USB-A 2.0 adapter/extension** (15–30 cm) to keep the Orico RTL8761B dongle clear of the MacBook chassis for rock-solid `990 kbps` streaming.