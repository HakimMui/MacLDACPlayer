# MacLDACPlayer — Technical Summary, Milestones & Sony WH-1000XM4 Reverse Engineering Log

> **Target Platform:** macOS (Apple Silicon `arm64`, macOS 14.2+ / verified on macOS 27.0.1)  
> **USB Hardware:** Realtek RTL8761BU Bluetooth 5.0/5.3 USB Dongle (`VID: 0x0bda`, `PID: 0x8771`, local BD_ADDR `8C:88:2B:20:48:CD`)  
> **Target Headphone:** Sony WH-1000XM4 (`14:3F:A6:A9:A5:42`)  
> **Repository Root:** `/Users/hakim/Documents/Project/ldac_mac`

---

## 1. Ringkasan Arsitektur & Pencapaian Utama

**MacLDACPlayer** adalah aplikasi transmitter audio Hi-Res **LDAC (24-bit / 96 kHz, hingga 990 kbps)** + pemutar musik lokal audiophile native macOS yang **100% mem-bypass keterbatasan Bluetooth bawaan macOS (IOBluetooth / CoreAudio AAC-only)** dengan mengambil alih dongle USB Bluetooth Realtek RTL8761BU langsung di user-space via `libusb` + `BlueKitchen BTstack` + `AOSP libldac`.

### A. Core C Engine (`core_engine/`)
1. **Direct USB HCI Bypass (Tanpa `sudo`!)** — `usb_dongle.c`, `engine_main.c`
   - Mengklaim dongle Realtek RTL8761BU langsung di user-space menggunakan `libusb` + BTstack `hci_transport_h2_libusb`.
   - Auto-load firmware & config patch Realtek (`rtl8761bu_fw`, `rtl8761bu_config`) saat boot.
   - Mode `gap_discoverable_control(0)` agar dongle tidak nongol mengganggu di menu Nearby Devices Mac/HP sekitar, namun tetap mendukung auto-reconnect penuh.
2. **A2DP Source + Sony LDAC Vendor-Specific SEP** — `a2dp_ldac_src.c`
   - Negosiasi AVDTP langsung ke codec LDAC (`Vendor ID: 0x0000012D`, `Codec ID: 0x00AA`), selalu dikunci di **24-bit / 96.0 kHz Stereo (`990 kbps HQ`, `188 pkt/s`)** seperti default Android/Xperia agar lagu Hi-Res 96 kHz & DSD tidak pernah di-downsample ke 44.1 kHz.
   - **Sample-Accurate Wall-Clock Pacing:** Menggunakan `mach_absolute_time()` (`5.333 ms` per paket RTP 2-frame = 512 sampel @ 96 kHz) untuk transmisi bebas jitter & bebas *fast-forward*.
   - **Real-Time Bitrate & Closed-Loop ABR Auto:** Mendukung pergantian live `990k HQ`, `660k SQ`, `330k MQ`, dan `ABR Auto` (terverifikasi turun ke 492k/330k saat dibawa jauh lalu otomatis naik kembali ke 660k → 990k saat dekat).
   - **Real-Time Link Telemetry:** Menampilkan kecepatan paket live (`Pkts: 188/s`), `Stalls` & `Drop` dalam jendela rolling 5 detik terakhir, serta deteksi otomatis **WH-1000XM4 Multipoint** (`CODEC: LDAC BLOCKED`) jika LDAC disembunyikan oleh headset.
