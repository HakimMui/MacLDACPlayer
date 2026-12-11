import SwiftUI

struct SonySoundControlView: View {
    @ObservedObject var engine: EngineBridge

    var body: some View {
        VStack(spacing: 16) {
            // Header & RFCOMM Status
            HStack {
                HStack(spacing: 8) {
                    Image(systemName: "slider.vertical.3")
                        .font(.title3)
                        .foregroundColor(.yellow)
                    VStack(alignment: .leading, spacing: 2) {
                        Text("Sony WH-1000XM4 Hardware DSP")
                            .font(.headline)
                        Text(engine.mdrConnected
                             ? "Sony MDR v1 RFCOMM Connected — Live Hardware Control"
                             : (engine.isConnected ? "Connecting Sony MDR RFCOMM..." : "Connect WH-1000XM4 to adjust hardware EQ & ANC"))
                            .font(.caption)
                            .foregroundColor(engine.mdrConnected ? .green : .secondary)
                    }
                }

                Spacer()

                if !engine.firmwareVersion.isEmpty {
                    HStack(spacing: 4) {
                        Image(systemName: "cpu")
                            .font(.caption)
                            .foregroundColor(.cyan)
                        Text("FW \(engine.firmwareVersion)")
                            .font(.caption.monospaced().bold())
                            .foregroundColor(.primary)
                    }
                    .padding(.horizontal, 9)
                    .padding(.vertical, 5)
                    .background(Color(nsColor: .controlBackgroundColor))
                    .cornerRadius(8)
                    .help("WH-1000XM4 Hardware Firmware Version (MDR 0x02 0x02)")
                }

                if engine.batteryPercent >= 0 {
                    HStack(spacing: 5) {
                        Image(systemName: engine.isCharging ? "battery.100.bolt" : batteryIcon(engine.batteryPercent))
                            .foregroundColor(engine.batteryPercent <= 20 ? .red : .green)
                        Text("\(engine.batteryPercent)%")
                            .font(.subheadline.monospaced().bold())
                    }
                    .padding(.horizontal, 10)
                    .padding(.vertical, 5)
                    .background(Color(nsColor: .controlBackgroundColor))
                    .cornerRadius(8)
                }

                Button {
                    engine.refreshSonyDSP()
                } label: {
                    Image(systemName: "arrow.clockwise")
                }
                .buttonStyle(.bordered)
                .controlSize(.small)
                .disabled(!engine.mdrConnected)
                .help("Refresh EQ, ANC & Battery from headphone")
            }

            // 1. ANC / Ambient Sound Controller
            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    Text("AMBIENT SOUND CONTROL (ANC)")
                        .font(.caption2.bold())
                        .foregroundColor(.secondary)
                    Spacer()
                    Button {
                        engine.triggerNCOptimizer()
                    } label: {
                        Label("Run NC Optimizer", systemImage: "waveform.badge.magnifyingglass")
                    }
                    .buttonStyle(.bordered)
                    .controlSize(.small)
                    .disabled(!engine.mdrConnected)
                    .help("Trigger QN1 personal & barometric pressure NC calibration sweep (0x88 0x02 0x01)")
                }

                Picker("", selection: $engine.ancMode) {
                    ForEach(SonyANCModeOption.allCases) { mode in
                        Text(mode.label).tag(mode)
                    }
                }
                .pickerStyle(.segmented)
                .disabled(!engine.mdrConnected)
                .onChange(of: engine.ancMode) { _, _ in
                    engine.sendANCToHeadphone()
                }

                if engine.ancMode == .ambientSound {
                    HStack(spacing: 14) {
                        Text("Ambient Level: \(Int(engine.ambientLevel))")
                            .font(.caption.monospaced())
                            .frame(width: 120, alignment: .leading)

                        Slider(value: $engine.ambientLevel, in: 1...20, step: 1) { editing in
                            if !editing { engine.sendANCToHeadphone() }
                        }
                        .tint(.yellow)
                        .disabled(!engine.mdrConnected)

                        Toggle("Focus on Voice", isOn: $engine.voiceFocus)
                            .toggleStyle(.switch)
                            .controlSize(.small)
                            .font(.caption)
                            .disabled(!engine.mdrConnected)
                            .onChange(of: engine.voiceFocus) { _, _ in
                                engine.sendANCToHeadphone()
                            }
                    }
                    .padding(.top, 4)
                }
            }
            .padding(14)
            .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
            .cornerRadius(12)

