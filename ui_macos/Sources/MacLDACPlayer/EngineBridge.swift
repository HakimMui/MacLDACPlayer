import Foundation
import Combine
import CoreAudio
import AppKit
import CLDACEngine

struct DiscoveredDevice: Identifiable, Hashable {
    let id: String // MAC address
    var name: String
    var rssi: Int8
    var classOfDevice: UInt32

    var isAudioSink: Bool {
        // Major Service Class Audio (bit 21) or Rendering (bit 18) or Major Device Class Audio/Video (0x04 << 8)
        let majorDevice = (classOfDevice >> 8) & 0x1F
        return majorDevice == 0x04 || (classOfDevice & 0x200000) != 0
    }
}

struct TrackItem: Identifiable, Hashable {
    let id = UUID()
    let url: URL
    var title: String
    var artist: String
    var album: String
    var codecName: String
    var sampleRate: UInt32
    var bitDepth: UInt8
    var durationMs: UInt64
}

enum PlayerSourceMode: Int, CaseIterable, Identifiable {
    case localFiles = 0
    case systemAudio = 1
    case sonyDSP = 2

    var id: Int { rawValue }

    var label: String {
        switch self {
        case .localFiles:  return "Hi-Res Player"
        case .systemAudio: return "System Audio"
        case .sonyDSP:     return "Sony XM4 DSP"
        }
    }
}

enum SonyANCModeOption: UInt32, CaseIterable, Identifiable {
    case off = 0
    case noiseCancelling = 1
    case windReduction = 2
    case ambientSound = 3

    var id: UInt32 { rawValue }

    var label: String {
        switch self {
        case .off:             return "Off"
        case .noiseCancelling: return "Noise Cancelling"
        case .windReduction:   return "Wind Reduction"
        case .ambientSound:    return "Ambient Sound"
        }
    }
}

enum LDACQualityOption: Int32, CaseIterable, Identifiable {
    case hq990 = 0
    case sq660 = 1
    case mq330 = 2
    case abr   = 3

    var id: Int32 { rawValue }

    var label: String {
        switch self {
        case .hq990: return "990k HQ"
        case .sq660: return "660k SQ"
        case .mq330: return "330k MQ"
        case .abr:   return "ABR Auto"
        }
    }

    var cValue: ldac_quality_t {
        ldac_quality_t(rawValue: UInt32(rawValue))
    }
}

enum QueueSortOrder: String, CaseIterable, Identifiable {
    case artistAlbum = "Artist / Album"
    case album       = "Album"
    case title       = "Title"
    case filename    = "File Name"

    var id: String { rawValue }
}

enum RepeatMode: Int, CaseIterable, Identifiable {
    case off = 0
    case all = 1
    case one = 2

    var id: Int { rawValue }

    var iconName: String {
        switch self {
        case .off: return "repeat"
        case .all: return "repeat"
        case .one: return "repeat.1"
        }
    }

    var helpText: String {
        switch self {
        case .off: return "Repeat: Off"
        case .all: return "Repeat: All"
        case .one: return "Repeat: One"
        }
    }
}

private func cTupleToString<T>(_ tuple: T) -> String {
    var copy = tuple
    return withUnsafeBytes(of: &copy) { raw in
        let ptr = raw.bindMemory(to: CChar.self).baseAddress!
        return String(cString: ptr)
    }
}

@MainActor
final class EngineBridge: ObservableObject {
    static let shared = EngineBridge()

    @Published var engineState: engine_state_t = ENGINE_STATE_IDLE
    @Published var statusMessage: String = "Initializing..."
    @Published var dongleInfo: String = "Checking USB..."
    @Published var donglePresent: Bool = false

    @Published var discoveredDevices: [DiscoveredDevice] = []
    @Published var connectedDeviceMAC: String? = nil
    @Published var lastConnectedMAC: String {
        didSet { UserDefaults.standard.set(lastConnectedMAC, forKey: "lastConnectedMAC") }
    }
    @Published var lastConnectedName: String {
        didSet { UserDefaults.standard.set(lastConnectedName, forKey: "lastConnectedName") }
    }

    @Published var playlist: [TrackItem] = []
    @Published var currentTrackIndex: Int? = nil
    @Published var isPlaying: Bool = false
    @Published var isShuffleEnabled: Bool = false {
        didSet { UserDefaults.standard.set(isShuffleEnabled, forKey: "isShuffleEnabled") }
    }
    @Published var repeatMode: RepeatMode = .off {
        didSet { UserDefaults.standard.set(repeatMode.rawValue, forKey: "repeatMode") }
    }
    @Published var currentArtwork: NSImage? = nil
    @Published var artworkThumbs: [URL: NSImage] = [:]
    @Published var queueSortOrder: QueueSortOrder = .artistAlbum {
        didSet {
            UserDefaults.standard.set(queueSortOrder.rawValue, forKey: "queueSortOrder")
            sortPlaylist()
        }
    }

    @Published var sampleRate: UInt32 = 96000
    @Published var bitDepth: UInt8 = 24
    @Published var activeBitrate: UInt32 = 990000
    @Published var positionMs: UInt64 = 0
    @Published var durationMs: UInt64 = 0
    @Published var bufferFillPct: UInt32 = 0
    @Published var packetsSent: UInt64 = 0
    @Published var packetsDropped: UInt64 = 0
    @Published var linkStalls: UInt64 = 0
    @Published var packetsPerSec: UInt64 = 0
    @Published var recentStalls: UInt64 = 0
    @Published var recentDrops: UInt64 = 0
    @Published var hciPacketsInFlight: UInt32 = 0

    // Rolling real-time telemetry windows (4 Hz ticks: 4 ticks = 1s, 20 ticks = 5s)
    private var pktsHistory: [UInt64] = []
    private var stallsHistory: [UInt64] = []
    private var dropsHistory: [UInt64] = []
    @Published var liveEQMID: Int32 = 0
    @Published var activeCodec: active_codec_t = CODEC_NONE
    @Published var remoteCodecsMask: UInt32 = 0
    @Published var multipointWarning: Bool = false

