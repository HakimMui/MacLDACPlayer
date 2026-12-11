import SwiftUI
import CLDACEngine

struct DongleSidebarView: View {
    @ObservedObject var engine: EngineBridge
    @State private var manualMAC: String = ""

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            // Dongle Status Card
            VStack(alignment: .leading, spacing: 8) {
                HStack {
                    Image(systemName: "antenna.radiowaves.left.and.right")
                        .foregroundColor(engine.donglePresent ? .green : .orange)
                    Text("USB HCI Dongle")
                        .font(.headline)
                    Spacer()
                    Circle()
                        .fill(statusColor)
                        .frame(width: 9, height: 9)
                }

                Text(engine.donglePresent ? "Realtek RTL8761BU (0x0bda:0x8771)" : "Dongle Not Detected")
                    .font(.caption.monospaced())
                    .foregroundColor(.secondary)

                Text(engine.statusMessage)
                    .font(.caption)
                    .foregroundColor(.primary)
                    .lineLimit(2)
            }
            .padding(12)
            .background(Color(nsColor: .controlBackgroundColor).opacity(0.7))
            .cornerRadius(10)

            // Quick Reconnect Saved Headphone
            if !engine.lastConnectedMAC.isEmpty {
                VStack(alignment: .leading, spacing: 6) {
                    Text("SAVED HEADPHONE")
                        .font(.caption2.bold())
                        .foregroundColor(.secondary)

                    HStack {
                        Image(systemName: "headphones")
                            .foregroundColor(.yellow)
                        VStack(alignment: .leading, spacing: 2) {
                            Text(engine.lastConnectedName)
                                .font(.subheadline.bold())
                                .lineLimit(1)
                            Text(engine.lastConnectedMAC)
                                .font(.caption2.monospaced())
                                .foregroundColor(.secondary)
                                .lineLimit(1)
                                .minimumScaleFactor(0.75)
                        }
                        Spacer(minLength: 6)
                        if engine.isConnected && (engine.connectedDeviceMAC == nil || engine.connectedDeviceMAC?.caseInsensitiveCompare(engine.lastConnectedMAC) == .orderedSame) {
                            Button("Disconnect") {
                                engine.disconnect()
                            }
                            .buttonStyle(.bordered)
                            .controlSize(.small)
                            .fixedSize()
                        } else {
                            HStack(spacing: 4) {
                                Button("Connect") {
                                    engine.connect(mac: engine.lastConnectedMAC, name: engine.lastConnectedName)
                                }
                                .buttonStyle(.borderedProminent)
                                .controlSize(.small)
                                .fixedSize()
                                .disabled(!engine.donglePresent)

                                Button {
                                    engine.forgetSavedDevice()
                                } label: {
                                    Image(systemName: "trash")
                                }
                                .buttonStyle(.bordered)
                                .controlSize(.small)
                                .fixedSize()
                                .help("Forget saved device")
                            }
                        }
                    }
                    .padding(10)
                    .background(Color.yellow.opacity(0.1))
                    .cornerRadius(8)
                }
            }

            // Scan Header
            HStack {
                Text("NEARBY BLUETOOTH")
                    .font(.caption2.bold())
                    .foregroundColor(.secondary)
                Spacer()
                if engine.isScanning {
                    ProgressView()
                        .scaleEffect(0.6)
                    Button("Stop") { engine.stopScan() }
                        .buttonStyle(.bordered)
                        .controlSize(.small)
                } else {
                    Button {
                        engine.startScan()
                    } label: {
                        Label("Scan", systemImage: "magnifyingglass")
                    }
                    .buttonStyle(.bordered)
                    .controlSize(.small)
                    .disabled(!engine.donglePresent)
                }
            }

            // Discovered Devices List
            List(engine.discoveredDevices) { device in
                HStack(spacing: 10) {
                    Image(systemName: device.isAudioSink ? "headphones" : "dot.radiowaves.left.and.right")
                        .foregroundColor(device.isAudioSink ? .yellow : .secondary)
                        .frame(width: 20)

                    VStack(alignment: .leading, spacing: 2) {
                        HStack(spacing: 4) {
                            Text(device.name)
                                .font(.subheadline.weight(device.isAudioSink ? .semibold : .regular))
                                .lineLimit(1)
                            if device.rssi != 0 {
                                Text("\(device.rssi)dBm")
                                    .font(.system(size: 9, design: .monospaced))
                                    .foregroundColor(.secondary)
                                    .lineLimit(1)
                            }
                        }
                        Text(device.id)
                            .font(.caption2.monospaced())
                            .foregroundColor(.secondary)
                            .lineLimit(1)
                            .minimumScaleFactor(0.75)
                    }

                    Spacer(minLength: 4)

                    if engine.isConnected && engine.connectedDeviceMAC?.caseInsensitiveCompare(device.id) == .orderedSame {
                        Button("Disconnect") { engine.disconnect() }
                            .buttonStyle(.bordered)
                            .controlSize(.mini)
                            .fixedSize()
                    } else {
                        Button("Connect") {
                            engine.connect(mac: device.id, name: device.name)
                        }
                        .buttonStyle(.borderedProminent)
                        .controlSize(.mini)
                        .fixedSize()
                    }
                }
                .padding(.vertical, 3)
            }
            .listStyle(.inset)
            .cornerRadius(8)

            // Manual MAC fallback
            HStack(spacing: 6) {
                TextField("AA:BB:CC:DD:EE:FF", text: $manualMAC)
                    .textFieldStyle(.roundedBorder)
                    .font(.caption.monospaced())
                Button("Go") {
                    let trimmed = manualMAC.trimmingCharacters(in: .whitespacesAndNewlines)
                    if !trimmed.isEmpty {
                        engine.connect(mac: trimmed)
                    }
                }
                .buttonStyle(.bordered)
                .controlSize(.small)
                .disabled(manualMAC.isEmpty || !engine.donglePresent)
            }
        }
        .padding(14)
        .frame(minWidth: 270)
    }

    private var statusColor: Color {
        switch engine.engineState {
        case ENGINE_STATE_STREAMING:       return .green
        case ENGINE_STATE_CONNECTED_READY: return .yellow
        case ENGINE_STATE_DONGLE_READY:    return .blue
        case ENGINE_STATE_SCANNING, ENGINE_STATE_CONNECTING: return .orange
        case ENGINE_STATE_ERROR:           return .red
        default:                           return .gray
        }
    }
}