3. **Hi-Res Audio Decoder & 100% Pure PCM Pipeline** — `audio_decoder.c`
   - Mendukung **FLAC, ALAC, WAV, AIFF, MP3, AAC, OGG, OPUS**, dan **DSD Native (`.dsf` / `.dff` DSD64 / DSD128 / DSD256)** via FFmpeg (`libavformat`, `libavcodec`, `libswresample`) → `S32_LE` PCM.
   - **Zero Software EQ / 100% Pure Bit-Perfect PCM Path:** Seluruh EQ & Clear Bass dikerjakan murni di **chip DSP hardware QN1 milik Sony WH-1000XM4**; jalur PCM di Mac tidak disentuh oleh EQ software dan berjalan di unity gain (`1.0`).
   - **Fast Metadata & Cover Art Probing:** Fungsi ringan `audio_probe_file_metadata()` dan `audio_extract_cover_art()` (`AV_DISPOSITION_ATTACHED_PIC`) membaca judul, artis, album, format asli (`16b/44.1k`, `24b/96.0k`, `DSD128`), durasi, dan sampul album di background tanpa mengganggu playback aktif.
   - **Lock-Free 2 MB SPSC RingBuffer** (mode 2 MB anti-macet untuk FLAC/DSD; mode *low-latency* 100 ms anti-delay-bengkak untuk System Audio).
4. **CoreAudio Virtual Output Driver v3 (`WH-1000XM4 (LDAC)`)** — `hal_driver/MacLDACAudioDriver.c`
   - Driver HAL CoreAudio (`MacLDACAudio.driver`, v3) yang memunculkan **`WH-1000XM4 (LDAC)`** langsung di **macOS Control Center → Sound → Output** (`96.000 Hz / 32-bit Float`).
   - **Apple Music Hi-Res Lossless Ready:** Dikenali Apple Music macOS sebagai output DAC 96 kHz native, sehingga Apple Music Lossless/Hi-Res Lossless, Tidal, Spotify, dan YouTube mengalir digital via RAM loopback (`gain = 1.0f` bit-perfect pass-through) langsung ke **LDAC 990 kbps**.
5. **AVRCP Touch Controls & 3-Way Hardware Volume Sync** — `a2dp_ldac_src.c`, `EngineBridge.swift`, `SystemAudioTap.swift`
   - Mendaftarkan dua SDP record: **AVRCP Target** (`Player/Recorder`) + **AVRCP Controller** (`Monitor/Amplifier`).
   - **Touch Control WH-1000XM4:** Double-tap (Play/Pause) & Swipe Depan/Belakang (Next/Prev) mengontrol playlist lokal di mode `Hi-Res Player`, **dan** meneruskan macOS Media Keys di mode `System Audio` (YouTube / Spotify / Apple Music).
   - **Sinkronisasi Volume 3 Arah (`XX% HW`):** **Tombol Volume Keyboard Mac / Control Center ↔ Slider MacLDACPlayer ↔ Amplifier Internal WH-1000XM4 (`0–127`)** — nol *double attenuation* dan PCM tetap 100% unity gain!
6. **Native SwiftUI macOS App (`ui_macos/`)**
   - **Tab 1 — `Hi-Res Player` (Audiophile Library & Player):**
     - **Album Cover Art Retina (320 px):** Embedded art + fallback `cover.jpg` / `folder.jpg` / `front.jpg` di kartu Now Playing, thumbnail Queue, dan Grid Album.
     - **Mode `Tracks` & `Albums` Grid View:** Tampilan grid cover album dengan drill-down isi album (`← Albums`, total durasi, **`Play Album`**, **`Remove Album`** via tombol trash & klik kanan).
     - **Add Folder (Rekursif) + Drag & Drop Folder/File + Auto-Save/Restore Playlist** di `UserDefaults`.
     - **Sorting (`Artist / Album`, `Album`, `Title`, `File Name`) + Live Search Bar + Context Menu** (*Play Now*, *Reveal in Finder*, *Remove*).
     - **Auto-Next Track, Shuffle, Repeat (`Off` / `All` / `One`) + Keyboard Shortcuts** (`Space`, `←`/`→` seek ±10s, `⌘←`/`⌘→` Prev/Next).
   - **Tab 2 — `System Audio`:** Bridge output virtual macOS + live input level meter + installer/updater driver 1-klik.
   - **Tab 3 — `Sony XM4 DSP`:** Kontrol 100% hardware Sony (ANC/Wind/Ambient, **Run NC Optimizer**, **DSEE Extreme** + indikator DSP real-time, **6-Band Hardware EQ + Clear Bass**, **Firmware Version**, & **Battery %**).
   - **Anti-App Nap & Real-Time QoS:** `ProcessInfo.beginActivity([.userInitiated, .latencyCritical, .idleSystemSleepDisabled])` + `NSAppSleepDisabled = true` + `QOS_CLASS_USER_INTERACTIVE` agar 990 kbps tidak pernah putus-putus saat diminimize atau di background.

