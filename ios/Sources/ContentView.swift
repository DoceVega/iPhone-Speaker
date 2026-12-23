import SwiftUI

struct ContentView: View {
    @ObservedObject var player: Player
    @AppStorage("ip") private var ip = ""
    @AppStorage("keepAwake") private var keepAwake = true
    @AppStorage("rawMode") private var rawMode = false

    var body: some View {
        NavigationStack {
            Form {
                Section("PC address") {
                    TextField("192.168.1.20", text: $ip)
                        .keyboardType(.numbersAndPunctuation)
                        .autocorrectionDisabled()
                        .disabled(player.running)
                }
                Section {
                    Toggle("Keep Wi-Fi awake", isOn: $keepAwake)
                    Toggle("Raw audio mode", isOn: $rawMode)
                } header: {
                    Text("Experiments")
                } footer: {
                    Text("Changes apply on the next start. Raw mode may lower delay but can sound quieter.")
                }
                .disabled(player.running)
                Section {
                    Button(player.running ? "Stop" : "Start") {
                        if player.running { player.stop() }
                        else { player.start(ip: ip, keepAwake: keepAwake, rawMode: rawMode) }
                    }
                    .disabled(ip.isEmpty)
                    Text(player.status).foregroundStyle(.secondary)
                }
                if !player.detail.isEmpty {
                    Section("Live numbers") {
                        ForEach(player.detail, id: \.0) { row in
                            LabeledContent(row.0, value: row.1)
                        }
                    }
                }
            }
            .navigationTitle("PhoneSpeaker")
        }
    }
}