    // Sony WH-1000XM4 Hardware DSP & Battery (RFCOMM MDR v1)
    @Published var mdrConnected: Bool = false
    @Published var batteryPercent: Int = -1
    @Published var isCharging: Bool = false
    @Published var eqClearBass: Double = 0
    @Published var eq400Hz: Double = 0
    @Published var eq1kHz: Double = 0
    @Published var eq2_5kHz: Double = 0
    @Published var eq6_3kHz: Double = 0
    @Published var eq16kHz: Double = 0
    @Published var ancMode: SonyANCModeOption = .noiseCancelling
    @Published var ambientLevel: Double = 10
    @Published var voiceFocus: Bool = false
    @Published var dseeEnabled: Bool = false
    @Published var dseeActive: Bool = false
    @Published var firmwareVersion: String = ""
    @Published var avrcpConnected: Bool = false

    private var eqDebounceWorkItem: DispatchWorkItem?
    private var suppressNextDSPWrite = false
    private var suppressNextVolumeWrite = false
    private var suppressVirtualDeviceVolumeWrite = false
    private var lastSentAVRCPVol: Int = -1
    private var hasUserEditedEQ = false

    var isEQFlat: Bool {
        eqClearBass == 0 && eq400Hz == 0 && eq1kHz == 0 &&
        eq2_5kHz == 0 && eq6_3kHz == 0 && eq16kHz == 0
    }

    var remoteSupportsLDAC: Bool { (remoteCodecsMask & UInt32(REMOTE_CODEC_BIT_LDAC)) != 0 }
    var remoteSupportsAAC:  Bool { (remoteCodecsMask & UInt32(REMOTE_CODEC_BIT_AAC))  != 0 }
    var remoteSupportsSBC:  Bool { (remoteCodecsMask & UInt32(REMOTE_CODEC_BIT_SBC))  != 0 }
    var isMultipointBlockingLDAC: Bool {
        multipointWarning || (remoteCodecsMask != 0 && !remoteSupportsLDAC && (remoteSupportsAAC || remoteSupportsSBC))
    }

    var activeCodecName: String {
        switch activeCodec {
        case CODEC_LDAC: return "LDAC"
        case CODEC_AAC:  return "AAC"
        case CODEC_SBC:  return "SBC"
        default:         return "NONE"
        }
    }

    @Published var selectedQuality: LDACQualityOption = .hq990 {
        didSet {
            audio_set_ldac_quality(selectedQuality.cValue)
        }
    }

    @Published var upsample96k: Bool = false {
        didSet {
            audio_set_upsample_96k(upsample96k)
            if let idx = currentTrackIndex, !isConnected {
                selectTrack(at: idx, autoPlay: false)
            }
        }
    }

    // Volume & Mute (3-way sync: macOS Virtual Output <-> App Slider <-> WH-1000XM4 Hardware AVRCP)
    @Published var volume: Double = 1.0 {
        didSet {
            if avrcpConnected {
                // Keep PCM 100% bit-perfect unity gain; control WH-1000XM4 internal hardware amp via AVRCP
                audio_set_volume(volume <= 0.001 ? 0.0 : 1.0)
                if !suppressNextVolumeWrite {
                    let v127 = max(0, min(127, Int((volume * 127.0).rounded())))
                    if v127 != lastSentAVRCPVol {
                        lastSentAVRCPVol = v127
                        avrcp_set_absolute_volume(UInt8(v127))
                    }
                }
            } else {
                audio_set_volume(Float(volume))
            }
            if !suppressVirtualDeviceVolumeWrite && virtualDriverInstalled {
                VirtualAudioDeviceHelper.setVirtualDeviceVolume(Float32(volume))
            }
            if volume > 0.001 && isMuted {
                isMuted = false
            }
        }
    }

    @Published var isMuted: Bool = false {
        didSet {
            audio_set_muted(isMuted)
            if !suppressVirtualDeviceVolumeWrite && virtualDriverInstalled {
                VirtualAudioDeviceHelper.setVirtualDeviceMute(isMuted)
            }
        }
    }

    // Dual-Mode: Local Hi-Res Files vs macOS System Audio Tap
    @Published var sourceMode: PlayerSourceMode = .localFiles {
        didSet {
            if sourceMode == .localFiles && isSystemAudioActive {
                stopSystemAudio()
            }
        }
    }
    @Published var isSystemAudioActive: Bool = false
    @Published var muteMacSpeakers: Bool = true
    @Published var systemAudioError: String? = nil
    @Published var systemAudioInputRate: UInt32 = 48000
    @Published var livePeakLevel: Float = 0.0

    // CoreAudio Virtual Output Device ("WH-1000XM4 (LDAC)") state
    @Published var virtualDriverInstalled: Bool = false
    @Published var virtualDriverNeedsUpdate: Bool = false
    @Published var isVirtualDeviceSelectedAsOutput: Bool = false
    @Published var isInstallingVirtualDriver: Bool = false
    @Published var usingVirtualDriverCapture: Bool = false

    private let systemAudioTap = SystemAudioTap()
    private var lastPeakUpdate: CFAbsoluteTime = 0
    private var defaultOutputListenerInstalled = false
    private var monitoredVirtualDeviceID: AudioDeviceID = AudioDeviceID(kAudioObjectUnknown)
    private var needsTrackReloadAfterLive = false
    private var started = false

    private init() {
        self.lastConnectedMAC = UserDefaults.standard.string(forKey: "lastConnectedMAC") ?? ""
        self.lastConnectedName = UserDefaults.standard.string(forKey: "lastConnectedName") ?? "Sony WH-1000XM4"
        self.isShuffleEnabled = UserDefaults.standard.bool(forKey: "isShuffleEnabled")
        self.repeatMode = RepeatMode(rawValue: UserDefaults.standard.integer(forKey: "repeatMode")) ?? .off
        if let savedSort = UserDefaults.standard.string(forKey: "queueSortOrder"),
           let order = QueueSortOrder(rawValue: savedSort) {
            self.queueSortOrder = order
        }
    }

