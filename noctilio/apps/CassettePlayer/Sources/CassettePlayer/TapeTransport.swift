//
// TapeTransport.swift
// CassettePlayer
//
// ████████████████████████████████████████████████████████████████████████████
// ██  THE CASSETTE TRANSPORT — RENDERED BY THE NOCTILIO C ENGINE           ██
// ████████████████████████████████████████████████████████████████████████████
//
// The audio is NOT played by an AVAudioPlayerNode any more: it is rendered
// by the REAL Noctilio engine (noctilio_process) and delivered to the
// hardware by an AVAudioSourceNode. Everything a tape deck does — varispeed
// (tape speed), independent pitch, seeking, looping, the master bus, the
// meters — is the engine's own feature, not an approximation of it.
//
//   • speed        → noctilio_track_set_rate(0, speed)
//                    REAL tape speed: the render path resamples the decoded
//                    chunk through the track's persistent resampler, so the
//                    pitch follows the speed, exactly like a cassette.
//   • pitchSemitones → noctilio_track_set_pitch(0, semitones)
//                    REAL independent pitch: a streaming phase vocoder that
//                    changes the pitch WITHOUT changing the duration.
//
// AUDIO DELIVERY
//   AVAudioEngine
//     └─ AVAudioSourceNode (format = the ENGINE's sample rate)
//          └─ mainMixerNode  (converts the engine's rate to the hardware
//                             rate — the same trick the old player-node
//                             transport used)
//               └─ outputNode
//   The source node's render block calls NoctilioPlaybackEngine.render —
//   RT-safe: no allocation, no lock, no Swift allocation inside the block.
//
// SAMPLE RATE — the engine does NOT resample. The decoded chunk is copied
// straight into the mix buffer, so the engine MUST run at the source file's
// sample rate. `configure(url:)` reads the file's rate and starts the
// engine at THAT rate; a tape whose rate differs from the running engine
// is converted to a temporary 16-bit PCM WAV at the engine's rate.
//
// POSITION — `pollFrame()` returns the engine's own source cursor
// (noctilio_track_position_frames). With the pitch vocoder engaged the
// HEARD audio trails that cursor by the vocoder latency: the engine's
// documented pre-latency contract, kept as-is rather than silently
// "corrected" in the UI.
//
// METERS — the engine's bus correlation / level meters are read on the MAIN
// thread at ~25 Hz and pushed through `onMeters`. They are never read from
// the audio thread (the engine documents that a torn read self-heals, but
// the render thread has no business doing UI work).

import AVFoundation
import CNoctilio
import Foundation

final class TapeTransport {
    enum State: Equatable {
        case stopped, playing, paused
    }

    private(set) var state: State = .stopped

    /// Varispeed 0.5...2.0 (cassette pitch/speed knob). Pitch follows speed.
    var speed: Float = 1.0 {
        didSet {
            let clamped = min(2.0, max(0.5, speed))
            if clamped != speed { speed = clamped }
            applySpeed()
        }
    }

    /// Independent pitch shift, -12...+12 semitones (0 = off, the vocoder
    /// is bypassed entirely).
    var pitchSemitones: Float = 0.0 {
        didSet {
            let clamped = min(12.0, max(-12.0, pitchSemitones))
            if clamped != pitchSemitones { pitchSemitones = clamped }
            applyPitch()
        }
    }

    private(set) var loopEnabled = false
    /// Loop region in absolute input frames (nil = whole file).
    private(set) var loopRange: (start: Double, end: Double)?

    var onStateChange: ((State) -> Void)?
    var onError: ((String) -> Void)?
    /// Pushed at ~25 Hz while the transport is playing.
    var onMeters: ((EngineMeters) -> Void)?

    enum TransportError: LocalizedError {
        case cannotReadFormat(String)
        case engineInitFailed(String)
        case engineLoadFailed(String)

        var errorDescription: String? {
            switch self {
            case .cannotReadFormat(let detail):
                return "The tape's format could not be read: \(detail)"
            case .engineInitFailed(let detail):
                return "The Noctilio engine could not start: \(detail)"
            case .engineLoadFailed(let detail):
                return "The Noctilio engine could not open this tape: \(detail)"
            }
        }
    }

    // MARK: - Engine / audio graph

    private let engine = NoctilioPlaybackEngine.shared

    private var audioEngine: AVAudioEngine?
    private var sourceNode: AVAudioSourceNode?
    /// Scratch for the render block (pre-allocated, never grown on the
    /// audio thread).
    private var scratch: UnsafeMutablePointer<noctilio_stereo_f32_t>?
    private var scratchCapacity = 0
    private let maxRenderFrames = 8192

    /// The rate the engine runs at — the rate of the loaded tape.
    private(set) var sourceRate: Int = 0
    private var loadedURL: URL?

    /// The 25 Hz ticker: it drives the loop re-arm and the meter push.
    private var ticker: Timer?

    // MARK: - State

    var duration: Double {
        guard isFileLoaded else { return 0 }
        // The engine's length is in ENGINE frames; the engine runs at the
        // tape's rate, so the tape's duration is that in seconds.
        let rate = engine.sampleRate > 0 ? engine.sampleRate : sourceRate
        guard rate > 0 else { return 0 }
        return durationFrames / Double(rate)
    }