            // 2. DSEE Extreme (AI Upscaling) Controller
            HStack(spacing: 12) {
                VStack(alignment: .leading, spacing: 4) {
                    HStack(spacing: 8) {
                        Text("DSEE EXTREME™ (AI UPSCALING)")
                            .font(.caption2.bold())
                            .foregroundColor(.secondary)

                        Text(dseeStatusBadgeText)
                            .font(.system(size: 9, weight: .black))
                            .padding(.horizontal, 6)
                            .padding(.vertical, 2)
                            .background(dseeStatusBadgeColor.opacity(0.22))
                            .foregroundColor(dseeStatusBadgeColor)
                            .cornerRadius(4)
                    }

                    Text(dseeSubtitleText)
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                Spacer()

                Toggle(engine.dseeEnabled ? "Auto" : "Off", isOn: $engine.dseeEnabled)
                    .toggleStyle(.switch)
                    .controlSize(.small)
                    .font(.caption.bold())
                    .disabled(!engine.mdrConnected)
                    .onChange(of: engine.dseeEnabled) { _, newValue in
                        engine.setDSEE(newValue)
                    }
            }
            .padding(14)
            .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
            .cornerRadius(12)

            // 3. 6-Band Equalizer (Clear Bass + 5 Bands)
            VStack(alignment: .leading, spacing: 12) {
                HStack {
                    Text("6-BAND EQUALIZER (-10 to +10 dB)")
                        .font(.caption2.bold())
                        .foregroundColor(.secondary)
                    Text(engine.mdrConnected ? "SONY HARDWARE EQ" : "OFFLINE")
                        .font(.system(size: 9, weight: .black))
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background(engine.mdrConnected ? Color.green.opacity(0.2) : Color.gray.opacity(0.2))
                        .foregroundColor(engine.mdrConnected ? .green : .secondary)
                        .cornerRadius(4)
                    Spacer()
                    Button("Flat / Reset") {
                        engine.resetEQFlat()
                    }
                    .buttonStyle(.bordered)
                    .controlSize(.small)
                    .disabled(!engine.mdrConnected)
                }

                HStack(spacing: 16) {
                    eqBandColumn(title: "Clear Bass", value: $engine.eqClearBass, accent: .orange)
                    Divider()
                    eqBandColumn(title: "400 Hz", value: $engine.eq400Hz, accent: .yellow)
                    eqBandColumn(title: "1 kHz", value: $engine.eq1kHz, accent: .yellow)
                    eqBandColumn(title: "2.5 kHz", value: $engine.eq2_5kHz, accent: .yellow)
                    eqBandColumn(title: "6.3 kHz", value: $engine.eq6_3kHz, accent: .yellow)
                    eqBandColumn(title: "16 kHz", value: $engine.eq16kHz, accent: .yellow)
                }
                .frame(maxWidth: .infinity)
                .padding(.vertical, 6)
                .opacity(engine.mdrConnected ? 1.0 : 0.45)
                .allowsHitTesting(engine.mdrConnected)
            }
            .padding(14)
            .background(Color(nsColor: .controlBackgroundColor).opacity(0.65))
            .cornerRadius(12)

            Spacer()
        }
        .padding(18)
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.35))
        .cornerRadius(12)
    }

    private func eqBandColumn(title: String, value: Binding<Double>, accent: Color) -> some View {
        VStack(spacing: 8) {
            Text(value.wrappedValue > 0 ? "+\(Int(value.wrappedValue))" : "\(Int(value.wrappedValue))")
                .font(.caption.monospaced().bold())
                .foregroundColor(value.wrappedValue == 0 ? .secondary : accent)
                .frame(width: 34)

            // Pure-SwiftUI custom vertical slider (avoids macOS NSSlider rotation clipping bugs)
            GeometryReader { geo in
                let h = max(geo.size.height, 1)
                let norm = CGFloat((value.wrappedValue + 10.0) / 20.0) // 0.0 (bottom) .. 1.0 (top)
                let clampedNorm = min(max(norm, 0), 1)
                let thumbY = (1.0 - clampedNorm) * (h - 16) + 8

                ZStack(alignment: .center) {
                    // Track background
                    Capsule()
                        .fill(Color.gray.opacity(0.3))
                        .frame(width: 6, height: h)

                    // Center 0 dB tick
                    Rectangle()
                        .fill(Color.white.opacity(0.35))
                        .frame(width: 14, height: 1)

                    // Active fill from center (0 dB) to thumb
                    let midY = h / 2.0
                    let fillHeight = abs(thumbY - midY)
                    Rectangle()
                        .fill(accent.opacity(0.9))
                        .frame(width: 6, height: fillHeight)
                        .position(x: geo.size.width / 2.0, y: (thumbY + midY) / 2.0)

                    // Thumb knob
                    Circle()
                        .fill(accent)
                        .frame(width: 16, height: 16)
                        .shadow(radius: 2)
                        .position(x: geo.size.width / 2.0, y: thumbY)
                }
                .contentShape(Rectangle())
                .gesture(
                    DragGesture(minimumDistance: 0)
                        .onChanged { g in
                            let y = min(max(g.location.y - 8, 0), h - 16)
                            let pct = 1.0 - (y / max(h - 16, 1))
                            let stepped = (Double(pct) * 20.0 - 10.0).rounded()
                            let clamped = min(max(stepped, -10.0), 10.0)
                            if value.wrappedValue != clamped {
                                value.wrappedValue = clamped
                                engine.scheduleEQWriteDebounced()
                            }
                        }
                )
            }
            .frame(width: 40, height: 118)

            Text(title)
                .font(.caption2.bold())
                .foregroundColor(.secondary)
        }
        .frame(maxWidth: .infinity)
    }

    private var dseeStatusBadgeText: String {
        if !engine.mdrConnected { return "OFFLINE" }
        if !engine.dseeEnabled { return "OFF" }
        if engine.dseeActive { return "DSP ACTIVE" }
        return "AUTO • STANDBY"
    }

    private var dseeStatusBadgeColor: Color {
        if !engine.mdrConnected || !engine.dseeEnabled { return .secondary }
        if engine.dseeActive { return .green }
        return .orange
    }

    private var dseeSubtitleText: String {
        if !engine.mdrConnected {
            return "Menunggu koneksi Sony MDR RFCOMM..."
        }
        if !engine.dseeEnabled {
            return "Nonaktif — sinyal audio diputar tanpa AI upscaling headphone."
        }
        if engine.dseeActive {
            return "DSP WH-1000XM4 melaporkan DSEE Extreme sedang AKTIF memproses audio."
        }
        return "Auto ON — DSP WH-1000XM4 Standby (tidak aktif pada stream Hi-Res 96 kHz)."
    }

    private func batteryIcon(_ pct: Int) -> String {
        if pct >= 85 { return "battery.100" }
        if pct >= 60 { return "battery.75" }
        if pct >= 35 { return "battery.50" }
        if pct >= 15 { return "battery.25" }
        return "battery.0"
    }
}