    var currentTrack: TrackItem? {
        guard let idx = currentTrackIndex, playlist.indices.contains(idx) else { return nil }
        return playlist[idx]
    }

    var isConnected: Bool {
        engineState == ENGINE_STATE_CONNECTED_READY || engineState == ENGINE_STATE_STREAMING
    }

    var isScanning: Bool {
        engineState == ENGINE_STATE_SCANNING
    }

    func startEngine() {
        guard !started else { return }
        started = true
        probeDongle()
        refreshVirtualDriverStatus()
        installCoreAudioListeners()

        let fwPath = resolveFirmwareDir()
        engine_set_avrcp_callback { action in
            DispatchQueue.main.async {
                EngineBridge.shared.handleAVRCP(action)
            }
        }
        engine_set_avrcp_volume_callback { vol in
            DispatchQueue.main.async {
                EngineBridge.shared.handleAVRCPVolume(vol)
            }
        }
        engine_set_sony_dsp_callback { dsp in
            DispatchQueue.main.async {
                EngineBridge.shared.handleSonyDSP(dsp)
            }
        }

        let ok = fwPath.withCString { cPath in
            engine_init(
                cPath,
                { state, msgPtr in
                    let msg = msgPtr != nil ? String(cString: msgPtr!) : ""
                    DispatchQueue.main.async {
                        EngineBridge.shared.handleStateChanged(state, message: msg)
                    }
                },
                { dev in
                    let mac = cTupleToString(dev.mac_addr)
                    let name = cTupleToString(dev.name)
                    let item = DiscoveredDevice(
                        id: mac,
                        name: name,
                        rssi: dev.rssi,
                        classOfDevice: dev.class_of_device
                    )
                    DispatchQueue.main.async {
                        EngineBridge.shared.handleDeviceFound(item)
                    }
                },
                { tel in
                    DispatchQueue.main.async {
                        EngineBridge.shared.handleTelemetry(tel)
                    }
                }
            )
        }

        if !ok {
            statusMessage = "Failed to initialize core engine"
            engineState = ENGINE_STATE_ERROR
        } else {
            restoreSavedPlaylist()
        }
    }

    func shutdownEngine() {
        stopSystemAudio()
        guard started else { return }
        engine_shutdown()
        started = false
    }

    func toggleSystemAudio() {
        if isSystemAudioActive {
            stopSystemAudio()
        } else {
            startSystemAudio()
        }
    }

    func refreshVirtualDriverStatus() {
        let vID = VirtualAudioDeviceHelper.findVirtualDeviceID()
        let installed = (vID != nil)
        virtualDriverInstalled = installed
        isVirtualDeviceSelectedAsOutput = installed && VirtualAudioDeviceHelper.isVirtualDeviceDefaultOutput()

        if let devID = vID {
            installVirtualDeviceVolumeListeners(for: devID)
            let installedPlist = "/Library/Audio/Plug-Ins/HAL/MacLDACAudio.driver/Contents/Info.plist"
            let bundledPlist = (VirtualAudioDeviceHelper.resolveDriverBundlePath() ?? "") + "/Contents/Info.plist"
            let instVer = (NSDictionary(contentsOfFile: installedPlist)?["CFBundleVersion"] as? String) ?? "0"
            let bundVer = (NSDictionary(contentsOfFile: bundledPlist)?["CFBundleVersion"] as? String) ?? "0"
            virtualDriverNeedsUpdate = (instVer != bundVer)
        } else {
            monitoredVirtualDeviceID = AudioDeviceID(kAudioObjectUnknown)
            virtualDriverNeedsUpdate = false
        }
    }

    private func installVirtualDeviceVolumeListeners(for devID: AudioDeviceID) {
        guard devID != monitoredVirtualDeviceID else { return }
        monitoredVirtualDeviceID = devID

        var volAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeScalar,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        AudioObjectAddPropertyListenerBlock(devID, &volAddr, DispatchQueue.main) { [weak self] _, _ in
            self?.handleVirtualDeviceVolumeChanged()
        }

        var muteAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyMute,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        AudioObjectAddPropertyListenerBlock(devID, &muteAddr, DispatchQueue.main) { [weak self] _, _ in
            self?.handleVirtualDeviceMuteChanged()
        }
    }

    private func handleVirtualDeviceVolumeChanged() {
        guard let macVol = VirtualAudioDeviceHelper.getVirtualDeviceVolume() else { return }
        let newVol = Double(macVol)
        if abs(newVol - volume) < 0.004 { return }
        suppressVirtualDeviceVolumeWrite = true
        volume = newVol
        suppressVirtualDeviceVolumeWrite = false
    }

    private func handleVirtualDeviceMuteChanged() {
        guard let macMuted = VirtualAudioDeviceHelper.getVirtualDeviceMute() else { return }
        if macMuted == isMuted { return }
        suppressVirtualDeviceVolumeWrite = true
        isMuted = macMuted
        suppressVirtualDeviceVolumeWrite = false
    }

    func installVirtualDriver() {
        guard !isInstallingVirtualDriver else { return }
        isInstallingVirtualDriver = true
        systemAudioError = nil
        VirtualAudioDeviceHelper.installDriverWithAdminPrompt { [weak self] result in
            guard let self = self else { return }
            self.isInstallingVirtualDriver = false
            switch result {
            case .success:
                self.refreshVirtualDriverStatus()
                if self.virtualDriverInstalled && self.isConnected {
                    VirtualAudioDeviceHelper.setDefaultOutputToVirtualDevice()
                    self.refreshVirtualDriverStatus()
                    self.sourceMode = .systemAudio
                    self.startSystemAudio()
                }
            case .failure(let err):
                self.systemAudioError = err.localizedDescription
            }
        }
    }

