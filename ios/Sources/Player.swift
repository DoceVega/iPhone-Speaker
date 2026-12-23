import AVFoundation

final class Player: ObservableObject {
    @Published var running = false
    @Published var status = "Stopped"
    @Published var detail: [(String, String)] = []

    private let engine = AVAudioEngine()
    private var source: AVAudioSourceNode?
    private var receiver: OpaquePointer?
    private var net: OpaquePointer?
    private var timer: Timer?
    private var observers: [NSObjectProtocol] = []

    func start(ip: String, keepAwake: Bool, rawMode: Bool, bufferMs: Double) {
        stop()
        guard let rx = ps_receiver_new() else { return }
        receiver = rx
        ps_receiver_set_floor(rx, Float(bufferMs))
        guard let link = ps_net_start(rx, ip.trimmingCharacters(in: .whitespaces), keepAwake ? 10 : 500) else {
            status = "That IP address is not valid"
            stop(keepStatus: true)
            return
        }
        net = link
        do {
            let session = AVAudioSession.sharedInstance()
            try session.setCategory(.playback, mode: rawMode ? .measurement : .default)
            try session.setPreferredSampleRate(48_000)
            try session.setPreferredIOBufferDuration(0.005)
            try session.setActive(true)

            let format = AVAudioFormat(standardFormatWithSampleRate: 48_000, channels: 2)!
            let node = AVAudioSourceNode(format: format) { _, _, frames, list -> OSStatus in
                let buffers = UnsafeMutableAudioBufferListPointer(list)
                if buffers.count >= 2,
                   let left = buffers[0].mData?.assumingMemoryBound(to: Float.self),
                   let right = buffers[1].mData?.assumingMemoryBound(to: Float.self) {
                    ps_receiver_render(rx, left, right, Int32(frames))
                }
                return noErr
            }
            source = node
            engine.attach(node)
            engine.connect(node, to: engine.mainMixerNode, format: format)
            try engine.start()
        } catch {
            status = "Audio failed: \(error.localizedDescription)"
            stop(keepStatus: true)
            return
        }
        running = true
        status = "Looking for the PC…"
        watchInterruptions()
        timer = Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { [weak self] _ in
            self?.refresh()
        }
    }

    func stop(keepStatus: Bool = false) {
        timer?.invalidate(); timer = nil
        observers.forEach(NotificationCenter.default.removeObserver); observers = []
        engine.stop()                         // render callback is finished after this
        if let node = source { engine.detach(node); source = nil }
        if let link = net { ps_net_stop(link); net = nil }
        if let rx = receiver { ps_receiver_free(rx); receiver = nil }
        try? AVAudioSession.sharedInstance().setActive(false)
        running = false
        detail = []
        if !keepStatus { status = "Stopped" }
    }

    // Calls, alarms and route changes stop the engine; bring it back.
    private func watchInterruptions() {
        let center = NotificationCenter.default
        let resume: (Notification) -> Void = { [weak self] _ in
            guard let self, self.running, !self.engine.isRunning else { return }
            try? AVAudioSession.sharedInstance().setActive(true)
            try? self.engine.start()
        }
        observers = [
            center.addObserver(forName: AVAudioSession.interruptionNotification, object: nil, queue: .main) { note in
                let raw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt
                if raw == AVAudioSession.InterruptionType.ended.rawValue { resume(note) }
            },
            center.addObserver(forName: .AVAudioEngineConfigurationChange, object: engine, queue: .main, using: resume),
        ]
    }

    private func refresh() {
        guard let rx = receiver, let link = net else { return }
        var s = ps_stats()
        ps_receiver_stats(rx, &s)
        let rtt = ps_net_rtt_ms(link)
        let session = AVAudioSession.sharedInstance()
        status = rtt < 0 ? "No answer from the PC" : "Connected"
        let ms = { (v: Double) in String(format: "%.1f ms", v) }
        detail = [
            ("Network round trip", rtt < 0 ? "–" : ms(Double(rtt))),
            ("Buffer margin", ms(Double(s.margin_ms))),
            ("Buffer headroom", ms(Double(s.headroom_ms))),
            ("iOS audio buffer", ms(session.ioBufferDuration * 1000)),
            ("iOS output delay", ms(session.outputLatency * 1000)),
            ("Dropouts", "\(s.underruns)"),
            ("Concealed audio", ms(Double(s.concealed_frames) / 48)),
            ("Repaired audio", ms(Double(s.recovered_frames) / 48)),
            ("Catch-up jumps", "\(s.skips)"),
        ]
    }
}
