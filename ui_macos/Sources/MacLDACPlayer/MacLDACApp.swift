import SwiftUI
import AppKit

final class AppDelegate: NSObject, NSApplicationDelegate {
    private var audioActivity: NSObjectProtocol?

    func applicationDidFinishLaunching(_ notification: Notification) {
        // Prevent macOS App Nap & timer coalescing when app is minimized or in background
        // (essential for 5.333 ms real-time LDAC 990 kbps Bluetooth pacing!)
        audioActivity = ProcessInfo.processInfo.beginActivity(
            options: [.userInitiated, .latencyCritical, .idleSystemSleepDisabled],
            reason: "Real-time 990 kbps LDAC Bluetooth Hi-Res Audio Streaming"
        )
    }

    func applicationWillTerminate(_ notification: Notification) {
        if let token = audioActivity {
            ProcessInfo.processInfo.endActivity(token)
            audioActivity = nil
        }
        Task { @MainActor in
            EngineBridge.shared.shutdownEngine()
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return true
    }
}

@main
struct MacLDACApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var appDelegate

    var body: some Scene {
        WindowGroup("MacLDACPlayer • Hi-Res LDAC Transmitter") {
            ContentView()
        }
        .windowStyle(.titleBar)
    }
}