---

## 2. Hasil Reverse Engineering Protokol Sony WH-1000XM4 (Live Wire Verified)

Seluruh komunikasi kontrol hardware WH-1000XM4 berjalan paralel dengan A2DP melalui **RFCOMM Sony MDR v1** (`UUID128: 96CC203E-5068-46AD-B32D-E316F5E069BA`) dan dicatat live di `/tmp/macldac_mdr.log`.

### A. Framing & Transport MDR v1
- **Delimiters:** Start `0x3E` (`>`), End `0x3C` (`<`), Escape `0x3D` (`=` diikuti `byte ^ 0x10` untuk byte `0x3C`, `0x3D`, `0x3E`).
- **Header (6 byte sebelum payload):** `[DataType(1)] [SeqNum(1)] [PayloadLen_BE(4)] [Payload...] [Checksum(1)]`
  - `DataType`: `0x0C` = `DATA_MDR` (Command), `0x01` = `ACK`.
  - `SeqNum`: Bergantian `0x00` ↔ `0x01`. Saat menerima `RX ACK (seq)`, sinkronkan `g_mdr.tx_seq = seq & 1u` agar urutan TX selalu selaras dengan yang diharapkan headset.
  - `Checksum`: 8-bit sum (`sum & 0xFF`) dari seluruh byte header + payload (sebelum escaping).

### B. 3-Step Handshake Wajib (Terverifikasi di WH-1000XM4)
1. **Protocol Info:** TX `00 00` → RX `01 00 70 00`
2. **Capability:** TX `02 00` → RX `03 00 2B 11 <ASCII MAC>`
3. **Support Function List:** TX `06 00` → RX `07 00 16 71 62 F5 81 51 A1 E1 E2 D2 F6 D1 F4 F3 39 12 13 11 30 C1 14 22 21`
   - *Catatan:* Paket pertama setelah RFCOMM terbuka sering di-drop; retry timer setiap ~300 ms sampai `0x01` diterima.

### C. Peta Command MDR v1 yang Terverifikasi 100% Live pada WH-1000XM4

