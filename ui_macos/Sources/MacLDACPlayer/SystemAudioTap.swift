import Foundation
import CoreAudio
import AudioToolbox
import CLDACEngine

let kMacLDACVirtualDeviceUID = "com.macldac.audio.virtual.device"
let kHALDriverInstallPath = "/Library/Audio/Plug-Ins/HAL/MacLDACAudio.driver"

enum SystemAudioTapError: LocalizedError {
    case unsupportedOS
    case virtualDeviceNotFound
    case tapCreationFailed(OSStatus)
    case aggregateCreationFailed(OSStatus)
    case ioProcFailed(OSStatus)
    case startFailed(OSStatus)
    case engineLiveStartFailed

    var errorDescription: String? {
        switch self {
        case .unsupportedOS:
            return "Process Tap requires macOS 14.2+, or install the Virtual Output Driver."
        case .virtualDeviceNotFound:
            return "Virtual Output Device 'WH-1000XM4 (LDAC)' is not active in CoreAudio."
        case .tapCreationFailed(let st):
            return "AudioHardwareCreateProcessTap failed (OSStatus \(st)). Check System Settings > Privacy & Security > System Audio Recording."
        case .aggregateCreationFailed(let st):
            return "Failed to create CoreAudio tap aggregate device (OSStatus \(st))."
        case .ioProcFailed(let st):
            return "Failed to register CoreAudio IOProc (OSStatus \(st))."
        case .startFailed(let st):
            return "Failed to start audio capture (OSStatus \(st))."
        case .engineLiveStartFailed:
            return "Failed to start C engine live audio bridge."
        }
    }
}

enum VirtualAudioDeviceHelper {
    static func findVirtualDeviceID() -> AudioDeviceID? {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size) == noErr,
              size > 0 else { return nil }

