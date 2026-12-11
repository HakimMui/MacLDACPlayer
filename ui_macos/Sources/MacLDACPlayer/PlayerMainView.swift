import SwiftUI
import UniformTypeIdentifiers
import AppKit
import CLDACEngine

enum LibraryViewMode: String, CaseIterable, Identifiable {
    case tracks = "Tracks"
    case albums = "Albums"

    var id: String { rawValue }
}

struct AlbumGroup: Identifiable {
    let id: String
    let title: String
    let artist: String
    let coverURL: URL?
    let entries: [(index: Int, track: TrackItem)]

    var totalDurationMs: UInt64 {
        entries.reduce(0) { $0 + $1.track.durationMs }
    }
}

struct PlayerMainView: View {
    @ObservedObject var engine: EngineBridge
    @State private var isDraggingFile = false
    @State private var isScrubbing = false
    @State private var scrubValueMs: Double = 0
    @State private var searchText: String = ""
    @State private var libraryViewMode: LibraryViewMode = .tracks
    @State private var selectedAlbumID: String? = nil
    @FocusState private var isSearchFocused: Bool

    var body: some View {
        VStack(spacing: 14) {
            // 1. Hi-Res LDAC Telemetry HUD
            telemetryHUD

            // 2. Mode Switcher + Instant Volume Control Bar
            modeAndVolumeBar

            // 3. Active Mode Content
            if engine.sourceMode == .localFiles {
                nowPlayingCard
                queueSection
            } else if engine.sourceMode == .systemAudio {
                systemAudioBridgeView
            } else {
                SonySoundControlView(engine: engine)
            }
        }
        .padding(20)
        .onDrop(of: [.fileURL], isTargeted: $isDraggingFile) { providers in
            handleDrop(providers)
        }
        .overlay(
            RoundedRectangle(cornerRadius: 12)
                .stroke(Color.yellow, lineWidth: isDraggingFile ? 3 : 0)
                .padding(8)
        )
    }