| Fitur | TX Command (Mac → XM4) | RX Response / Notify (XM4 → Mac) | Status & Temuan Penting |
| :--- | :--- | :--- | :--- |
| **Firmware Version** | `02 02` | `03 02 <len> <ASCII>` | **Work** — membaca string versi firmware hardware XM4. |
| **Battery Level** | `10 00` | `11 00 <pct> <charging>` (contoh: `11 00 64 00` = 100%) | **100% Work** (juga push otomatis via `0x13`). |
| **ANC / Ambient Read** | `66 02` | `67 02 <eff> 02 <mode> <asm_type> <voice> <lvl>` | **100% Work** (format 8-byte XM4). |
| **ANC / Ambient Write** | `68 02 <eff> 02 <mode> <asm_type> <voice> <lvl>` | `69 02 ...` | **100% Work:**<br>• NC: `68 02 11 02 02 01 00 00`<br>• Wind: `68 02 11 02 01 01 00 00`<br>• Ambient: `68 02 11 02 00 <01/02> <voice> <1..20>`<br>• Off: `68 02 00 02 02 01 00 00` |
| **NC Optimizer Trigger** | `88 02 01` | `87 ...` / `89 ...` | **Work** — memicu kalibrasi akustik & tekanan barometrik QN1 (`0x62`). |
| **DSEE Extreme Setting** | GET: `E6 02`<br>SET: `E8 02 <type> <00\|01>` | `E7 02 00 <00\|01>`<br>`E9 02 00 <00\|01>` | **100% Work!**<br>⚠️ **Temuan:** Sub-byte `0x01` (`E6 01` / `E8 01`) adalah `CONNECTION_MODE`, **BUKAN** DSEE! DSEE adalah sub-byte **`0x02`** (`UPSCALING_EFFECT`) 4-byte. |
| **DSEE Real-Time DSP Indicator** | GET: `14 00` | `15 00 02 <00\|02>`<br>`17 00 02 <00\|02>` | **100% Work!**<br>Status asli langsung dari chip DSP XM4 (`0x00` = OFF, `0x02` = ACTIVE). |
| **Hardware EQ Read** | `56 01` | `57 01 A0 06 <b0> <b1> <b2> <b3> <b4> <b5>`<br>(bias `+10`, urutan: `ClearBass, 400, 1k, 2.5k, 6.3k, 16k`) | **100% Work** — membaca kurva EQ & Clear Bass asli dari memori XM4. |
| **Hardware EQ Write** | `58 01 FF 06 <b0> <b1> <b2> <b3> <b4> <b5>` | Tersimpan langsung di EEPROM & chip DSP QN1 WH-1000XM4! | **100% Work (Terverifikasi sinkron di app Sony iPhone!)**<br>🔑 **Kunci Breakthrough:** Byte ke-3 **WAJIB `0xFF` (`UNSPECIFIED`)** saat menulis 6 band custom! Mengirim `0xA0` atau `0xA1` dengan 6 band akan diabaikan oleh firmware XM4 (`0xA0`/`0xA1` hanya dipakai dengan `0` band `58 01 A0 00` untuk berpindah slot preset). |

---

## 3. Temuan Teknis & Bug Penting yang Sudah Dipecahkan

1. **Kunci Byte `0xFF` untuk Hardware EQ WH-1000XM4:** `58 01 FF 06 <6 bands>` menulis langsung ke chip DSP QN1 & tersimpan permanen di memori headset (sinkron dengan app Sony Sound Connect di iPhone).
2. **Bitmask Sample Rate LDAC 96 kHz:** Di spesifikasi AVDTP LDAC, `96 kHz` adalah **`0x04`**, bukan `0x01` (`0x01` = 192 kHz).
3. **Realtek RTL8761BU Firmware & Pointer Lifetime di BTstack:** `btstack_chipset_realtek.c` membuka file **tanpa ekstensi `.bin`** (`rtl8761bu_fw` & `rtl8761bu_config`) dan menyimpan raw `const char *` tanpa copy → wajib simpan di buffer statis.
4. **BTstack AVRCP Assert Crashes (`SIGABRT`):** Wajib mendaftarkan handler untuk ketiganya: `avrcp`, `avrcp_controller`, dan `avrcp_target`.
5. **CoreAudio HAL Virtual Driver & Async Sample Rate Sync:** Wajib memakai `kAudioDeviceTransportTypeVirtual` + `NSMicrophoneUsageDescription` di `Info.plist`, dan menunggu `RequestDeviceConfigurationChange` selesai berpindah ke `96.000 Hz` sebelum membuka IOProc agar bebas distorsi.
6. **macOS App Nap Menyebabkan Audio Putus-Putus di Background:** Diatasi tuntas dengan `ProcessInfo.beginActivity([.userInitiated, .latencyCritical, .idleSystemSleepDisabled])` + `NSAppSleepDisabled = true`.
7. **AVDTP `SUSPEND` Race Condition pada Auto-Next Track:** Jika `g_ctx.playing == true` saat `A2DP_SUBEVENT_STREAM_SUSPENDED` tiba, engine langsung otomatis memanggil `a2dp_source_start_stream()` sehingga track berikutnya langsung menyala mulus.
8. **Auto-Restore Playlist Menurunkan Negosiasi A2DP ke 44.1 kHz:** Diatasi dengan mengunci `desired_sr = 96000` di `A2DP_SUBEVENT_SIGNALING_CAPABILITIES_COMPLETE`.
9. **Realtek USB NOCP Batching pada ABR Auto:** Threshold stall/ABR dinaikkan ke `> 180 ms` atau `>= 9` paket in-flight agar 990 kbps tidak turun prematur saat jarak dekat.