    /// The tape's length in SOURCE frames.
    ///
    /// This is the frame-domain twin of `duration`. Every frame-domain
    /// bound (a seek target, a loop end) must be clamped against THIS,
    /// never against `duration` — the two are different units, and mixing
    /// them clamps an 8-second seek to 8 FRAMES (i.e. to zero).
    var durationFrames: Double {
        guard isFileLoaded else { return 0 }
        return Double(engine.lengthFrames(deck: 0))
    }

    var isFileLoaded: Bool { loadedURL != nil }

    deinit {
        ticker?.invalidate()
        ticker = nil
        teardownAudioGraph()
        if let scratch {
            scratch.deallocate()
            self.scratch = nil
        }
    }

    // MARK: - Configuration

    /// Open the tape: start the engine at the FILE's sample rate (the
    /// engine does not resample) and load it into deck 0.
    func configure(url: URL) throws {
        // A new tape replaces the old one: drop the previous graph and the
        // previous engine state.
        teardownAudioGraph()
        ticker?.invalidate()
        ticker = nil
        state = .stopped

        let rate = try Self.sourceSampleRate(url)
        guard engine.start(sampleRate: rate, bufferFrames: 512) else {
            throw TransportError.engineInitFailed(engine.lastError ?? "unknown error")
        }
        guard engine.load(deck: 0, url: url) else {
            throw TransportError.engineLoadFailed(engine.lastError ?? "unknown error")
        }
        sourceRate = rate
        loadedURL = url

        // Re-apply the transport's own controls (the engine was re-armed).
        applySpeed()
        applyPitch()

        prepareAudioGraph(rate: rate)
        onStateChange?(state)
    }

    // MARK: - Transport controls

    func play() {
        guard isFileLoaded else { return }
        guard state != .playing else { return }
        guard let audioEngine else {
            onError?("The audio graph is not available — the Noctilio engine has no output path.")
            return
        }
        if !audioEngine.isRunning {
            do {
                try audioEngine.start()
            } catch {
                onError?("Audio output unavailable: \(error.localizedDescription)")
                return
            }
        }
        // A fresh listening window: the engine's meters measure "since the
        // last reset", so they are zeroed when the deck starts rolling.
        if state == .stopped { engine.resetMeters() }
        guard engine.play(deck: 0) else {
            onError?(engine.lastError ?? "the engine refused to play deck A")
            return
        }
        state = .playing
        onStateChange?(state)
        startTicker()
    }

    func pause() {
        guard state == .playing else { return }
        engine.pause(deck: 0)
        state = .paused
        onStateChange?(state)
        stopTicker()
    }

    /// Stop and rewind to the beginning (a deck's stop button). The engine
    /// rewinds the source cursor and re-arms the tape phase.
    func stop() {
        engine.stop(deck: 0)
        state = .stopped
        onStateChange?(state)
        stopTicker()
    }

    /// Scrub: jump to a source frame, staying in the current play/stop/pause
    /// state. The engine's own seek is in milliseconds, so the frame is
    /// converted with the tape's rate.
    func seek(toFrame frame: Double) {
        guard isFileLoaded else { return }
        // The clamp is in FRAMES: `duration` is in seconds and clamping a
        // frame count against it pinned every scrub to the first few
        // frames — the playhead snapped back to zero on every drag.
        let clamped = min(max(0, frame), durationFrames)
        if !engine.seek(deck: 0, frame: clamped) {
            onError?(engine.lastError ?? "the engine refused the seek")
        }
    }

    func setLoop(enabled: Bool, range: (start: Double, end: Double)? = nil) {
        loopEnabled = enabled
        loopRange = range
        if enabled {
            // Re-arm: if we are parked at/past the loop end, hop back to the
            // start of the region. The end is in FRAMES (the loop range is
            // frame-domain), so it is bounded by the tape's frame count.
            let end = range?.end ?? durationFrames
            if state == .stopped, pollFrame() >= end, end > 0 {
                seek(toFrame: range?.start ?? 0)
            }
        }
        onStateChange?(state)
    }

    /// Drop any loop state (new file loaded).
    func clearLoop() {
        loopEnabled = false
        loopRange = nil
    }

    /// The playhead position in absolute SOURCE frames, straight from the
    /// engine's own cursor.
    ///
    /// The engine's contract: this is the PRE-LATENCY source cursor. With
    /// the pitch vocoder engaged the heard audio trails it by the vocoder
    /// latency (position − latency(), clamped at 0). The UI shows the
    /// engine's cursor; the lag is the engine's documented behaviour, not
    /// a bug to paper over.
    func pollFrame() -> Double {
        guard isFileLoaded else { return 0 }
        return engine.positionFrames(deck: 0)
    }

    // MARK: - Ticker (loop re-arm + meters)

    private func startTicker() {
        ticker?.invalidate()
        let t = Timer(timeInterval: 0.04, repeats: true) { [weak self] _ in
            self?.tick()
        }
        RunLoop.main.add(t, forMode: .common)
        ticker = t
    }