        let count = Int(size) / MemoryLayout<AudioDeviceID>.size
        var devices = [AudioDeviceID](repeating: 0, count: count)
        guard AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size, &devices) == noErr else {
            return nil
        }

        for devID in devices {
            if let uid = readDeviceUID(devID), uid == kMacLDACVirtualDeviceUID {
                return devID
            }
        }
        return nil
    }

    static func getDefaultOutputDeviceID() -> AudioDeviceID {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var devID: AudioDeviceID = kAudioObjectUnknown
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        _ = AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size, &devID)
        return devID
    }

    static func isVirtualDeviceDefaultOutput() -> Bool {
        guard let vID = findVirtualDeviceID() else { return false }
        return getDefaultOutputDeviceID() == vID
    }

    @discardableResult
    static func setDefaultOutputToVirtualDevice() -> Bool {
        guard let vID = findVirtualDeviceID() else { return false }
        var id = vID
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let size = UInt32(MemoryLayout<AudioDeviceID>.size)
        let st1 = AudioObjectSetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, size, &id)

        var sysAddr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultSystemOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        _ = AudioObjectSetPropertyData(AudioObjectID(kAudioObjectSystemObject), &sysAddr, 0, nil, size, &id)
        return st1 == noErr
    }

    static func syncVirtualDeviceSampleRate(_ targetRate: UInt32) {
        guard let vID = findVirtualDeviceID(), targetRate > 0 else { return }
        var curSR: Float64 = 0
        var size = UInt32(MemoryLayout<Float64>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyNominalSampleRate,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        if AudioObjectGetPropertyData(vID, &addr, 0, nil, &size, &curSR) == noErr,
           abs(curSR - Float64(targetRate)) < 1.0 {
            return // Already at target sample rate
        }

        var sr = Float64(targetRate)
        _ = AudioObjectSetPropertyData(vID, &addr, 0, nil, size, &sr)

        // CoreAudio HAL RequestDeviceConfigurationChange is asynchronous;
        // wait up to 300ms for the sample rate switch to settle before starting IOProc!
        for _ in 0..<30 {
            usleep(10_000) // 10ms
            var checkSR: Float64 = 0
            if AudioObjectGetPropertyData(vID, &addr, 0, nil, &size, &checkSR) == noErr,
               abs(checkSR - Float64(targetRate)) < 1.0 {
                break
            }
        }
    }

    static func getVirtualDeviceVolume() -> Float32? {
        guard let vID = findVirtualDeviceID() else { return nil }
        var vol: Float32 = 1.0
        var size = UInt32(MemoryLayout<Float32>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeScalar,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(vID, &addr, 0, nil, &size, &vol)
        return st == noErr ? vol : nil
    }

    static func setVirtualDeviceVolume(_ scalar: Float32) {
        guard let vID = findVirtualDeviceID() else { return }
        var vol = max(0.0, min(1.0, scalar))
        let size = UInt32(MemoryLayout<Float32>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeScalar,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        _ = AudioObjectSetPropertyData(vID, &addr, 0, nil, size, &vol)
    }

    static func getVirtualDeviceMute() -> Bool? {
        guard let vID = findVirtualDeviceID() else { return nil }
        var muted: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyMute,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(vID, &addr, 0, nil, &size, &muted)
        return st == noErr ? (muted != 0) : nil
    }

    static func setVirtualDeviceMute(_ muted: Bool) {
        guard let vID = findVirtualDeviceID() else { return }
        var val: UInt32 = muted ? 1 : 0
        let size = UInt32(MemoryLayout<UInt32>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyMute,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        _ = AudioObjectSetPropertyData(vID, &addr, 0, nil, size, &val)
    }

    static func readDeviceUID(_ devID: AudioDeviceID) -> String? {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyDeviceUID,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var cfStr: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        let st = AudioObjectGetPropertyData(devID, &addr, 0, nil, &size, &cfStr)
        if st == noErr, let s = cfStr?.takeRetainedValue() as String? {
            return s
        }
        return nil
    }

    static func resolveDriverBundlePath() -> String? {
        if let resPath = Bundle.main.resourceURL?.appendingPathComponent("MacLDACAudio.driver").path,
           FileManager.default.fileExists(atPath: resPath) {
            return resPath
        }
        let localBuild = FileManager.default.currentDirectoryPath + "/build/MacLDACAudio.driver"
        if FileManager.default.fileExists(atPath: localBuild) {
            return localBuild
        }
        let parentBuild = "../build/MacLDACAudio.driver"
        if FileManager.default.fileExists(atPath: parentBuild) {
            return URL(fileURLWithPath: parentBuild).standardizedFileURL.path
        }
        return nil
    }

    static func installDriverWithAdminPrompt(completion: @escaping (Result<Void, Error>) -> Void) {
        guard let srcPath = resolveDriverBundlePath() else {
            completion(.failure(NSError(domain: "MacLDACPlayer", code: -1, userInfo: [
                NSLocalizedDescriptionKey: "MacLDACAudio.driver bundle not found. Run scripts/build_app.sh first."
            ])))
            return
        }

        let escapedSrc = srcPath.replacingOccurrences(of: "\"", with: "\\\"")
        let shellCmd = """
        rm -rf "\(kHALDriverInstallPath)" && \
        cp -R "\(escapedSrc)" "\(kHALDriverInstallPath)" && \
        chown -R root:wheel "\(kHALDriverInstallPath)" && \
        codesign --force --deep --sign - "\(kHALDriverInstallPath)" 2>/dev/null || true; \
        killall coreaudiod || true
        """
        let appleScriptSource = "do shell script \"\(shellCmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\""))\" with administrator privileges"

        DispatchQueue.global(qos: .userInitiated).async {
            var errDict: NSDictionary?
            let script = NSAppleScript(source: appleScriptSource)
            _ = script?.executeAndReturnError(&errDict)
            if let err = errDict {
                let msg = (err[NSAppleScript.errorMessage] as? String) ?? "Administrator authorization cancelled."
                DispatchQueue.main.async {
                    completion(.failure(NSError(domain: "MacLDACPlayer", code: -2, userInfo: [NSLocalizedDescriptionKey: msg])))
                }
            } else {
                // Wait briefly for coreaudiod to respawn and register the new HAL device
                Thread.sleep(forTimeInterval: 1.5)
                DispatchQueue.main.async {
                    completion(.success(()))
                }
            }
        }
    }
}

/// Captures macOS system audio either from the installed Virtual Output Device ("WH-1000XM4 (LDAC)")
/// or via CoreAudio Process Tap fallback.
final class SystemAudioTap {
    private var tapID: AudioObjectID = kAudioObjectUnknown
    private var aggregateDeviceID: AudioObjectID = kAudioObjectUnknown
    private var activeInputDeviceID: AudioDeviceID = kAudioObjectUnknown
    private var ioProcID: AudioDeviceIOProcID?
    private var scratchInterleaved: [Float] = Array(repeating: 0, count: 16384 * 2)
    private var isRunning = false

    private(set) var inputSampleRate: UInt32 = 48000
    private(set) var usingVirtualDriver: Bool = false
    var onPeakLevel: ((Float) -> Void)?

    func start(preferVirtualDriver: Bool = true, muteMacSpeakers: Bool = true, targetStreamRate: UInt32 = 96000) throws {
        stop()

        if preferVirtualDriver, let virtID = VirtualAudioDeviceHelper.findVirtualDeviceID() {
            VirtualAudioDeviceHelper.syncVirtualDeviceSampleRate(targetStreamRate > 0 ? targetStreamRate : 96000)
            try startFromDevice(deviceID: virtID, isVirtualLoopback: true)
            return
        }

        try startProcessTap(muteMacSpeakers: muteMacSpeakers)
    }

    private func startFromDevice(deviceID: AudioDeviceID, isVirtualLoopback: Bool) throws {
        let asbd = readDeviceInputFormat(deviceID: deviceID)
        let sr = asbd.mSampleRate > 0 ? UInt32(asbd.mSampleRate) : 96000
        let ch = asbd.mChannelsPerFrame > 0 ? UInt8(min(asbd.mChannelsPerFrame, 2)) : 2
        self.inputSampleRate = sr
        self.usingVirtualDriver = isVirtualLoopback

        guard audio_live_start(sr, ch) else {
            throw SystemAudioTapError.engineLiveStartFailed
        }

        var newIOProcID: AudioDeviceIOProcID?
        let isNonInterleaved = (asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0

        let status = AudioDeviceCreateIOProcIDWithBlock(&newIOProcID, deviceID, nil) { [weak self] _, inInputData, _, _, _ in
            self?.processInputBufferList(inInputData, isNonInterleaved: isNonInterleaved)
        }
        guard status == noErr, let procID = newIOProcID else {
            audio_live_stop()
            throw SystemAudioTapError.ioProcFailed(status)
        }

        let startStatus = AudioDeviceStart(deviceID, procID)
        guard startStatus == noErr else {
            AudioDeviceDestroyIOProcID(deviceID, procID)
            audio_live_stop()
            throw SystemAudioTapError.startFailed(startStatus)
        }

        self.activeInputDeviceID = deviceID
        self.ioProcID = procID
        self.isRunning = true
    }

    private func startProcessTap(muteMacSpeakers: Bool) throws {
        guard #available(macOS 14.2, *) else {
            throw SystemAudioTapError.unsupportedOS
        }

        let tapDesc = CATapDescription(stereoGlobalTapButExcludeProcesses: [])
        tapDesc.name = "MacLDACPlayer System Audio Tap"
        tapDesc.isPrivate = true
        tapDesc.muteBehavior = muteMacSpeakers ? .mutedWhenTapped : .unmuted

        var newTapID: AudioObjectID = kAudioObjectUnknown
        var status = AudioHardwareCreateProcessTap(tapDesc, &newTapID)
        guard status == noErr, newTapID != kAudioObjectUnknown else {
            throw SystemAudioTapError.tapCreationFailed(status)
        }
        self.tapID = newTapID

        let tapUID = try readTapUID(tapID: newTapID)
        var asbd = readTapFormat(tapID: newTapID)
        let sr = asbd.mSampleRate > 0 ? UInt32(asbd.mSampleRate) : 48000
        let ch = asbd.mChannelsPerFrame > 0 ? UInt8(min(asbd.mChannelsPerFrame, 2)) : 2
        self.inputSampleRate = sr
        self.usingVirtualDriver = false

        let aggUID = "com.macldac.player.systap.\(UUID().uuidString)"
        let tapEntry: [String: Any] = [
            kAudioSubTapUIDKey: tapUID,
            kAudioSubTapDriftCompensationKey: true
        ]
        let aggDesc: [String: Any] = [
            kAudioAggregateDeviceNameKey: "MacLDACPlayer System Tap",
            kAudioAggregateDeviceUIDKey: aggUID,
            kAudioAggregateDeviceIsPrivateKey: true,
            kAudioAggregateDeviceIsStackedKey: false,
            kAudioAggregateDeviceTapAutoStartKey: true,
            kAudioAggregateDeviceTapListKey: [tapEntry]
        ]

        var newAggID: AudioObjectID = kAudioObjectUnknown
        status = AudioHardwareCreateAggregateDevice(aggDesc as CFDictionary, &newAggID)
        guard status == noErr, newAggID != kAudioObjectUnknown else {
            cleanupCoreAudio()
            throw SystemAudioTapError.aggregateCreationFailed(status)
        }
        self.aggregateDeviceID = newAggID

        let aggFormat = readDeviceInputFormat(deviceID: newAggID)
        if aggFormat.mSampleRate > 0 {
            asbd = aggFormat
            self.inputSampleRate = UInt32(aggFormat.mSampleRate)
        }

        guard audio_live_start(self.inputSampleRate, ch) else {
            cleanupCoreAudio()
            throw SystemAudioTapError.engineLiveStartFailed
        }

        var newIOProcID: AudioDeviceIOProcID?
        let isNonInterleaved = (asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0

        status = AudioDeviceCreateIOProcIDWithBlock(&newIOProcID, newAggID, nil) { [weak self] _, inInputData, _, _, _ in
            self?.processInputBufferList(inInputData, isNonInterleaved: isNonInterleaved)
        }

        guard status == noErr, let procID = newIOProcID else {
            audio_live_stop()
            cleanupCoreAudio()
            throw SystemAudioTapError.ioProcFailed(status)
        }
        self.ioProcID = procID
        self.activeInputDeviceID = newAggID

        status = AudioDeviceStart(newAggID, procID)
        guard status == noErr else {
            audio_live_stop()
            cleanupCoreAudio()
            throw SystemAudioTapError.startFailed(status)
        }

        self.isRunning = true
    }

    private func processInputBufferList(_ inInputData: UnsafePointer<AudioBufferList>, isNonInterleaved: Bool) {
        let abl = UnsafeMutableAudioBufferListPointer(UnsafeMutablePointer(mutating: inInputData))
        guard !abl.isEmpty else { return }

        var peak: Float = 0

        if !isNonInterleaved && abl.count == 1 {
            let buf = abl[0]
            guard let mData = buf.mData else { return }
            let chCount = max(Int(buf.mNumberChannels), 1)
            let totalFloats = Int(buf.mDataByteSize) / MemoryLayout<Float>.size
            let frames = totalFloats / chCount
            if frames <= 0 { return }

            let src = mData.assumingMemoryBound(to: Float.self)
            if chCount == 2 {
                for i in stride(from: 0, to: totalFloats, by: 8) {
                    let a = abs(src[i])
                    if a > peak { peak = a }
                }
                audio_live_push_f32(src, UInt32(frames))
            } else {
                let count = min(frames, scratchInterleaved.count / 2)
                for f in 0..<count {
                    let s = src[f * chCount]
                    let a = abs(s)
                    if a > peak { peak = a }
                    scratchInterleaved[f * 2] = s
                    scratchInterleaved[f * 2 + 1] = chCount > 1 ? src[f * chCount + 1] : s
                }
                scratchInterleaved.withUnsafeBufferPointer { ptr in
                    if let base = ptr.baseAddress {
                        audio_live_push_f32(base, UInt32(count))
                    }
                }
            }
        } else {
            guard let leftData = abl[0].mData else { return }
            let left = leftData.assumingMemoryBound(to: Float.self)
            let frames = min(
                Int(abl[0].mDataByteSize) / MemoryLayout<Float>.size,
                scratchInterleaved.count / 2
            )
            if frames <= 0 { return }

            let right: UnsafeMutablePointer<Float>
            if abl.count >= 2, let rightData = abl[1].mData {
                right = rightData.assumingMemoryBound(to: Float.self)
            } else {
                right = left
            }

            for f in 0..<frames {
                let l = left[f]
                let r = right[f]
                let a = max(abs(l), abs(r))
                if a > peak { peak = a }
                scratchInterleaved[f * 2] = l
                scratchInterleaved[f * 2 + 1] = r
            }

            scratchInterleaved.withUnsafeBufferPointer { ptr in
                if let base = ptr.baseAddress {
                    audio_live_push_f32(base, UInt32(frames))
                }
            }
        }

        if let cb = onPeakLevel {
            cb(min(peak, 1.0))
        }
    }

    func stop() {
        if isRunning {
            audio_live_stop()
            isRunning = false
        }
        cleanupCoreAudio()
    }

    deinit {
        stop()
    }

    private func cleanupCoreAudio() {
        if let procID = ioProcID, activeInputDeviceID != kAudioObjectUnknown {
            AudioDeviceStop(activeInputDeviceID, procID)
            AudioDeviceDestroyIOProcID(activeInputDeviceID, procID)
        }
        ioProcID = nil
        activeInputDeviceID = kAudioObjectUnknown

        if aggregateDeviceID != kAudioObjectUnknown {
            AudioHardwareDestroyAggregateDevice(aggregateDeviceID)
            aggregateDeviceID = kAudioObjectUnknown
        }

        if tapID != kAudioObjectUnknown {
            if #available(macOS 14.2, *) {
                AudioHardwareDestroyProcessTap(tapID)
            }
            tapID = kAudioObjectUnknown
        }
    }

    private func readTapUID(tapID: AudioObjectID) throws -> String {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioTapPropertyUID,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var cfStr: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        let status = AudioObjectGetPropertyData(tapID, &addr, 0, nil, &size, &cfStr)
        if status == noErr, let str = cfStr?.takeRetainedValue() as String? {
            return str
        }
        throw SystemAudioTapError.tapCreationFailed(status)
    }

    private func readTapFormat(tapID: AudioObjectID) -> AudioStreamBasicDescription {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioTapPropertyFormat,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var asbd = AudioStreamBasicDescription()
        var size = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        _ = AudioObjectGetPropertyData(tapID, &addr, 0, nil, &size, &asbd)
        return asbd
    }

    private func readDeviceInputFormat(deviceID: AudioDeviceID) -> AudioStreamBasicDescription {
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreamFormat,
            mScope: kAudioDevicePropertyScopeInput,
            mElement: kAudioObjectPropertyElementMain
        )
        var asbd = AudioStreamBasicDescription()
        var size = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        _ = AudioObjectGetPropertyData(deviceID, &addr, 0, nil, &size, &asbd)
        return asbd
    }
}