    func selectVirtualDeviceAsMacOutput() {
        if VirtualAudioDeviceHelper.setDefaultOutputToVirtualDevice() {
            refreshVirtualDriverStatus()
            if isConnected && !isSystemAudioActive {
                sourceMode = .systemAudio
                startSystemAudio()
            }
        }
    }

    private func installCoreAudioListeners() {
        guard !defaultOutputListenerInstalled else { return }
        defaultOutputListenerInstalled = true

        var outAddr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &outAddr, DispatchQueue.main) { [weak self] _, _ in
            self?.handleDefaultOutputDeviceChanged()
        }

        var devAddr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &devAddr, DispatchQueue.main) { [weak self] _, _ in
            self?.refreshVirtualDriverStatus()
        }
    }

    private func handleDefaultOutputDeviceChanged() {
        refreshVirtualDriverStatus()
        guard virtualDriverInstalled else { return }

        if isVirtualDeviceSelectedAsOutput {
            // User selected "WH-1000XM4 (LDAC)" in macOS Sound menu!
            if isConnected && !isSystemAudioActive {
                sourceMode = .systemAudio
                startSystemAudio()
            }
        } else if isSystemAudioActive && usingVirtualDriverCapture {
            // User switched macOS output back to MacBook Speakers / Monitor
            stopSystemAudio()
        }
    }

    func startSystemAudio() {
        systemAudioError = nil
        if isPlaying {
            pause()
        }
        systemAudioTap.onPeakLevel = { [weak self] peak in
            let now = CFAbsoluteTimeGetCurrent()
            guard let self = self, now - self.lastPeakUpdate >= 0.10 else { return }
            self.lastPeakUpdate = now
            DispatchQueue.main.async {
                if self.sourceMode == .systemAudio && abs(self.livePeakLevel - peak) >= 0.015 {
                    self.livePeakLevel = peak
                }
            }
        }
        do {
            try systemAudioTap.start(
                preferVirtualDriver: true,
                muteMacSpeakers: muteMacSpeakers,
                targetStreamRate: sampleRate
            )
            systemAudioInputRate = systemAudioTap.inputSampleRate
            usingVirtualDriverCapture = systemAudioTap.usingVirtualDriver
            needsTrackReloadAfterLive = true
            isSystemAudioActive = true
            isPlaying = true
        } catch {
            systemAudioError = error.localizedDescription
            isSystemAudioActive = false
        }
    }

    func stopSystemAudio() {
        systemAudioTap.stop()
        if isSystemAudioActive {
            isSystemAudioActive = false
            usingVirtualDriverCapture = false
            isPlaying = false
            livePeakLevel = 0
        }
    }

    func toggleMute() {
        isMuted.toggle()
    }

    func probeDongle() {
        var buf = [CChar](repeating: 0, count: 256)
        let present = engine_is_dongle_present(&buf, UInt32(buf.count))
        donglePresent = present
        dongleInfo = String(cString: buf)
    }

    func startScan() {
        discoveredDevices.removeAll()
        bt_start_scan()
    }

    func stopScan() {
        bt_stop_scan()
    }

    func connect(mac: String, name: String? = nil) {
        connectedDeviceMAC = mac
        lastConnectedMAC = mac
        if let n = name, !n.isEmpty {
            lastConnectedName = n
        }
        mac.withCString { bt_connect_device($0) }
    }

    func disconnect() {
        stopSystemAudio()
        bt_disconnect_device()
        connectedDeviceMAC = nil
        isPlaying = false
    }

    func forgetSavedDevice() {
        let mac = lastConnectedMAC
        if isConnected && connectedDeviceMAC == mac {
            disconnect()
        }
        if !mac.isEmpty {
            mac.withCString { bt_forget_device($0) }
        }
        lastConnectedMAC = ""
        lastConnectedName = "Sony WH-1000XM4"
    }

    func scheduleEQWriteDebounced() {
        guard !suppressNextDSPWrite else { return }
        eqDebounceWorkItem?.cancel()
        let item = DispatchWorkItem { [weak self] in
            self?.sendEQToHeadphone()
        }
        eqDebounceWorkItem = item
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.12, execute: item)
    }

    func resetEQFlat() {
        eqClearBass = 0
        eq400Hz = 0
        eq1kHz = 0
        eq2_5kHz = 0
        eq6_3kHz = 0
        eq16kHz = 0
        sendEQToHeadphone()
    }

    func sendEQToHeadphone() {
        var eq = sony_eq_t()
        eq.clear_bass  = Int8(eqClearBass.rounded())
        eq.band_400hz  = Int8(eq400Hz.rounded())
        eq.band_1khz   = Int8(eq1kHz.rounded())
        eq.band_2_5khz = Int8(eq2_5kHz.rounded())
        eq.band_6_3khz = Int8(eq6_3kHz.rounded())
        eq.band_16khz  = Int8(eq16kHz.rounded())
        sony_mdr_set_eq(eq)
    }

    func sendANCToHeadphone() {
        guard !suppressNextDSPWrite else { return }
        var anc = sony_anc_state_t()
        anc.mode = sony_anc_mode_t(rawValue: ancMode.rawValue)
        anc.ambient_level = UInt8(max(1, min(20, Int(ambientLevel.rounded()))))
        anc.voice_focus = voiceFocus
        sony_mdr_set_anc(anc)
    }

    func setDSEE(_ enable: Bool) {
        guard !suppressNextDSPWrite else { return }
        sony_mdr_set_dsee(enable)
    }

    func triggerNCOptimizer() {
        macldac_sony_trigger_nc_optimizer()
    }

    func refreshSonyDSP() {
        sony_mdr_refresh_state()
    }

    func addFiles(_ urls: [URL]) {
        let allowed = Set(["flac", "wav", "alac", "m4a", "aiff", "aif", "dsf", "dff", "dsd", "wv", "ape", "mp3", "ogg", "opus"])

        // Expand any dropped/selected folders recursively
        var expanded: [URL] = []
        let fm = FileManager.default
        for url in urls {
            var isDir: ObjCBool = false
            if fm.fileExists(atPath: url.path, isDirectory: &isDir), isDir.boolValue {
                if let enumerator = fm.enumerator(
                    at: url,
                    includingPropertiesForKeys: [.isRegularFileKey],
                    options: [.skipsHiddenFiles]
                ) {
                    for case let fileURL as URL in enumerator {
                        if allowed.contains(fileURL.pathExtension.lowercased()) {
                            expanded.append(fileURL)
                        }
                    }
                }
            } else if allowed.contains(url.pathExtension.lowercased()) {
                expanded.append(url)
            }
        }

        // Natural initial sort by path/filename so tracks in a folder stay ordered before tags finish
        expanded.sort { $0.path.localizedStandardCompare($1.path) == .orderedAscending }

        var addedIDsAndURLs: [(UUID, URL)] = []
        for url in expanded {
            if !playlist.contains(where: { $0.url == url }) {
                let item = TrackItem(
                    url: url,
                    title: url.deletingPathExtension().lastPathComponent,
                    artist: "Reading metadata...",
                    album: "",
                    codecName: url.pathExtension.uppercased(),
                    sampleRate: 0,
                    bitDepth: 0,
                    durationMs: 0
                )
                playlist.append(item)
                addedIDsAndURLs.append((item.id, url))
            }
        }
        if currentTrackIndex == nil, !playlist.isEmpty {
            selectTrack(at: 0, autoPlay: false)
        }

        // Probe metadata (title, artist, album, bit-depth, sample rate, duration) for every queued track immediately
        if !addedIDsAndURLs.isEmpty {
            DispatchQueue.global(qos: .userInitiated).async {
                var results: [(UUID, String, String, String, String, UInt32, UInt8, UInt64)] = []
                results.reserveCapacity(addedIDsAndURLs.count)
                for (itemID, url) in addedIDsAndURLs {
                    var meta = track_metadata_t()
                    let ok = url.path.withCString { audio_probe_file_metadata($0, &meta) }
                    guard ok else { continue }
                    let title = cTupleToString(meta.title)
                    let artist = cTupleToString(meta.artist)
                    let album = cTupleToString(meta.album)
                    let codecName = cTupleToString(meta.codec_name).uppercased()
                    let sr = meta.source_sample_rate > 0 ? meta.source_sample_rate : meta.output_sample_rate
                    let bits = meta.bit_depth
                    let dur = meta.duration_ms
                    results.append((itemID, title, artist, album, codecName, sr, bits, dur))
                }
                DispatchQueue.main.async {
                    for (itemID, title, artist, album, codecName, sr, bits, dur) in results {
                        if let idx = EngineBridge.shared.playlist.firstIndex(where: { $0.id == itemID }) {
                            EngineBridge.shared.playlist[idx].title = title
                            EngineBridge.shared.playlist[idx].artist = artist
                            EngineBridge.shared.playlist[idx].album = album
                            EngineBridge.shared.playlist[idx].codecName = codecName
                            EngineBridge.shared.playlist[idx].sampleRate = sr
                            EngineBridge.shared.playlist[idx].bitDepth = bits
                            EngineBridge.shared.playlist[idx].durationMs = dur
                        }
                    }
                    EngineBridge.shared.sortPlaylist()
                    EngineBridge.shared.savePlaylistState()
                }
            }
            // Extract lightweight artwork thumbnails in background
            loadArtworkThumbnails(for: addedIDsAndURLs.map { $0.1 })
        }
        savePlaylistState()
    }

    func sortPlaylist() {
        guard playlist.count > 1 else { return }
        let activeID: UUID? = {
            if let idx = currentTrackIndex, playlist.indices.contains(idx) {
                return playlist[idx].id
            }
            return nil
        }()

        playlist.sort { lhs, rhs in
            switch queueSortOrder {
            case .artistAlbum:
                let a = lhs.artist.localizedCaseInsensitiveCompare(rhs.artist)
                if a != .orderedSame { return a == .orderedAscending }
                let alb = lhs.album.localizedCaseInsensitiveCompare(rhs.album)
                if alb != .orderedSame { return alb == .orderedAscending }
                return lhs.url.lastPathComponent.localizedStandardCompare(rhs.url.lastPathComponent) == .orderedAscending
            case .album:
                let alb = lhs.album.localizedCaseInsensitiveCompare(rhs.album)
                if alb != .orderedSame { return alb == .orderedAscending }
                return lhs.url.lastPathComponent.localizedStandardCompare(rhs.url.lastPathComponent) == .orderedAscending
            case .title:
                let t = lhs.title.localizedStandardCompare(rhs.title)
                if t != .orderedSame { return t == .orderedAscending }
                return lhs.artist.localizedCaseInsensitiveCompare(rhs.artist) == .orderedAscending
            case .filename:
                return lhs.url.lastPathComponent.localizedStandardCompare(rhs.url.lastPathComponent) == .orderedAscending
            }
        }

        if let id = activeID, let newIdx = playlist.firstIndex(where: { $0.id == id }) {
            currentTrackIndex = newIdx
        }
    }

    func clearPlaylist() {
        if !isSystemAudioActive && isPlaying {
            pause()
        }
        playlist.removeAll()
        artworkThumbs.removeAll()
        currentArtwork = nil
        currentTrackIndex = nil
        durationMs = 0
        positionMs = 0
        savePlaylistState()
    }

    func removeTrack(id: UUID) {
        removeTracks(ids: [id])
    }

    func removeTracks(ids: Set<UUID>) {
        guard !ids.isEmpty else { return }
        let activeID: UUID? = {
            if let idx = currentTrackIndex, playlist.indices.contains(idx) {
                return playlist[idx].id
            }
            return nil
        }()
        let activeRemoved = (activeID != nil && ids.contains(activeID!))

        for track in playlist where ids.contains(track.id) {
            artworkThumbs.removeValue(forKey: track.url)
        }
        playlist.removeAll { ids.contains($0.id) }

        if playlist.isEmpty {
            if !isSystemAudioActive && isPlaying { pause() }
            currentTrackIndex = nil
            currentArtwork = nil
            durationMs = 0
            positionMs = 0
        } else if activeRemoved {
            let nextIdx = min(currentTrackIndex ?? 0, playlist.count - 1)
            selectTrack(at: nextIdx, autoPlay: isPlaying && !isSystemAudioActive)
        } else if let aid = activeID, let newIdx = playlist.firstIndex(where: { $0.id == aid }) {
            currentTrackIndex = newIdx
        }
        savePlaylistState()
    }

    func toggleShuffle() {
        isShuffleEnabled.toggle()
    }

    func cycleRepeatMode() {
        let all = RepeatMode.allCases
        let nextRaw = (repeatMode.rawValue + 1) % all.count
        repeatMode = RepeatMode(rawValue: nextRaw) ?? .off
    }

    func seekRelative(seconds: Int) {
        guard currentTrack != nil, durationMs > 0 else { return }
        let deltaMs = Int64(seconds) * 1000
        let target = max(0, min(Int64(durationMs), Int64(positionMs) + deltaMs))
        seek(toMs: UInt64(target))
    }

    private func savePlaylistState() {
        let paths = playlist.map { $0.url.path }
        UserDefaults.standard.set(paths, forKey: "savedPlaylistPaths")
        if let cur = currentTrack {
            UserDefaults.standard.set(cur.url.path, forKey: "savedCurrentTrackPath")
        } else {
            UserDefaults.standard.removeObject(forKey: "savedCurrentTrackPath")
        }
    }

    private func restoreSavedPlaylist() {
        guard let savedPaths = UserDefaults.standard.stringArray(forKey: "savedPlaylistPaths"),
              !savedPaths.isEmpty else { return }
        let fm = FileManager.default
        let validURLs = savedPaths.compactMap { path -> URL? in
            fm.fileExists(atPath: path) ? URL(fileURLWithPath: path) : nil
        }
        guard !validURLs.isEmpty else { return }
        addFiles(validURLs)
        if let savedCur = UserDefaults.standard.string(forKey: "savedCurrentTrackPath"),
           let idx = playlist.firstIndex(where: { $0.url.path == savedCur }) {
            selectTrack(at: idx, autoPlay: false)
        }
    }

    nonisolated private static func extractArtworkImage(for url: URL, maxDimension: CGFloat? = nil) -> NSImage? {
        // 1. Try embedded artwork via FFmpeg (AV_DISPOSITION_ATTACHED_PIC)
        let cap: UInt32 = 4 * 1024 * 1024 // 4 MB max embedded art
        var buf = [UInt8](repeating: 0, count: Int(cap))
        var outLen: UInt32 = 0
        let found = url.path.withCString { cPath in
            buf.withUnsafeMutableBytes { raw in
                audio_extract_cover_art(cPath, raw.bindMemory(to: UInt8.self).baseAddress, cap, &outLen)
            }
        }
        var image: NSImage? = nil
        if found && outLen > 0 {
            let data = Data(bytes: buf, count: Int(outLen))
            image = NSImage(data: data)
        }

        // 2. Fallback to folder cover art (cover.jpg, folder.jpg, front.jpg, etc.)
        if image == nil {
            let dir = url.deletingLastPathComponent()
            let candidates = ["cover.jpg", "cover.png", "folder.jpg", "folder.png", "front.jpg", "front.png", "album.jpg", "Cover.jpg", "Folder.jpg"]
            for name in candidates {
                let candidateURL = dir.appendingPathComponent(name)
                if FileManager.default.fileExists(atPath: candidateURL.path),
                   let img = NSImage(contentsOf: candidateURL) {
                    image = img
                    break
                }
            }
        }

        guard let img = image else { return nil }
        if let maxDim = maxDimension {
            return resizeImage(img, maxDimension: maxDim)
        }
        return img
    }

    nonisolated private static func resizeImage(_ img: NSImage, maxDimension: CGFloat) -> NSImage {
        let size = img.size
        guard size.width > 0 && size.height > 0 else { return img }
        let scale = min(maxDimension / size.width, maxDimension / size.height, 1.0)
        let newSize = NSSize(width: max(1, (size.width * scale).rounded()),
                             height: max(1, (size.height * scale).rounded()))
        let resized = NSImage(size: newSize)
        resized.lockFocus()
        img.draw(in: NSRect(origin: .zero, size: newSize),
                 from: NSRect(origin: .zero, size: size),
                 operation: .copy,
                 fraction: 1.0)
        resized.unlockFocus()
        return resized
    }

    private func loadCurrentArtwork(for url: URL) {
        DispatchQueue.global(qos: .userInitiated).async {
            let img = EngineBridge.extractArtworkImage(for: url, maxDimension: 256)
            DispatchQueue.main.async {
                if EngineBridge.shared.currentTrack?.url == url {
                    EngineBridge.shared.currentArtwork = img
                }
            }
        }
    }

    private func loadArtworkThumbnails(for urls: [URL]) {
        DispatchQueue.global(qos: .utility).async {
            for url in urls {
                if let thumb = EngineBridge.extractArtworkImage(for: url, maxDimension: 320) {
                    DispatchQueue.main.async {
                        EngineBridge.shared.artworkThumbs[url] = thumb
                    }
                }
            }
        }
    }

    func selectTrack(at index: Int, autoPlay: Bool = true) {
        guard playlist.indices.contains(index) else { return }
        if isSystemAudioActive {
            stopSystemAudio()
        }
        needsTrackReloadAfterLive = false
        currentTrackIndex = index
        let url = playlist[index].url
        loadCurrentArtwork(for: url)
        savePlaylistState()

        let loaded = url.path.withCString { audio_load_file($0) }
        if loaded {
            var meta = track_metadata_t()
            if audio_get_track_metadata(&meta) {
                playlist[index].title = cTupleToString(meta.title)
                playlist[index].artist = cTupleToString(meta.artist)
                playlist[index].album = cTupleToString(meta.album)
                playlist[index].codecName = cTupleToString(meta.codec_name).uppercased()
                playlist[index].sampleRate = meta.source_sample_rate > 0 ? meta.source_sample_rate : meta.output_sample_rate
                playlist[index].bitDepth = meta.bit_depth
                playlist[index].durationMs = meta.duration_ms

                sampleRate = meta.output_sample_rate
                bitDepth = meta.bit_depth
                durationMs = meta.duration_ms
                positionMs = 0
            }
            if autoPlay && isConnected {
                play()
            }
        }
    }

    func play() {
        guard let idx = currentTrackIndex, playlist.indices.contains(idx) else { return }
        if isSystemAudioActive {
            stopSystemAudio()
        }
        if needsTrackReloadAfterLive {
            // Live System Audio mode closed the FFmpeg file handle; reload current track cleanly!
            selectTrack(at: idx, autoPlay: true)
            return
        }
        audio_play()
        isPlaying = true
    }

    func pause() {
        audio_pause()
        isPlaying = false
    }

    func togglePlayPause() {
        if isPlaying {
            pause()
        } else {
            play()
        }
    }

    func nextTrack() {
        guard let idx = currentTrackIndex, !playlist.isEmpty else { return }
        if playlist.count == 1 {
            selectTrack(at: 0, autoPlay: true)
            return
        }
        if isShuffleEnabled {
            var randomIdx = Int.random(in: 0..<playlist.count)
            if randomIdx == idx { randomIdx = (idx + 1) % playlist.count }
            selectTrack(at: randomIdx, autoPlay: true)
        } else {
            let next = (idx + 1) % playlist.count
            selectTrack(at: next, autoPlay: true)
        }
    }

    func prevTrack() {
        guard let idx = currentTrackIndex, !playlist.isEmpty else { return }
        // Standard player behavior: if >3 sec into track, restart current track first
        if positionMs > 3000 {
            seek(toMs: 0)
            return
        }
        let prev = (idx - 1 + playlist.count) % playlist.count
        selectTrack(at: prev, autoPlay: true)
    }

    func seek(toMs ms: UInt64) {
        positionMs = ms
        audio_seek(ms)
    }

    private func handleStateChanged(_ state: engine_state_t, message: String) {
        let wasConnecting = (engineState == ENGINE_STATE_CONNECTING || engineState == ENGINE_STATE_DONGLE_READY || engineState == ENGINE_STATE_IDLE)
        engineState = state
        statusMessage = message
        if state == ENGINE_STATE_DONGLE_READY {
            stopSystemAudio()
            donglePresent = true
            connectedDeviceMAC = nil
            isPlaying = false
        } else if state == ENGINE_STATE_CONNECTED_READY {
            if connectedDeviceMAC == nil && !lastConnectedMAC.isEmpty {
                connectedDeviceMAC = lastConnectedMAC
            }
            refreshVirtualDriverStatus()
            // Only auto-start System Audio on fresh connect, never when user clicked Stop/Pause!
            if wasConnecting && isVirtualDeviceSelectedAsOutput && !isSystemAudioActive && !isPlaying {
                sourceMode = .systemAudio
                startSystemAudio()
            }
        } else if state == ENGINE_STATE_STREAMING {
            if connectedDeviceMAC == nil && !lastConnectedMAC.isEmpty {
                connectedDeviceMAC = lastConnectedMAC
            }
            isPlaying = true
        }
    }

    private func handleDeviceFound(_ device: DiscoveredDevice) {
        if let idx = discoveredDevices.firstIndex(where: { $0.id == device.id }) {
            discoveredDevices[idx] = device
        } else {
            discoveredDevices.append(device)
            discoveredDevices.sort { lhs, rhs in
                if lhs.isAudioSink != rhs.isAudioSink { return lhs.isAudioSink }
                return lhs.rssi > rhs.rssi
            }
        }
    }

    private func handleTelemetry(_ tel: stream_telemetry_t) {
        if tel.sample_rate > 0 { sampleRate = tel.sample_rate }
        if tel.bit_depth > 0 { bitDepth = tel.bit_depth }
        if tel.active_bitrate > 0 { activeBitrate = tel.active_bitrate }
        positionMs = tel.position_ms
        if tel.duration_ms > 0 { durationMs = tel.duration_ms }
        bufferFillPct = tel.buffer_fill_pct
        packetsSent = tel.packets_sent
        packetsDropped = tel.packets_dropped
        linkStalls = tel.link_stalls
        hciPacketsInFlight = tel.hci_packets_in_flight

        // Compute real-time Pkts/s (1s window) and rolling Stalls/Drops (5s window)
        if tel.active_codec == CODEC_NONE {
            pktsHistory.removeAll()
            stallsHistory.removeAll()
            dropsHistory.removeAll()
            packetsPerSec = 0
            recentStalls = 0
            recentDrops = 0
        } else {
            pktsHistory.append(tel.packets_sent)
            if pktsHistory.count > 5 { pktsHistory.removeFirst() }
            if let first = pktsHistory.first, tel.packets_sent >= first, pktsHistory.count >= 2 {
                let elapsedSec = Double(pktsHistory.count - 1) * 0.25
                packetsPerSec = UInt64((Double(tel.packets_sent - first) / elapsedSec).rounded())
            } else {
                packetsPerSec = 0
            }

            stallsHistory.append(tel.link_stalls)
            if stallsHistory.count > 21 { stallsHistory.removeFirst() }
            if let first = stallsHistory.first, tel.link_stalls >= first {
                recentStalls = tel.link_stalls - first
            } else {
                recentStalls = 0
            }

            dropsHistory.append(tel.packets_dropped)
            if dropsHistory.count > 21 { dropsHistory.removeFirst() }
            if let first = dropsHistory.first, tel.packets_dropped >= first {
                recentDrops = tel.packets_dropped - first
            } else {
                recentDrops = 0
            }
        }
        liveEQMID = tel.active_eqmid
        isPlaying = tel.is_playing
        activeCodec = tel.active_codec
        remoteCodecsMask = tel.remote_codecs_mask
        multipointWarning = tel.multipoint_warning
        mdrConnected = tel.mdr_connected
        batteryPercent = Int(tel.battery_percent)
        isCharging = tel.is_charging
        dseeEnabled = tel.dsee_enabled
        dseeActive = tel.dsee_active
        let fw = cTupleToString(tel.firmware_version)
        if fw != firmwareVersion { firmwareVersion = fw }
        let wasAVRCP = avrcpConnected
        avrcpConnected = tel.avrcp_connected
        if !wasAVRCP && avrcpConnected {
            // Keep PCM bit-perfect once WH-1000XM4 hardware volume takes over
            audio_set_volume(volume <= 0.001 ? 0.0 : 1.0)
        } else if wasAVRCP && !avrcpConnected {
            lastSentAVRCPVol = -1
        }
    }

    private func handleSonyDSP(_ dsp: sony_dsp_state_t) {
        suppressNextDSPWrite = true
        mdrConnected = dsp.mdr_connected
        batteryPercent = Int(dsp.battery_percent)
        isCharging = dsp.is_charging
        dseeEnabled = dsp.dsee_enabled
        dseeActive = dsp.dsee_active
        firmwareVersion = cTupleToString(dsp.firmware_version)
        eqClearBass = Double(dsp.eq.clear_bass)
        eq400Hz = Double(dsp.eq.band_400hz)
        eq1kHz = Double(dsp.eq.band_1khz)
        eq2_5kHz = Double(dsp.eq.band_2_5khz)
        eq6_3kHz = Double(dsp.eq.band_6_3khz)
        eq16kHz = Double(dsp.eq.band_16khz)
        ancMode = SonyANCModeOption(rawValue: dsp.anc.mode.rawValue) ?? .noiseCancelling
        if dsp.anc.ambient_level >= 1 && dsp.anc.ambient_level <= 20 {
            ambientLevel = Double(dsp.anc.ambient_level)
        }
        voiceFocus = dsp.anc.voice_focus
        suppressNextDSPWrite = false
    }

    private func handleAVRCPVolume(_ vol: UInt8) {
        suppressNextVolumeWrite = true
        lastSentAVRCPVol = Int(vol)
        volume = Double(vol) / 127.0
        audio_set_volume(vol == 0 ? 0.0 : 1.0)
        isMuted = (vol == 0)
        suppressNextVolumeWrite = false
    }

    private func handleAVRCP(_ action: avrcp_action_t) {
        if action == AVRCP_ACTION_TRACK_ENDED {
            if !isSystemAudioActive, let idx = currentTrackIndex, !playlist.isEmpty {
                if repeatMode == .one {
                    selectTrack(at: idx, autoPlay: true)
                } else if isShuffleEnabled && playlist.count > 1 {
                    var nextIdx = Int.random(in: 0..<playlist.count)
                    if nextIdx == idx { nextIdx = (idx + 1) % playlist.count }
                    selectTrack(at: nextIdx, autoPlay: true)
                } else if idx + 1 < playlist.count {
                    selectTrack(at: idx + 1, autoPlay: true)
                } else if repeatMode == .all {
                    selectTrack(at: 0, autoPlay: true)
                } else {
                    isPlaying = false
                }
            } else {
                isPlaying = false
            }
            return
        }
        if action == AVRCP_ACTION_VOLUME_UP {
            volume = min(1.0, volume + 0.0625)
            return
        }
        if action == AVRCP_ACTION_VOLUME_DOWN {
            volume = max(0.0, volume - 0.0625)
            return
        }

        // In System Audio mode (YouTube / Spotify / Apple Music), forward touch controls as macOS Media Keys
        if isSystemAudioActive || sourceMode == .systemAudio {
            switch action {
            case AVRCP_ACTION_PLAY, AVRCP_ACTION_PAUSE, AVRCP_ACTION_STOP:
                postMacMediaKey(16) // NX_KEYTYPE_PLAY
            case AVRCP_ACTION_NEXT:
                postMacMediaKey(17) // NX_KEYTYPE_NEXT
            case AVRCP_ACTION_PREV:
                postMacMediaKey(18) // NX_KEYTYPE_PREVIOUS
            default: break
            }
            return
        }

        // In Local Hi-Res Player mode, control our FLAC/DSD playlist directly
        switch action {
        case AVRCP_ACTION_PLAY:  play()
        case AVRCP_ACTION_PAUSE, AVRCP_ACTION_STOP: pause()
        case AVRCP_ACTION_NEXT:  nextTrack()
        case AVRCP_ACTION_PREV:  prevTrack()
        default: break
        }
    }

    private func postMacMediaKey(_ keyCode: Int32) {
        for isDown in [true, false] {
            let flags = NSEvent.ModifierFlags(rawValue: isDown ? 0xA00 : 0xB00)
            let data1 = Int((Int(keyCode) << 16) | (isDown ? 0x0A00 : 0x0B00))
            if let ev = NSEvent.otherEvent(
                with: .systemDefined,
                location: .zero,
                modifierFlags: flags,
                timestamp: 0,
                windowNumber: 0,
                context: nil,
                subtype: 8,
                data1: data1,
                data2: -1
            )?.cgEvent {
                ev.post(tap: .cghidEventTap)
            }
        }
    }

    private func resolveFirmwareDir() -> String {
        if let resURL = Bundle.main.resourceURL?.appendingPathComponent("realtek_fw"),
           FileManager.default.fileExists(atPath: resURL.path) {
            return resURL.path
        }
        let cwdPath = FileManager.default.currentDirectoryPath + "/third_party/realtek_fw"
        if FileManager.default.fileExists(atPath: cwdPath) {
            return cwdPath
        }
        return "../third_party/realtek_fw"
    }
}