    private func stopTicker() {
        ticker?.invalidate()
        ticker = nil
    }

    private func tick() {
        guard state == .playing else { return }
        let position = pollFrame()

        // End of tape: the engine stops the deck itself when the source
        // runs out (the track state flips to STOPPED).
        if let st = engine.trackState(0), st.state == NOCTILIO_TRACK_STOPPED {
            if loopEnabled {
                // Re-arm: the region (or the whole tape) starts rolling
                // again. This is the engine's equivalent of the old
                // segment-completion handler.
                engine.seek(deck: 0, frame: loopRange?.start ?? 0)
                engine.play(deck: 0)
            } else {
                state = .stopped
                onStateChange?(state)
                stopTicker()
                return
            }
        }

        // Loop boundary while still rolling (the engine does not stop the
        // deck at the region end — the transport owns that).
        if loopEnabled, let range = loopRange, range.end > range.start,
           position >= range.end {
            engine.seek(deck: 0, frame: range.start)
            engine.play(deck: 0)
        }

        // Meters — read on the MAIN thread, never on the audio thread.
        onMeters?(engine.meters())
    }

    // MARK: - Control application

    private func applySpeed() {
        guard engine.isRunning else { return }
        engine.setTrackRate(0, rate: speed)
    }

    private func applyPitch() {
        guard engine.isRunning else { return }
        engine.setTrackPitch(0, semitones: pitchSemitones)
    }

    // MARK: - Audio graph

    /// The file's own sample rate. The engine must run at exactly this
    /// rate: it does not resample.
    private static func sourceSampleRate(_ url: URL) throws -> Int {
        if let header = try? WAVLoader.readHeader(url: url), header.sampleRate > 0 {
            return Int(header.sampleRate)
        }
        do {
            let file = try AVAudioFile(forReading: url)
            let rate = file.processingFormat.sampleRate
            guard rate > 0 else {
                throw TransportError.cannotReadFormat("sample rate is 0")
            }
            return Int(rate.rounded())
        } catch let error as TransportError {
            throw error
        } catch {
            throw TransportError.cannotReadFormat(error.localizedDescription)
        }
    }

    /// Build the AVAudioEngine graph: a source node at the ENGINE's rate,
    /// connected to the main mixer (which converts to the hardware rate).
    private func prepareAudioGraph(rate: Int) {
        teardownAudioGraph()

        let graph = AVAudioEngine()
        guard let format = AVAudioFormat(standardFormatWithSampleRate: Double(rate),
                                         channels: 2) else {
            onError?("Could not create an audio format at \(rate) Hz")
            return
        }

        if scratch == nil || scratchCapacity < maxRenderFrames {
            scratch?.deallocate()
            scratch = UnsafeMutablePointer<noctilio_stereo_f32_t>
                .allocate(capacity: maxRenderFrames)
            scratchCapacity = maxRenderFrames
        }
        guard let scratch else { return }
        let capacity = scratchCapacity

        // The render block: capture-free apart from the pre-allocated
        // scratch pointer — no allocation, no locks, no Swift allocation.
        let engineRef = engine
        let node = AVAudioSourceNode(format: format) { _, _, frameCount, audioBufferList -> OSStatus in
            let n = Int(frameCount)
            guard n > 0 else { return noErr }
            let render = min(n, capacity)
            engineRef.render(into: scratch, frames: render)

            let buffers = UnsafeMutableAudioBufferListPointer(audioBufferList)
            if buffers.count >= 2 {
                // De-interleaved stereo (the standard format): one buffer
                // per channel.
                guard let leftPtr = buffers[0].mData?.assumingMemoryBound(to: Float.self),
                      let rightPtr = buffers[1].mData?.assumingMemoryBound(to: Float.self) else {
                    return noErr
                }
                for i in 0..<n {
                    if i < render {
                        leftPtr[i] = scratch[i].left
                        rightPtr[i] = scratch[i].right
                    } else {
                        leftPtr[i] = 0
                        rightPtr[i] = 0
                    }
                }
            } else if buffers.count == 1, buffers[0].mNumberChannels >= 2,
                      let data = buffers[0].mData?.assumingMemoryBound(to: Float.self) {
                // Interleaved stereo in a single buffer.
                for i in 0..<n {
                    if i < render {
                        data[2 * i] = scratch[i].left
                        data[2 * i + 1] = scratch[i].right
                    } else {
                        data[2 * i] = 0
                        data[2 * i + 1] = 0
                    }
                }
            }
            return noErr
        }

        graph.attach(node)
        graph.connect(node, to: graph.mainMixerNode, format: format)
        graph.connect(graph.mainMixerNode, to: graph.outputNode, format: nil)
        graph.prepare()

        audioEngine = graph
        sourceNode = node
    }

    private func teardownAudioGraph() {
        if let audioEngine {
            audioEngine.stop()
            if let sourceNode {
                audioEngine.disconnectNodeOutput(sourceNode)
                audioEngine.detach(sourceNode)
            }
        }
        sourceNode = nil
        audioEngine = nil
    }
}
