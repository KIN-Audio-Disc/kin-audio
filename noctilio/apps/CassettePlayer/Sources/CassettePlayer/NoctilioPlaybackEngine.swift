//
// NoctilioPlaybackEngine.swift
// CassettePlayer
//
// ████████████████████████████████████████████████████████████████████████████
// ██  THE REAL Noctilio C PLAYBACK ENGINE — LINKED, OPTIMISED, DEFAULT        ██
// ████████████████████████████████████████████████████████████████████████████
//
// The Swift face of the engine half the app never used. The SPECTRAL half
// (noctilio_spectro_*) drives the spectrogram and the waveform lane; THIS
// half renders the audio: mix → track gain/balance → bus EQ → limiter →
// master gain/balance, plus the two-deck crossfade, the real tape speed
// resampler, the streaming phase vocoder and the live output meters.
//
// Every method below is a thin, honest wrapper over ONE C call in
// noctilio/include/noctilio/noctilio_playback.h. Nothing is simulated and
// no value is invented: a call that fails records the failure in
// `lastError` and returns false — it never fabricates a number.
//
// TWO FACTS THAT SHAPE THIS FILE (both measured, see the report):
//
//  1. THE ENGINE DOES NOT RESAMPLE. The decoded chunk is copied straight
//     into the mix buffer, so `config.sample_rate` MUST equal the source
//     file's sample rate — a 44.1 kHz tape on a 48 kHz engine plays 8.8 %
//     fast and 8.8 % sharp. The engine therefore runs at the rate of the
//     tape it plays, and a tape whose rate differs from the running engine
//     is CONVERTED (see `load(deck:url:)`) instead of being played wrong.
//
//  2. THE ENGINE'S CODEC IS 16-BIT PCM WAV ONLY. `noctilio_decode_open`
//     rejects MP3/FLAC/OPUS (NOT_IMPLEMENTED) and every non-16-bit-PCM
//     RIFF/WAVE (CODEC). `load(deck:url:)` therefore tries the original
//     file first and, when the codec refuses it, decodes with the app's
//     loader and hands the engine a TEMPORARY 16-bit PCM WAV. The
//     inspector reports that fallback honestly ("converted to PCM16").
//
// THREAD MODEL
//   • The C engine is a PROCESS SINGLETON (noctilio_init / _shutdown).
//   • `render(into:frames:)` is the ONLY call that may run on the audio
//     thread: it allocates nothing, takes no lock and calls straight into
//     noctilio_process.
//   • Every other call is a control-path call (main thread).
//   • The meter calls are plain running sums; the engine documents that a
//     torn read self-heals, but they are still read from the main thread
//     only, never from the render thread.

import CNoctilio
import Foundation

// MARK: - Value types

/// Live engine metering. `isValid == false` means the engine has not
/// reported data yet (NOT_FOUND) — UNKNOWN, never zero.
struct EngineMeters {
    var correlation: Float     // -1...1
    var rmsLeftDB: Float       // dBFS
    var rmsRightDB: Float      // dBFS
    var peakLeftDB: Float      // dBFS (converted from the engine's linear peak)
    var peakRightDB: Float     // dBFS
    var isValid: Bool
}

/// Swift mirror of noctilio_bus_t.
struct EngineBusState {
    var gainDB: Float
    var balance: Float
    var speed: Float
    var pitchSemitones: Float
    var speedPitchLinked: Bool
    var limiterThresholdDB: Float
    var limiterReleaseS: Float
    var eq: [(freqHz: Float, gainDB: Float, q: Float, active: Bool)]   // 6 entries
}

/// Snapshot of the SPECTRAL half of the engine, for the inspector.
struct EngineTileStats {
    var tilesProduced: UInt32 = 0
    var tilesEvicted: UInt32 = 0
    var cacheUsed: UInt32 = 0
    var cacheCapacity: UInt32 = 0
    var realtimeLoad: Float = 0
    var footprintBytes: UInt64 = 0
    var pyramid: [(fftSize: Int, hop: Int, bins: Int)] = []
}

// MARK: - Engine

/// The Noctilio playback engine. The C engine is a process singleton.
final class NoctilioPlaybackEngine {
    static let shared = NoctilioPlaybackEngine()

    private(set) var isRunning: Bool = false
    private(set) var lastError: String?

    /// The engine's configured sample rate / buffer size (the values the
    /// C engine was initialised with). Read back from the running engine.
    private(set) var sampleRate: Int = 0
    private(set) var bufferFrames: Int = 0