---

## 4. Struktur File Proyek

```text
/Users/hakim/Documents/Project/ldac_mac/
├── CMakeLists.txt                       # Build libldacBT_static, libldac_core, ldac_cli_test, MacLDACAudio.driver
├── PROJECT_SUMMARY.md                   # Dokumentasi arsitektur & hasil reverse engineering ini
├── scripts/
│   ├── setup_deps.sh                    # Download BTstack, libldac, Realtek RTL8761BU firmware
│   ├── build_app.sh                     # Build all C/Swift targets + package & codesign MacLDACPlayer.app
│   └── install_driver.sh                # Install CoreAudio HAL driver ke /Library/Audio/Plug-Ins/HAL/
├── core_engine/
│   ├── bridge.h                         # C ABI bridge antara C engine & SwiftUI
│   ├── btstack_config.h                 # Konfigurasi BTstack (A2DP, AVRCP, RFCOMM, SDP, L2CAP, TLV)
│   ├── usb_dongle.c / .h                # Probe & firmware setup Realtek RTL8761BU via libusb
│   ├── a2dp_ldac_src.c / .h             # A2DP LDAC 96k/990k, wall-clock pacing, ABR, AVRCP Touch + Abs Volume
│   ├── sony_mdr.c / .h                  # Sony MDR v1 RFCOMM (Handshake, FW, Battery, ANC, NC Opt, DSEE, HW EQ 0xFF)
│   ├── audio_decoder.c / .h             # FFmpeg FLAC/DSD/MP3 decoder, probe metadata/artwork, SPSC RingBuffer
│   ├── engine_main.c                    # Thread orchestration & command queue BTstack
│   └── cli_test_main.c                  # CLI tester & offline LDAC pipeline selftest
├── hal_driver/
│   ├── MacLDACAudioDriver.c             # CoreAudio AudioServerPlugIn v3 ("WH-1000XM4 (LDAC)", bit-perfect gain 1.0)
│   └── Info.plist
├── ui_macos/
│   ├── Package.swift
│   └── Sources/MacLDACPlayer/
│       ├── MacLDACApp.swift             # Entry point + anti-App Nap latencyCritical assertion
│       ├── EngineBridge.swift           # ObservableObject bridge, 3-Way HW Volume, Artwork cache, Shuffle/Repeat, Persistence
│       ├── SystemAudioTap.swift         # CoreAudio IOProc loopback, Virtual Driver volume/rate sync
│       ├── ContentView.swift            # NavigationSplitView layout
│       ├── DongleSidebarView.swift      # USB status, Saved Headphone, Bluetooth scanner
│       ├── PlayerMainView.swift         # LDAC Telemetry HUD, Tracks/Albums Grid + Detail, Search, Shortcuts, System Audio
│       └── SonySoundControlView.swift   # FW Version, Battery, ANC, NC Optimizer, DSEE Extreme, Real Sony Hardware EQ
└── build/
    ├── MacLDACPlayer.app                # Aplikasi macOS siap pakai
    └── MacLDACAudio.driver              # CoreAudio Virtual Output Driver v3
```

---

## 5. Cara Build & Menjalankan

```bash
# Build seluruh C core engine, HAL driver, SwiftUI app, dan codesign bundle:
./scripts/build_app.sh

# Jalankan aplikasi:
open /Users/hakim/Documents/Project/ldac_mac/build/MacLDACPlayer.app

# Pantau log wire protokol Sony MDR v1 secara real-time:
tail -f /tmp/macldac_mdr.log
```
