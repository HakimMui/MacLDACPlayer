import SwiftUI

struct ContentView: View {
    @ObservedObject var engine = EngineBridge.shared

    var body: some View {
        NavigationSplitView {
            DongleSidebarView(engine: engine)
        } detail: {
            PlayerMainView(engine: engine)
        }
        .frame(minWidth: 880, minHeight: 560)
        .preferredColorScheme(.dark)
        .onAppear {
            engine.startEngine()
        }
    }
}