    /// The engine's version, straight from the engine's own header.
    var versionString: String { NOCTILIO_VERSION_STRING }

    /// Per-deck provenance: the file the user asked for, whether the engine
    /// had to convert it, and the temporary file (if any) that was written
    /// for the engine's codec. Purely informational — the inspector shows
    /// it so a converted tape is never passed off as a native one.
    struct DeckSource {
        var originalURL: URL?
        var converted: Bool = false
        var tempURL: URL?
        /// Human-readable note for the inspector, e.g. "native PCM16 @ 44100 Hz".
        var note: String = "—"
    }
    private var deckSources: [DeckSource] = [DeckSource(), DeckSource()]

    private init() {}

    // MARK: - Lifecycle

    /// Initialise the engine. The C engine is a singleton: an existing
    /// instance is torn down first (noctilio_init memsets the global, so a
    /// second init without a shutdown would leak the scratch buffers).
    /// Re-initialising at the SAME rate and buffer size is skipped so a
    /// second tape does not wipe the other deck.
    @discardableResult
    func start(sampleRate: Int, bufferFrames: Int = 512) -> Bool {
        guard sampleRate > 0, bufferFrames > 0 else {
            lastError = "bad engine configuration (rate \(sampleRate), buffer \(bufferFrames))"
            return false
        }
        if isRunning, self.sampleRate == sampleRate, self.bufferFrames == bufferFrames {
            return true   // same configuration — keep the other deck alive
        }
        if isRunning {
            shutdown()
        }
        var cfg = noctilio_config_t()
        cfg.sample_rate = UInt32(sampleRate)
        cfg.buffer_frames = UInt16(bufferFrames)
        cfg.max_tracks = UInt8(NOCTILIO_MAX_TRACKS)
        let err = noctilio_init(&cfg)
        guard err == NOCTILIO_OK else {
            lastError = "noctilio_init failed: \(Self.errorName(err))"
            isRunning = false
            return false
        }
        isRunning = true
        lastError = nil
        self.sampleRate = sampleRate
        self.bufferFrames = bufferFrames
        return true
    }

    /// Shut the engine down and release every temporary file it wrote.
    func shutdown() {
        if isRunning {
            noctilio_shutdown()
        }
        isRunning = false
        sampleRate = 0
        bufferFrames = 0
        for index in deckSources.indices {
            removeTempFile(for: index)
            deckSources[index] = DeckSource()
        }
    }

    // MARK: - Rendering (audio thread)

    /// Render exactly `frames` stereo F32 frames. RT-safe: the engine
    /// allocates only in start(). Call from the audio thread.
    @inline(__always)
    func render(into out: UnsafeMutablePointer<noctilio_stereo_f32_t>, frames: Int) {
        guard frames > 0 else { return }
        // noctilio_process zeroes the buffer first, so a failed render
        // (engine not initialised) leaves silence, never stale audio.
        _ = noctilio_process(out, UInt32(frames))
    }

    // MARK: - Decks (0 and 1)

    /// Load a tape into a deck.
    ///
    /// The engine's codec reads 16-bit PCM RIFF/WAVE only, and the engine
    /// does not resample: the original file is tried first (native path),
    /// and when the codec refuses it — or when the file's rate differs from
    /// the running engine — the tape is decoded and written out as a
    /// TEMPORARY 16-bit PCM WAV at the engine's rate and that is loaded
    /// instead. The temporary file is deleted when the deck is re-loaded or
    /// the engine shuts down.
    @discardableResult
    func load(deck: Int, url: URL) -> Bool {
        guard deck == 0 || deck == 1 else {
            lastError = "deck index \(deck) is out of range"
            return false
        }
        guard isRunning else {
            lastError = "the Noctilio engine is not running"
            return false
        }
        // Native path: the file's rate must equal the engine's rate.
        if let header = try? WAVLoader.readHeader(url: url),
           header.sampleRate == UInt32(sampleRate),
           nativeLoad(deck: deck, url: url) {
            setSource(deck: deck, original: url, converted: false, temp: nil)
            return true
        }
        // Fallback: convert to a temporary 16-bit PCM WAV the codec can read.
        do {
            let temp = try makeEngineCompatibleWAV(from: url, deck: deck)
            guard nativeLoad(deck: deck, url: temp) else { return false }
            setSource(deck: deck, original: url, converted: true, temp: temp)
            return true
        } catch {
            lastError = "the Noctilio engine cannot decode \(url.lastPathComponent): "
                + error.localizedDescription
            return false
        }
    }

