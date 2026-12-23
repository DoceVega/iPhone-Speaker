import SwiftUI

@main
struct PhoneSpeakerApp: App {
    @StateObject private var player = Player()
    var body: some Scene {
        WindowGroup { ContentView(player: player) }
    }
}