    private var telemetryHUD: some View {
        VStack(spacing: 12) {
            HStack(spacing: 12) {
                // Live Negotiated Active Codec Badge
                HStack(spacing: 10) {
                    Image(systemName: codecIconName)
                        .font(.title2)
                        .foregroundColor(codecTextColor)
                    VStack(alignment: .leading, spacing: 2) {
                        HStack(spacing: 6) {
                            Text(codecHeaderTitle)
                                .font(.caption2.bold())
                                .foregroundColor(codecTextColor.opacity(0.85))
                            if engine.activeCodec == CODEC_LDAC {
                                Text("ACTIVE")
                                    .font(.system(size: 9, weight: .black))
                                    .padding(.horizontal, 5)
                                    .padding(.vertical, 1)
                                    .background(Color.black.opacity(0.2))
                                    .foregroundColor(.black)
                                    .cornerRadius(4)
                            }
                        }
                        Text(codecDetailSubtitle)
                            .font(.system(.subheadline, design: .monospaced).bold())
                            .foregroundColor(codecTextColor)
                    }
                }
                .padding(.horizontal, 14)
                .padding(.vertical, 9)
                .background(codecBadgeBackground)
                .cornerRadius(10)

                // Advertised Headphone Codecs Pills
                if engine.remoteCodecsMask != 0 {
                    VStack(alignment: .leading, spacing: 4) {
                        HStack(spacing: 8) {
                            Text("HEADPHONE CAPABILITIES")
                                .font(.system(size: 9, weight: .bold))
                                .foregroundColor(.secondary)
                            if engine.batteryPercent >= 0 {
                                HStack(spacing: 3) {
                                    Image(systemName: engine.isCharging ? "battery.100.bolt" : "battery.75")
                                        .font(.system(size: 10))
                                        .foregroundColor(engine.batteryPercent <= 20 ? .red : .green)
                                    Text("\(engine.batteryPercent)%")
                                        .font(.system(size: 10, weight: .bold, design: .monospaced))
                                        .foregroundColor(.primary)
                                }
                            }
                        }
                        HStack(spacing: 5) {
                            codecPill("LDAC", supported: engine.remoteSupportsLDAC, active: engine.activeCodec == CODEC_LDAC)
                            codecPill("AAC",  supported: engine.remoteSupportsAAC,  active: engine.activeCodec == CODEC_AAC)
                            codecPill("SBC",  supported: engine.remoteSupportsSBC,  active: engine.activeCodec == CODEC_SBC)
                            if engine.mdrConnected {
                                dseePill
                            }
                        }
                    }
                }

                Spacer()

                // RingBuffer Health
                VStack(alignment: .trailing, spacing: 4) {
                    HStack(spacing: 6) {
                        Text("PCM RingBuffer")
                            .font(.caption2)
                            .foregroundColor(.secondary)
                        Text("\(engine.bufferFillPct)%")
                            .font(.caption.monospaced().bold())
                            .foregroundColor(engine.bufferFillPct > 20 ? .green : .orange)
                    }
                    ProgressView(value: Double(engine.bufferFillPct), total: 100.0)
                        .frame(width: 130)
                        .tint(engine.bufferFillPct > 20 ? .green : .orange)

                    Text("Pkts: \(engine.packetsPerSec)/s  •  Stalls: \(engine.recentStalls)  •  Drop: \(engine.recentDrops)")
                        .font(.caption2.monospaced())
                        .foregroundColor((engine.recentStalls > 0 || engine.recentDrops > 0) ? .orange : .secondary)
                }
            }

            // Multipoint Warning Banner if LDAC is disabled by WH-1000XM4
            if engine.isMultipointBlockingLDAC {
                HStack(spacing: 8) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .foregroundColor(.orange)
                    Text("LDAC tidak muncul dari headphone (hanya SBC/AAC). Di WH-1000XM4, matikan \"Connect to 2 devices simultaneously\" (Multipoint) di app Sony Sound Connect lalu reconnect.")
                        .font(.caption)
                        .foregroundColor(.primary)
                    Spacer()
                }
                .padding(8)
                .background(Color.orange.opacity(0.15))
                .cornerRadius(8)
            }

            // LDAC Bitrate Quality Control
            HStack {
                Text("LDAC Bitrate:")
                    .font(.caption)
                    .foregroundColor(.secondary)

                Picker("", selection: $engine.selectedQuality) {
                    ForEach(LDACQualityOption.allCases) { opt in
                        Text(opt.label).tag(opt)
                    }
                }
                .pickerStyle(.segmented)
                .frame(maxWidth: 320)

                Spacer()
            }
        }
        .padding(14)
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
        .cornerRadius(12)
    }

    private var modeAndVolumeBar: some View {
        HStack(spacing: 14) {
            Picker("", selection: $engine.sourceMode) {
                ForEach(PlayerSourceMode.allCases) { mode in
                    Text(mode.label).tag(mode)
                }
            }
            .pickerStyle(.segmented)
            .frame(maxWidth: 330)

            Spacer()

            // Instant Volume & Mute Control
            HStack(spacing: 8) {
                Button {
                    engine.toggleMute()
                } label: {
                    Image(systemName: volumeIconName)
                        .font(.subheadline)
                        .foregroundColor(engine.isMuted ? .red : .yellow)
                        .frame(width: 20)
                }
                .buttonStyle(.plain)
                .help(engine.isMuted ? "Unmute" : "Mute")

                Slider(value: $engine.volume, in: 0.0...1.0)
                    .frame(width: 120)
                    .tint(.yellow)

                if engine.isMuted {
                    Text("MUTE")
                        .font(.system(size: 10, weight: .bold, design: .monospaced))
                        .foregroundColor(.red)
                        .frame(width: 78, alignment: .trailing)
                } else if engine.avrcpConnected {
                    Text("\(Int((engine.volume * 100).rounded()))% HW")
                        .font(.system(size: 10, weight: .bold, design: .monospaced))
                        .foregroundColor(.green)
                        .frame(width: 78, alignment: .trailing)
                        .help("Synced 1:1 with WH-1000XM4 Hardware Volume (Bit-Perfect PCM)")
                } else if engine.volume >= 0.995 {
                    Text("100% BP")
                        .font(.system(size: 10, weight: .bold, design: .monospaced))
                        .foregroundColor(.green)
                        .frame(width: 78, alignment: .trailing)
                        .help("Bit-Perfect Unity Gain (0 dB, zero DSP scaling)")
                } else {
                    Text("\(Int((engine.volume * 100).rounded()))%")
                        .font(.system(size: 11, weight: .semibold, design: .monospaced))
                        .foregroundColor(.secondary)
                        .frame(width: 78, alignment: .trailing)
                }
            }
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 10)
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
        .cornerRadius(10)
    }

    private var systemAudioBridgeView: some View {
        VStack(spacing: 14) {
            // Virtual Output Device (Control Center Sound Menu) Card
            HStack(spacing: 12) {
                Image(systemName: engine.virtualDriverInstalled ? "speaker.badge.exclamationmark" : "speaker.plus.fill")
                    .font(.title2)
                    .foregroundColor(engine.virtualDriverInstalled ? .green : .yellow)

                VStack(alignment: .leading, spacing: 3) {
                    HStack(spacing: 6) {
                        Text("macOS Sound Output Device")
                            .font(.subheadline.bold())
                        if engine.virtualDriverInstalled {
                            Text("INSTALLED")
                                .font(.system(size: 9, weight: .black))
                                .padding(.horizontal, 6)
                                .padding(.vertical, 2)
                                .background(Color.green.opacity(0.25))
                                .foregroundColor(.green)
                                .cornerRadius(4)
                        }
                    }
                    Text(engine.virtualDriverInstalled
                         ? "\"WH-1000XM4 (LDAC)\" muncul di Control Center → Sound → Output (support tombol volume keyboard Mac!)."
                         : "Pasang driver audio virtual agar \"WH-1000XM4 (LDAC)\" muncul langsung di menu Sound Output macOS.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                Spacer()

                if !engine.virtualDriverInstalled || engine.virtualDriverNeedsUpdate {
                    Button {
                        engine.installVirtualDriver()
                    } label: {
                        if engine.isInstallingVirtualDriver {
                            ProgressView().scaleEffect(0.7)
                        } else {
                            Label(engine.virtualDriverNeedsUpdate ? "Update Virtual Output" : "Install Virtual Output",
                                  systemImage: "arrow.down.circle.fill")
                        }
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.yellow)
                    .foregroundColor(.black)
                    .disabled(engine.isInstallingVirtualDriver)
                } else if !engine.isVirtualDeviceSelectedAsOutput {
                    Button("Set as Mac Output") {
                        engine.selectVirtualDeviceAsMacOutput()
                    }
                    .buttonStyle(.bordered)
                    .controlSize(.small)
                } else {
                    Label("Selected in macOS", systemImage: "checkmark.circle.fill")
                        .font(.caption.bold())
                        .foregroundColor(.green)
                }
            }
            .padding(12)
            .background(Color(nsColor: .controlBackgroundColor).opacity(0.75))
            .cornerRadius(10)

            Spacer()

            ZStack {
                Circle()
                    .fill(engine.isSystemAudioActive ? Color.yellow.opacity(0.18) : Color.gray.opacity(0.15))
                    .frame(width: 82, height: 82)
                Image(systemName: engine.isSystemAudioActive ? "waveform.circle.fill" : "headphones")
                    .font(.system(size: 40))
                    .foregroundColor(engine.isSystemAudioActive ? .yellow : .secondary)
            }

            VStack(spacing: 5) {
                Text(engine.isSystemAudioActive
                     ? (engine.usingVirtualDriverCapture
                        ? "Streaming Virtual Output (WH-1000XM4 LDAC) → Dongle"
                        : "Streaming macOS System Audio → LDAC")
                     : "macOS System Audio Bridge")
                    .font(.title3.bold())
                Text("Stream Apple Music, Spotify, Tidal, YouTube, dan semua audio Mac via LDAC 990 kbps.")
                    .font(.subheadline)
                    .foregroundColor(.secondary)
                    .multilineTextAlignment(.center)
                    .frame(maxWidth: 460)
            }

            // Live Input Signal Meter
            VStack(spacing: 6) {
                HStack {
                    Text(engine.usingVirtualDriverCapture ? "VIRTUAL DEVICE INPUT LEVEL" : "SYSTEM AUDIO INPUT LEVEL")
                        .font(.caption2.bold())
                        .foregroundColor(.secondary)
                    Spacer()
                    Text(engine.isSystemAudioActive
                         ? String(format: "%.1f kHz → LDAC %.1f kHz",
                                  Double(engine.systemAudioInputRate) / 1000.0,
                                  Double(engine.sampleRate) / 1000.0)
                         : "Standby")
                        .font(.caption.monospaced())
                        .foregroundColor(engine.isSystemAudioActive ? .yellow : .secondary)
                }
                ProgressView(value: Double(engine.livePeakLevel), total: 1.0)
                    .tint(engine.livePeakLevel > 0.85 ? .red : .yellow)
            }
            .frame(maxWidth: 420)
            .padding(12)
            .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
            .cornerRadius(10)

            if !engine.virtualDriverInstalled {
                Toggle("Auto-mute MacBook speakers while streaming", isOn: $engine.muteMacSpeakers)
                    .toggleStyle(.switch)
                    .controlSize(.small)
                    .font(.subheadline)
                    .disabled(engine.isSystemAudioActive)
            }

            Button {
                engine.toggleSystemAudio()
            } label: {
                Label(
                    engine.isSystemAudioActive ? "Stop System Audio Bridge" : "Start Streaming System Audio",
                    systemImage: engine.isSystemAudioActive ? "stop.fill" : "play.fill"
                )
                .font(.headline)
                .padding(.horizontal, 18)
                .padding(.vertical, 8)
            }
            .buttonStyle(.borderedProminent)
            .tint(engine.isSystemAudioActive ? .red : .yellow)
            .foregroundColor(engine.isSystemAudioActive ? .white : .black)
            .disabled(!engine.isConnected)

            if !engine.isConnected {
                Text("Connect your WH-1000XM4 in the sidebar first.")
                    .font(.caption)
                    .foregroundColor(.orange)
            }

            if let err = engine.systemAudioError {
                HStack(spacing: 8) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .foregroundColor(.red)
                    Text(err)
                        .font(.caption)
                        .foregroundColor(.primary)
                }
                .padding(10)
                .background(Color.red.opacity(0.15))
                .cornerRadius(8)
                .frame(maxWidth: 480)
            }

            Spacer()
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .padding(18)
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.45))
        .cornerRadius(12)
    }

    private var volumeIconName: String {
        if engine.isMuted || engine.volume <= 0.001 { return "speaker.slash.fill" }
        if engine.volume < 0.35 { return "speaker.wave.1.fill" }
        if engine.volume < 0.70 { return "speaker.wave.2.fill" }
        return "speaker.wave.3.fill"
    }

    private var nowPlayingCard: some View {
        VStack(spacing: 12) {
            HStack(spacing: 14) {
                ZStack {
                    if let art = engine.currentArtwork {
                        Image(nsImage: art)
                            .resizable()
                            .aspectRatio(contentMode: .fill)
                            .frame(width: 72, height: 72)
                            .clipShape(RoundedRectangle(cornerRadius: 10))
                            .shadow(color: .black.opacity(0.35), radius: 4, y: 2)
                    } else {
                        RoundedRectangle(cornerRadius: 10)
                            .fill(LinearGradient(colors: [.indigo.opacity(0.7), .purple.opacity(0.5)],
                                                 startPoint: .topLeading, endPoint: .bottomTrailing))
                            .frame(width: 72, height: 72)
                        Image(systemName: "music.note")
                            .font(.title)
                            .foregroundColor(.white)
                    }
                }

                VStack(alignment: .leading, spacing: 4) {
                    Text(engine.currentTrack?.title ?? "No Track Loaded")
                        .font(.title3.bold())
                        .lineLimit(1)
                    Text(engine.currentTrack != nil ? trackSubtitle(engine.currentTrack!) : "Drop FLAC / DSD / WAV / ALAC files or Folders below")
                        .font(.subheadline)
                        .foregroundColor(.secondary)
                        .lineLimit(1)
                    if let track = engine.currentTrack, track.sampleRate > 0 {
                        Text(formatTrackSpec(track))
                            .font(.caption.monospaced())
                            .foregroundColor(.yellow)
                    }
                }

                Spacer()

                // Transport buttons (Shuffle, Prev, Play/Pause, Next, Repeat)
                HStack(spacing: 12) {
                    Button { engine.toggleShuffle() } label: {
                        Image(systemName: "shuffle")
                            .font(.subheadline)
                            .foregroundColor(engine.isShuffleEnabled ? .yellow : .secondary)
                    }
                    .buttonStyle(.plain)
                    .help(engine.isShuffleEnabled ? "Shuffle: On" : "Shuffle: Off")

                    Button { engine.prevTrack() } label: {
                        Image(systemName: "backward.fill").font(.title3)
                    }
                    .buttonStyle(.plain)
                    .keyboardShortcut(.leftArrow, modifiers: [.command])
                    .disabled(engine.playlist.isEmpty)
                    .help("Previous Track (⌘←)")

                    Button { engine.togglePlayPause() } label: {
                        Image(systemName: engine.isPlaying ? "pause.circle.fill" : "play.circle.fill")
                            .font(.system(size: 40))
                            .foregroundColor(.yellow)
                    }
                    .buttonStyle(.plain)
                    .keyboardShortcut(.space, modifiers: [])
                    .disabled(engine.currentTrack == nil || !engine.isConnected || isSearchFocused)
                    .help("Play / Pause (Space)")

                    Button { engine.nextTrack() } label: {
                        Image(systemName: "forward.fill").font(.title3)
                    }
                    .buttonStyle(.plain)
                    .keyboardShortcut(.rightArrow, modifiers: [.command])
                    .disabled(engine.playlist.isEmpty)
                    .help("Next Track (⌘→)")

                    Button { engine.cycleRepeatMode() } label: {
                        Image(systemName: engine.repeatMode.iconName)
                            .font(.subheadline)
                            .foregroundColor(engine.repeatMode != .off ? .yellow : .secondary)
                    }
                    .buttonStyle(.plain)
                    .help(engine.repeatMode.helpText)
                }
                .background(
                    Group {
                        if !isSearchFocused && engine.sourceMode == .localFiles {
                            Button("") { engine.seekRelative(seconds: -10) }
                                .keyboardShortcut(.leftArrow, modifiers: [])
                                .opacity(0)
                                .frame(width: 0, height: 0)
                            Button("") { engine.seekRelative(seconds: 10) }
                                .keyboardShortcut(.rightArrow, modifiers: [])
                                .opacity(0)
                                .frame(width: 0, height: 0)
                        }
                    }
                )
            }

            // Seek bar
            HStack(spacing: 10) {
                Text(formatTime(isScrubbing ? UInt64(scrubValueMs) : engine.positionMs))
                    .font(.caption.monospacedDigit())
                    .foregroundColor(.secondary)
                    .frame(width: 44, alignment: .trailing)

                Slider(
                    value: Binding(
                        get: { isScrubbing ? scrubValueMs : Double(engine.positionMs) },
                        set: { scrubValueMs = $0 }
                    ),
                    in: 0...max(Double(engine.durationMs), 1.0),
                    onEditingChanged: { editing in
                        isScrubbing = editing
                        if !editing {
                            engine.seek(toMs: UInt64(scrubValueMs))
                        }
                    }
                )
                .disabled(engine.currentTrack == nil)

                Text(formatTime(engine.durationMs))
                    .font(.caption.monospacedDigit())
                    .foregroundColor(.secondary)
                    .frame(width: 44, alignment: .leading)
            }
        }
        .padding(16)
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
        .cornerRadius(12)
    }

    private var queueSection: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 8) {
                Picker("", selection: $libraryViewMode) {
                    ForEach(LibraryViewMode.allCases) { mode in
                        Text(mode.rawValue).tag(mode)
                    }
                }
                .pickerStyle(.segmented)
                .frame(width: 150)
                .onChange(of: libraryViewMode) { _, _ in
                    selectedAlbumID = nil
                }

                if !engine.playlist.isEmpty {
                    Text(libraryViewMode == .albums
                         ? "\(albumGroups.count) albums"
                         : "\(engine.playlist.count) tracks")
                        .font(.caption2.monospaced())
                        .foregroundColor(.secondary)
                }
                Spacer()

                Menu {
                    ForEach(QueueSortOrder.allCases) { order in
                        Button {
                            engine.queueSortOrder = order
                        } label: {
                            HStack {
                                Text(order.rawValue)
                                if engine.queueSortOrder == order {
                                    Image(systemName: "checkmark")
                                }
                            }
                        }
                    }
                } label: {
                    Label(engine.queueSortOrder.rawValue, systemImage: "arrow.up.arrow.down")
                }
                .menuStyle(.borderedButton)
                .controlSize(.small)
                .help("Sort track queue")

                Button {
                    openFolderPicker()
                } label: {
                    Label("Add Folder", systemImage: "folder.badge.plus")
                }
                .buttonStyle(.bordered)
                .controlSize(.small)

                Button {
                    openFilePicker()
                } label: {
                    Label("Add Files", systemImage: "plus")
                }
                .buttonStyle(.bordered)
                .controlSize(.small)

                if !engine.playlist.isEmpty {
                    Button {
                        engine.clearPlaylist()
                    } label: {
                        Image(systemName: "trash")
                    }
                    .buttonStyle(.bordered)
                    .controlSize(.small)
                    .help("Clear queue")
                }
            }

            if !engine.playlist.isEmpty {
                HStack(spacing: 6) {
                    Image(systemName: "magnifyingglass")
                        .font(.caption)
                        .foregroundColor(.secondary)
                    TextField("Search title, artist, album...", text: $searchText)
                        .textFieldStyle(.plain)
                        .font(.subheadline)
                        .focused($isSearchFocused)
                    if !searchText.isEmpty {
                        Button {
                            searchText = ""
                        } label: {
                            Image(systemName: "xmark.circle.fill")
                                .foregroundColor(.secondary)
                        }
                        .buttonStyle(.plain)
                    }
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
                .cornerRadius(8)
            }

            if engine.playlist.isEmpty {
                VStack(spacing: 8) {
                    Image(systemName: "arrow.down.doc")
                        .font(.largeTitle)
                        .foregroundColor(.secondary)
                    Text("Drag & Drop FLAC, DSD (.dsf/.dff), ALAC, WAV, MP3 files or Folders here")
                        .font(.subheadline)
                        .foregroundColor(.secondary)
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity)
                .background(Color(nsColor: .controlBackgroundColor).opacity(0.35))
                .cornerRadius(10)
            } else if libraryViewMode == .albums {
                if let albumID = selectedAlbumID,
                   let album = albumGroups.first(where: { $0.id == albumID }) {
                    albumDetailView(album)
                } else {
                    albumsGridView
                }
            } else {
                trackListView(entries: filteredPlaylistEntries, showTrackNumber: false)
            }
        }
    }

    private var albumsGridView: some View {
        ScrollView {
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 132, maximum: 165), spacing: 14)], spacing: 16) {
                ForEach(albumGroups) { album in
                    let isPlayingThisAlbum = album.entries.contains { $0.index == engine.currentTrackIndex }
                    VStack(alignment: .leading, spacing: 6) {
                        ZStack(alignment: .bottomTrailing) {
                            if let coverURL = album.coverURL, let art = engine.artworkThumbs[coverURL] {
                                Image(nsImage: art)
                                    .resizable()
                                    .aspectRatio(contentMode: .fill)
                                    .frame(height: 132)
                                    .frame(maxWidth: .infinity)
                                    .clipped()
                                    .cornerRadius(10)
                            } else {
                                RoundedRectangle(cornerRadius: 10)
                                    .fill(LinearGradient(colors: [.indigo.opacity(0.6), .purple.opacity(0.45)],
                                                         startPoint: .topLeading, endPoint: .bottomTrailing))
                                    .frame(height: 132)
                                    .overlay(
                                        Image(systemName: "opticaldisc")
                                            .font(.system(size: 36))
                                            .foregroundColor(.white.opacity(0.85))
                                    )
                            }

                            if isPlayingThisAlbum {
                                Image(systemName: "speaker.wave.2.fill")
                                    .font(.caption.bold())
                                    .foregroundColor(.black)
                                    .padding(6)
                                    .background(Color.yellow)
                                    .clipShape(Circle())
                                    .padding(7)
                            }
                        }
                        .overlay(
                            RoundedRectangle(cornerRadius: 10)
                                .stroke(isPlayingThisAlbum ? Color.yellow : Color.white.opacity(0.08),
                                        lineWidth: isPlayingThisAlbum ? 2 : 1)
                        )
                        .shadow(color: .black.opacity(0.25), radius: 4, y: 2)

                        Text(album.title)
                            .font(.subheadline.bold())
                            .foregroundColor(isPlayingThisAlbum ? .yellow : .primary)
                            .lineLimit(1)

                        Text("\(album.artist) • \(album.entries.count) lagu")
                            .font(.caption2)
                            .foregroundColor(.secondary)
                            .lineLimit(1)
                    }
                    .padding(8)
                    .background(Color(nsColor: .controlBackgroundColor).opacity(0.55))
                    .cornerRadius(12)
                    .contentShape(Rectangle())
                    .onTapGesture {
                        selectedAlbumID = album.id
                    }
                    .contextMenu {
                        if let first = album.entries.first {
                            Button {
                                engine.selectTrack(at: first.index, autoPlay: true)
                            } label: {
                                Label("Play Album", systemImage: "play.fill")
                            }
                        }
                        Divider()
                        Button(role: .destructive) {
                            let ids = Set(album.entries.map { $0.track.id })
                            engine.removeTracks(ids: ids)
                            if selectedAlbumID == album.id {
                                selectedAlbumID = nil
                            }
                        } label: {
                            Label("Remove Album (\(album.entries.count) lagu)", systemImage: "trash")
                        }
                    }
                }
            }
            .padding(6)
        }
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.25))
        .cornerRadius(10)
    }

    private func albumDetailView(_ album: AlbumGroup) -> some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 12) {
                Button {
                    selectedAlbumID = nil
                } label: {
                    Label("Albums", systemImage: "chevron.left")
                }
                .buttonStyle(.bordered)
                .controlSize(.small)

                if let coverURL = album.coverURL, let art = engine.artworkThumbs[coverURL] {
                    Image(nsImage: art)
                        .resizable()
                        .aspectRatio(contentMode: .fill)
                        .frame(width: 48, height: 48)
                        .clipShape(RoundedRectangle(cornerRadius: 7))
                } else {
                    RoundedRectangle(cornerRadius: 7)
                        .fill(LinearGradient(colors: [.indigo.opacity(0.6), .purple.opacity(0.45)],
                                             startPoint: .topLeading, endPoint: .bottomTrailing))
                        .frame(width: 48, height: 48)
                        .overlay(Image(systemName: "opticaldisc").foregroundColor(.white))
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text(album.title)
                        .font(.headline)
                        .lineLimit(1)
                    Text("\(album.artist)  •  \(album.entries.count) lagu  •  \(formatTime(album.totalDurationMs))")
                        .font(.caption)
                        .foregroundColor(.secondary)
                        .lineLimit(1)
                }

                Spacer()

                if let first = album.entries.first {
                    Button {
                        engine.selectTrack(at: first.index, autoPlay: true)
                    } label: {
                        Label("Play Album", systemImage: "play.fill")
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.yellow)
                    .foregroundColor(.black)
                    .controlSize(.small)
                    .disabled(!engine.isConnected)
                }

                Button(role: .destructive) {
                    let ids = Set(album.entries.map { $0.track.id })
                    selectedAlbumID = nil
                    engine.removeTracks(ids: ids)
                } label: {
                    Image(systemName: "trash")
                }
                .buttonStyle(.bordered)
                .controlSize(.small)
                .help("Remove this entire album from queue")
            }
            .padding(10)
            .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
            .cornerRadius(10)

            trackListView(entries: album.entries, showTrackNumber: true)
        }
    }

    private func trackListView(entries: [(index: Int, track: TrackItem)], showTrackNumber: Bool) -> some View {
        List {
            ForEach(Array(entries.enumerated()), id: \.element.track.id) { localIdx, entry in
                let idx = entry.index
                let track = entry.track
                HStack(spacing: 10) {
                    if showTrackNumber {
                        if engine.currentTrackIndex == idx {
                            Image(systemName: "speaker.wave.2.fill")
                                .font(.caption)
                                .foregroundColor(.yellow)
                                .frame(width: 24)
                        } else {
                            Text("\(localIdx + 1)")
                                .font(.caption.monospacedDigit())
                                .foregroundColor(.secondary)
                                .frame(width: 24)
                        }
                    } else {
                        ZStack {
                            if let thumb = engine.artworkThumbs[track.url] {
                                Image(nsImage: thumb)
                                    .resizable()
                                    .aspectRatio(contentMode: .fill)
                                    .frame(width: 32, height: 32)
                                    .clipShape(RoundedRectangle(cornerRadius: 5))
                            } else {
                                RoundedRectangle(cornerRadius: 5)
                                    .fill(Color.gray.opacity(0.2))
                                    .frame(width: 32, height: 32)
                                Image(systemName: "music.note")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                            if engine.currentTrackIndex == idx {
                                RoundedRectangle(cornerRadius: 5)
                                    .fill(Color.black.opacity(0.5))
                                    .frame(width: 32, height: 32)
                                Image(systemName: "speaker.wave.2.fill")
                                    .font(.caption)
                                    .foregroundColor(.yellow)
                            }
                        }
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Text(track.title)
                            .font(.subheadline.weight(engine.currentTrackIndex == idx ? .semibold : .regular))
                            .foregroundColor(engine.currentTrackIndex == idx ? .yellow : .primary)
                            .lineLimit(1)
                        Text(showTrackNumber ? track.artist : trackSubtitle(track))
                            .font(.caption)
                            .foregroundColor(.secondary)
                            .lineLimit(1)
                    }

                    Spacer()

                    if track.sampleRate > 0 {
                        Text(formatTrackQueueSpec(track))
                            .font(.caption.monospaced())
                            .foregroundColor(.secondary)
                    }
                    Text(track.durationMs > 0 ? formatTime(track.durationMs) : "--:--")
                        .font(.caption.monospacedDigit())
                        .foregroundColor(.secondary)
                        .frame(width: 46, alignment: .trailing)

                    Button {
                        engine.removeTrack(id: track.id)
                    } label: {
                        Image(systemName: "xmark")
                            .font(.system(size: 10, weight: .semibold))
                            .foregroundColor(.secondary.opacity(0.7))
                    }
                    .buttonStyle(.plain)
                    .help("Remove from queue")
                }
                .contentShape(Rectangle())
                .onTapGesture {
                    engine.selectTrack(at: idx, autoPlay: true)
                }
                .contextMenu {
                    Button {
                        engine.selectTrack(at: idx, autoPlay: true)
                    } label: {
                        Label("Play Now", systemImage: "play.fill")
                    }
                    Button {
                        NSWorkspace.shared.activateFileViewerSelecting([track.url])
                    } label: {
                        Label("Reveal in Finder", systemImage: "folder")
                    }
                    Divider()
                    Button(role: .destructive) {
                        engine.removeTrack(id: track.id)
                    } label: {
                        Label("Remove from Queue", systemImage: "trash")
                    }
                }
            }
        }
        .listStyle(.inset)
        .cornerRadius(10)
    }

    private var albumGroups: [AlbumGroup] {
        var buckets: [String: (title: String, artist: String, entries: [(index: Int, track: TrackItem)])] = [:]
        var orderKeys: [String] = []

        for entry in filteredPlaylistEntries {
            let rawAlbum = entry.track.album.trimmingCharacters(in: .whitespacesAndNewlines)
            let hasValidAlbum = !rawAlbum.isEmpty && rawAlbum != "Unknown Album" && rawAlbum.uppercased() != entry.track.codecName.uppercased()
            let folderName = entry.track.url.deletingLastPathComponent().lastPathComponent
            let albumTitle = hasValidAlbum ? rawAlbum : (folderName.isEmpty ? "Singles" : folderName)
            let key = albumTitle.lowercased()

            if buckets[key] == nil {
                buckets[key] = (title: albumTitle, artist: entry.track.artist, entries: [entry])
                orderKeys.append(key)
            } else {
                buckets[key]!.entries.append(entry)
            }
        }

        return orderKeys.compactMap { key in
            guard let b = buckets[key] else { return nil }
            let cover = b.entries.first(where: { engine.artworkThumbs[$0.track.url] != nil })?.track.url
                ?? b.entries.first?.track.url
            return AlbumGroup(id: key, title: b.title, artist: b.artist, coverURL: cover, entries: b.entries)
        }
    }

    private var filteredPlaylistEntries: [(index: Int, track: TrackItem)] {
        let q = searchText.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return engine.playlist.enumerated().compactMap { idx, track in
            if q.isEmpty { return (idx, track) }
            if track.title.lowercased().contains(q) ||
               track.artist.lowercased().contains(q) ||
               track.album.lowercased().contains(q) ||
               track.codecName.lowercased().contains(q) {
                return (idx, track)
            }
            return nil
        }
    }

    private func trackSubtitle(_ track: TrackItem) -> String {
        let alb = track.album.trimmingCharacters(in: .whitespacesAndNewlines)
        if !alb.isEmpty && alb != "Unknown Album" && alb.uppercased() != track.codecName.uppercased() {
            return "\(track.artist) • \(alb)"
        }
        return track.artist
    }

    private func openFolderPicker() {
        let panel = NSOpenPanel()
        panel.allowsMultipleSelection = true
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.prompt = "Add Folder"
        if panel.runModal() == .OK {
            engine.addFiles(panel.urls)
        }
    }

    private func openFilePicker() {
        let panel = NSOpenPanel()
        panel.allowsMultipleSelection = true
        panel.canChooseDirectories = false
        var types: [UTType] = [.audio]
        for ext in ["dsf", "dff", "dsd", "wv", "ape", "flac"] {
            if let ut = UTType(filenameExtension: ext) {
                types.append(ut)
            }
        }
        panel.allowedContentTypes = types
        if panel.runModal() == .OK {
            engine.addFiles(panel.urls)
        }
    }

    private func handleDrop(_ providers: [NSItemProvider]) -> Bool {
        var found = false
        for provider in providers {
            if provider.hasItemConformingToTypeIdentifier(UTType.fileURL.identifier) {
                found = true
                provider.loadItem(forTypeIdentifier: UTType.fileURL.identifier, options: nil) { item, _ in
                    if let data = item as? Data, let url = URL(dataRepresentation: data, relativeTo: nil) {
                        DispatchQueue.main.async {
                            engine.addFiles([url])
                        }
                    }
                }
            }
        }
        return found
    }

    private func formatTrackSpec(_ track: TrackItem) -> String {
        if track.codecName.hasPrefix("DSD") {
            let mhz = Double(track.sampleRate * 8) / 1_000_000.0
            return String(format: "%@ • 1-bit / %.1f MHz (→ 24-bit LDAC)", track.codecName, mhz)
        }
        return String(format: "%@ • %d-bit • %.1f kHz",
                      track.codecName, track.bitDepth, Double(track.sampleRate) / 1000.0)
    }

    private func formatTrackQueueSpec(_ track: TrackItem) -> String {
        if track.codecName.hasPrefix("DSD") {
            return track.codecName
        }
        return String(format: "%db/%.1fk", track.bitDepth, Double(track.sampleRate) / 1000.0)
    }

    private func formatTime(_ ms: UInt64) -> String {
        let totalSec = ms / 1000
        let mins = totalSec / 60
        let secs = totalSec % 60
        return String(format: "%d:%02d", mins, secs)
    }

    private var codecIconName: String {
        if engine.activeCodec == CODEC_LDAC { return "waveform.badge.mic" }
        if engine.isMultipointBlockingLDAC  { return "exclamationmark.triangle.fill" }
        if engine.engineState == ENGINE_STATE_CONNECTING { return "antenna.radiowaves.left.and.right" }
        return "headphones"
    }

    private var codecHeaderTitle: String {
        if engine.activeCodec == CODEC_LDAC { return "CODEC: LDAC HI-RES" }
        if engine.isMultipointBlockingLDAC  { return "CODEC: LDAC BLOCKED" }
        if engine.engineState == ENGINE_STATE_CONNECTING { return "CODEC: NEGOTIATING" }
        return "ACTIVE CODEC: NONE"
    }

    private var codecDetailSubtitle: String {
        if engine.activeCodec == CODEC_LDAC {
            let eqTag = engine.liveEQMID == 0 ? "HQ" : (engine.liveEQMID == 1 ? "SQ" : "MQ")
            return String(format: "%d-bit / %.1f kHz • %d kbps (%@)",
                          engine.bitDepth,
                          Double(engine.sampleRate) / 1000.0,
                          engine.activeBitrate / 1000,
                          eqTag)
        }
        if engine.isMultipointBlockingLDAC {
            return "Multipoint ON? (Only SBC/AAC)"
        }
        if engine.engineState == ENGINE_STATE_CONNECTING {
            return "Querying AVDTP Capabilities..."
        }
        return "Connect Headphone to Negotiate"
    }

    private var codecTextColor: Color {
        if engine.activeCodec == CODEC_LDAC { return .black }
        return .white
    }

    @ViewBuilder
    private var codecBadgeBackground: some View {
        if engine.activeCodec == CODEC_LDAC {
            LinearGradient(
                colors: [Color(red: 0.98, green: 0.80, blue: 0.28), Color(red: 0.85, green: 0.62, blue: 0.14)],
                startPoint: .topLeading,
                endPoint: .bottomTrailing
            )
        } else if engine.isMultipointBlockingLDAC {
            Color.red.opacity(0.75)
        } else if engine.engineState == ENGINE_STATE_CONNECTING {
            Color.orange.opacity(0.75)
        } else {
            Color.gray.opacity(0.35)
        }
    }

    private func codecPill(_ label: String, supported: Bool, active: Bool) -> some View {
        Text(label)
            .font(.system(size: 10, weight: .bold, design: .monospaced))
            .padding(.horizontal, 7)
            .padding(.vertical, 3)
            .background(active ? Color.yellow : (supported ? Color.green.opacity(0.25) : Color.gray.opacity(0.2)))
            .foregroundColor(active ? .black : (supported ? .green : .secondary))
            .cornerRadius(5)
    }

    private var dseePill: some View {
        let enabled = engine.dseeEnabled
        let active = engine.dseeActive
        let label = active ? "DSEE ON" : (enabled ? "DSEE STBY" : "DSEE OFF")
        return Text(label)
            .font(.system(size: 10, weight: .bold, design: .monospaced))
            .padding(.horizontal, 7)
            .padding(.vertical, 3)
            .background(active ? Color.cyan : Color.gray.opacity(0.2))
            .foregroundColor(active ? .black : (enabled ? .orange : .secondary))
            .cornerRadius(5)
            .help(active
                  ? "DSEE Extreme: ACTIVE (dilaporkan langsung oleh DSP WH-1000XM4)"
                  : (enabled
                     ? "DSEE Extreme: Auto (Standby — DSP WH-1000XM4 menonaktifkan DSEE di stream 96 kHz)"
                     : "DSEE Extreme: Off"))
    }
}