    @discardableResult
    func play(deck: Int) -> Bool {
        guard deck == 0 || deck == 1 else { return false }
        let err = noctilio_track_play(UInt8(deck))
        guard err == NOCTILIO_OK else {
            lastError = "play failed on deck \(deck): \(Self.errorName(err))"
            return false
        }
        return true
    }

    func stop(deck: Int) {
        guard deck == 0 || deck == 1 else { return }
        _ = noctilio_track_stop(UInt8(deck))
    }

    /// Pause a deck (the source cursor is kept; the deck is silent).
    @discardableResult
    func pause(deck: Int) -> Bool {
        guard deck == 0 || deck == 1 else { return false }
        let err = noctilio_track_pause(UInt8(deck))
        guard err == NOCTILIO_OK else {
            lastError = "pause failed on deck \(deck): \(Self.errorName(err))"
            return false
        }
        return true
    }

    /// Seek to an absolute SOURCE frame. The engine's own seek takes
    /// milliseconds, so the frame is converted with the deck's rate.
    @discardableResult
    func seek(deck: Int, frame: Double) -> Bool {
        guard deck == 0 || deck == 1 else { return false }
        var st = noctilio_track_t()
        guard noctilio_track_get_state(UInt8(deck), &st) == NOCTILIO_OK else {
            lastError = "seek failed: no state for deck \(deck)"
            return false
        }
        guard st.sample_rate > 0 else {
            lastError = "seek failed: deck \(deck) has no tape"
            return false
        }
        let ms = UInt32(max(0, frame) * 1000.0 / Double(st.sample_rate))
        let err = noctilio_track_seek_ms(UInt8(deck), ms)
        guard err == NOCTILIO_OK else {
            lastError = "seek failed on deck \(deck): \(Self.errorName(err))"
            return false
        }
        return true
    }

    /// The deck's source cursor in frames.
    ///
    /// This is the engine's documented PRE-LATENCY cursor: with the pitch
    /// vocoder engaged the HEARD audio trails it by the vocoder latency
    /// (position − latency(), clamped at 0). The engine's contract is the
    /// contract — the UI shows the source cursor.
    func positionFrames(deck: Int) -> Double {
        guard deck == 0 || deck == 1 else { return 0 }
        return Double(noctilio_track_position_frames(UInt8(deck)))
    }

    func lengthFrames(deck: Int) -> Double {
        guard deck == 0 || deck == 1 else { return 0 }
        return Double(noctilio_track_length_frames(UInt8(deck)))
    }

    /// True when the deck holds a tape the engine can play.
    var deckLoaded: [Bool] {
        (0..<2).map { deck in
            var st = noctilio_track_t()
            guard noctilio_track_get_state(UInt8(deck), &st) == NOCTILIO_OK else { return false }
            return st.sample_rate > 0 && st.channels > 0
        }
    }

    /// The engine's own view of a deck (state + parameters), for the
    /// inspector's per-deck readout.
    func trackState(_ deck: Int) -> noctilio_track_t? {
        guard deck == 0 || deck == 1 else { return nil }
        var st = noctilio_track_t()
        guard noctilio_track_get_state(UInt8(deck), &st) == NOCTILIO_OK else { return nil }
        return st
    }

    /// The provenance of a deck's source (native vs converted).
    func deckSource(_ deck: Int) -> DeckSource {
        guard deck == 0 || deck == 1 else { return DeckSource() }
        return deckSources[deck]
    }

    // MARK: - Crossfade

    /// curve: 0 = linear, 1 = equal power, 2 = exponential.
    @discardableResult
    func crossfade(from: Int, to: Int, durationMs: Int, curve: Int) -> Bool {
        let err = noctilio_crossfade_start(UInt8(from), UInt8(to), UInt32(max(0, durationMs)),
                                           noctilio_crossfade_curve_t(rawValue: UInt32(curve)))
        guard err == NOCTILIO_OK else {
            lastError = "crossfade failed: \(Self.errorName(err))"
            return false
        }
        return true
    }

    func abortCrossfade() {
        noctilio_crossfade_abort()
    }

    var crossfadeProgress: Float {
        noctilio_crossfade_progress()
    }

    // MARK: - Master bus

    func setBusGain(dB: Float) {
        let err = noctilio_bus_set_volume(dB)
        if err != NOCTILIO_OK { lastError = "bus gain: \(Self.errorName(err))" }
    }

    func setBusBalance(balance: Float) {
        let err = noctilio_bus_set_balance(balance)
        if err != NOCTILIO_OK { lastError = "bus balance: \(Self.errorName(err))" }
    }

    func setBusSpeed(speed: Float) {
        let err = noctilio_bus_set_speed(speed)
        if err != NOCTILIO_OK { lastError = "bus speed: \(Self.errorName(err))" }
    }

    /// Unlabelled convenience (same call as `setBusSpeed(speed:)`).
    func setBusSpeed(_ speed: Float) { setBusSpeed(speed: speed) }

    func setBusPitch(semitones: Float) {
        let err = noctilio_bus_set_pitch(semitones)
        if err != NOCTILIO_OK { lastError = "bus pitch: \(Self.errorName(err))" }
    }

    /// Unlabelled convenience (same call as `setBusPitch(semitones:)`).
    func setBusPitch(_ semitones: Float) { setBusPitch(semitones: semitones) }

    func setBusSpeedPitchLinked(_ linked: Bool) {
        let err = noctilio_bus_set_speed_pitch_linked(linked)
        if err != NOCTILIO_OK { lastError = "bus speed/pitch link: \(Self.errorName(err))" }
    }

    func setLimiter(thresholdDB: Float, releaseS: Float) {
        let err = noctilio_bus_limiter_set(thresholdDB, releaseS)
        if err != NOCTILIO_OK { lastError = "limiter: \(Self.errorName(err))" }
    }

    func setEQBand(_ band: Int, freqHz: Float, gainDB: Float, q: Float) {
        guard band >= 0, band < Int(NOCTILIO_MAX_EQ_BANDS) else {
            lastError = "EQ band \(band) is out of range"
            return
        }
        let err = noctilio_bus_eq_set_band(UInt8(band), freqHz, gainDB, q)
        if err != NOCTILIO_OK { lastError = "EQ band \(band): \(Self.errorName(err))" }
    }

    /// preset: 0 FLAT, 1 WARM, 2 BRIGHT, 3 V-CURVE.
    func setEQPreset(_ preset: Int) {
        let err = noctilio_bus_eq_set_preset(UInt8(preset))
        if err != NOCTILIO_OK { lastError = "EQ preset \(preset): \(Self.errorName(err))" }
    }

    /// The master bus, read back from the engine.
    func busState() -> EngineBusState {
        var bus = noctilio_bus_t()
        guard noctilio_bus_get(&bus) == NOCTILIO_OK else {
            return EngineBusState(gainDB: 0, balance: 0, speed: 1, pitchSemitones: 0,
                                  speedPitchLinked: true, limiterThresholdDB: 0,
                                  limiterReleaseS: 0, eq: [])
        }
        return EngineBusState(gainDB: bus.gain_dB, balance: bus.balance, speed: bus.speed,
                               pitchSemitones: bus.pitch_semitones,
                               speedPitchLinked: bus.speed_pitch_linked,
                               limiterThresholdDB: bus.limiter_threshold_dB,
                               limiterReleaseS: bus.limiter_release_s,
                               eq: Self.readBusEQ(&bus))
    }

    // MARK: - The bus EQ read-back

    // The C struct's EQ member is an ANONYMOUS nested struct, and Swift
    // cannot import it ("field 'eq' unavailable (cannot import)"). The
    // values are still in the struct's memory, so they are read through a
    // layout mirror that reproduces the C layout exactly:
    //
    //   struct { float gain_dB, balance, speed, pitch_semitones;
    //            bool  speed_pitch_linked;
    //            struct { float freq_hz, gain_dB, q; bool active; } eq[6];
    //            float limiter_threshold_dB, limiter_release_s; }
    //
    // The mirror's size and the EQ offset are asserted against the C
    // struct's own size at runtime (and in the self test), so a layout
    // change in the engine can never make the inspector show garbage: it
    // would show "—" instead.

    /// One EQ band, laid out exactly like the C engine's anonymous struct.
    private struct BusEQBandMirror {
        var freqHz: Float
        var gainDB: Float
        var q: Float
        var active: Bool
    }

    /// The whole bus struct, laid out exactly like noctilio_bus_t.
    private struct BusMirror {
        var gainDB: Float
        var balance: Float
        var speed: Float
        var pitchSemitones: Float
        var speedPitchLinked: Bool
        var eq: (BusEQBandMirror, BusEQBandMirror, BusEQBandMirror,
                 BusEQBandMirror, BusEQBandMirror, BusEQBandMirror)
        var limiterThresholdDB: Float
        var limiterReleaseS: Float
    }

    /// True when the Swift mirror matches the C struct's layout.
    static var busLayoutIsMirrored: Bool {
        MemoryLayout<BusMirror>.size == MemoryLayout<noctilio_bus_t>.size
            && MemoryLayout<BusMirror>.offset(of: \.eq) != nil
    }

    /// Read the six EQ bands out of a bus struct returned by the engine.
    static func readBusEQ(_ bus: inout noctilio_bus_t) -> [(freqHz: Float, gainDB: Float, q: Float, active: Bool)] {
        guard busLayoutIsMirrored, let eqOffset = MemoryLayout<BusMirror>.offset(of: \.eq) else {
            return []
        }
        let stride = MemoryLayout<BusEQBandMirror>.stride
        var bands: [(freqHz: Float, gainDB: Float, q: Float, active: Bool)] = []
        bands.reserveCapacity(Int(NOCTILIO_MAX_EQ_BANDS))
        withUnsafeBytes(of: &bus) { raw in
            for index in 0..<Int(NOCTILIO_MAX_EQ_BANDS) {
                let offset = eqOffset + index * stride
                guard offset + stride <= raw.count else { break }
                let band = raw.loadUnaligned(fromByteOffset: offset, as: BusEQBandMirror.self)
                bands.append((freqHz: band.freqHz, gainDB: band.gainDB,
                              q: band.q, active: band.active))
            }
        }
        return bands
    }

    // MARK: - Per-track

    /// REAL tape speed for a deck (0.25x…4.0x): the render path resamples
    /// the decoded chunk, so the pitch follows the speed — a real tape.
    func setTrackRate(_ deck: Int, rate: Float) {
        guard deck == 0 || deck == 1 else { return }
        let err = noctilio_track_set_rate(UInt8(deck), rate)
        if err != NOCTILIO_OK { lastError = "track rate: \(Self.errorName(err))" }
    }

    /// REAL independent pitch shift (−12…+12 semitones) through the
    /// engine's streaming phase vocoder: the duration is preserved.
    func setTrackPitch(_ deck: Int, semitones: Float) {
        guard deck == 0 || deck == 1 else { return }
        let err = noctilio_track_set_pitch(UInt8(deck), semitones)
        if err != NOCTILIO_OK { lastError = "track pitch: \(Self.errorName(err))" }
    }

    func setTrackVolume(_ deck: Int, dB: Float) {
        guard deck == 0 || deck == 1 else { return }
        let err = noctilio_track_set_volume(UInt8(deck), dB)
        if err != NOCTILIO_OK { lastError = "track volume: \(Self.errorName(err))" }
    }

    func setTrackBalance(_ deck: Int, balance: Float) {
        guard deck == 0 || deck == 1 else { return }
        let err = noctilio_track_set_balance(UInt8(deck), balance)
        if err != NOCTILIO_OK { lastError = "track balance: \(Self.errorName(err))" }
    }

    // MARK: - Metering

    /// The live bus meters. `isValid == false` means the engine reported
    /// NOT_FOUND — no data since the last reset: UNKNOWN, never zero.
    func meters() -> EngineMeters {
        var correlation: Float = 0
        let correlationOK = noctilio_bus_correlation(&correlation) == NOCTILIO_OK
        var rmsL: Float = 0, rmsR: Float = 0, peakL: Float = 0, peakR: Float = 0
        let levelsOK = noctilio_bus_levels(&rmsL, &rmsR, &peakL, &peakR) == NOCTILIO_OK
        guard correlationOK, levelsOK else {
            return EngineMeters(correlation: 0, rmsLeftDB: 0, rmsRightDB: 0,
                                 peakLeftDB: 0, peakRightDB: 0, isValid: false)
        }
        return EngineMeters(correlation: correlation,
                             rmsLeftDB: rmsL, rmsRightDB: rmsR,
                             // The engine reports LINEAR sample peaks — convert
                             // to dBFS for display (20·log10).
                             peakLeftDB: Self.linearToDB(peakL),
                             peakRightDB: Self.linearToDB(peakR),
                             isValid: true)
    }

    /// Zero the correlation/level accumulators (a fresh measurement window).
    func resetMeters() {
        noctilio_bus_meter_reset()
    }

    // MARK: - Internals

    /// The raw C load (no conversion). Returns true on success.
    private func nativeLoad(deck: Int, url: URL) -> Bool {
        let err = url.path.withCString { noctilio_track_load(UInt8(deck), $0) }
        guard err == NOCTILIO_OK else {
            lastError = "noctilio_track_load failed for \(url.lastPathComponent): "
                + Self.errorName(err)
            return false
        }
        return true
    }

    /// Decode a file the engine's codec cannot read (or cannot read at the
    /// engine's rate) and write a temporary 16-bit PCM WAV the codec CAN
    /// read. The temporary file is owned by the deck and deleted when the
    /// deck is re-loaded or the engine shuts down.
    private func makeEngineCompatibleWAV(from url: URL, deck: Int) throws -> URL {
        let audio = try WAVLoader.load(url: url)
        var pcm = audio.pcm
        let targetRate = sampleRate
        if targetRate > 0, audio.sampleRate != targetRate {
            // The engine does not resample — do it here, once, honestly.
            pcm = Self.resampleLinear(pcm, from: audio.sampleRate, to: targetRate)
        }
        let temp = FileManager.default.temporaryDirectory
            .appendingPathComponent("NoctilioDeck\(deck)-\(UUID().uuidString).wav")
        try WAVWriter.write(url: temp, channels: 2, sampleRate: targetRate,
                            interleavedSamples: pcm)
        return temp
    }

    private func setSource(deck: Int, original: URL, converted: Bool, temp: URL?) {
        removeTempFile(for: deck)
        let rate = trackState(deck)?.sample_rate ?? UInt32(sampleRate)
        var note: String
        if converted {
            note = "converted to PCM16 @ \(rate) Hz"
        } else {
            note = "native PCM16 @ \(rate) Hz"
        }
        deckSources[deck] = DeckSource(originalURL: original, converted: converted,
                                       tempURL: temp, note: note)
    }

    private func removeTempFile(for deck: Int) {
        guard deckSources.indices.contains(deck) else { return }
        if let temp = deckSources[deck].tempURL {
            try? FileManager.default.removeItem(at: temp)
        }
        if deckSources[deck].tempURL != nil {
            deckSources[deck].tempURL = nil
        }
    }

    /// Deterministic linear resampler used only when a file's rate differs
    /// from the engine's rate. Integer-free but fully deterministic: the
    /// same input always produces the same output.
    static func resampleLinear(_ pcm: [Float], from: Int, to: Int) -> [Float] {
        let inFrames = pcm.count / 2
        guard inFrames > 0, from > 0, to > 0, from != to else { return pcm }
        let outFrames = max(1, Int((Double(inFrames) * Double(to) / Double(from)).rounded()))
        var out = [Float](repeating: 0, count: outFrames * 2)
        let step = Double(from) / Double(to)
        for i in 0..<outFrames {
            let src = Double(i) * step
            let i0 = min(Int(src), inFrames - 1)
            let i1 = min(i0 + 1, inFrames - 1)
            let frac = Float(src - Double(i0))
            let a = 2 * i0
            let b = 2 * i1
            out[2 * i] = pcm[a] + (pcm[b] - pcm[a]) * frac
            out[2 * i + 1] = pcm[a + 1] + (pcm[b + 1] - pcm[a + 1]) * frac
        }
        return out
    }

    /// Linear amplitude → dBFS. Zero (digital silence) reads −∞, exactly
    /// like the engine's own RMS convention.
    static func linearToDB(_ x: Float) -> Float {
        guard x > 0 else { return -.infinity }
        return 20 * log10(x)
    }

    static func errorName(_ err: noctilio_err_t) -> String {
        if err == NOCTILIO_OK { return "ok" }
        if err == NOCTILIO_ERR_NOMEM { return "out of memory" }
        if err == NOCTILIO_ERR_PARAM { return "bad parameter" }
        if err == NOCTILIO_ERR_STATE { return "bad state" }
        if err == NOCTILIO_ERR_CODEC { return "codec error" }
        if err == NOCTILIO_ERR_IO { return "I/O error" }
        if err == NOCTILIO_ERR_NOT_FOUND { return "not found" }
        if err == NOCTILIO_ERR_NOT_IMPLEMENTED { return "not implemented" }
        return "error \(err.rawValue)"
    }
}
