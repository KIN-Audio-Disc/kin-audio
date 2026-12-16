//
// SelfTest.swift
// CassettePlayer
//
// Headless adapter smoke test (`swift run CassettePlayer --selftest`).
//
// After the Phase 6 cleanup this NO LONGER re-tests the C engine's DSP: the
// u8-encoding sweep, the FFT round-trip, pickLevel behaviour and the golden
// bytes are the C test suite's job (noctilio/tests/test_spectro*.c). What
// remains is the seam this app owns: the NoctilioTileProvider adapter agrees
// with the C API it wraps, and a known tone produces tiles of the expected
// shape. All geometry assertions call the LIVE C API at runtime
// (noctilio_spectro_level_info/_tiles_x/_tiles_y/_pick_level) — never
// hardcoded mirrors of it, so this test cannot drift from the engine by hand.

import CNoctilio
import Foundation
import Metal
import QuartzCore

enum SelfTest {

    static func runAll() -> Int32 {
        var failures = 0
        var passed = 0

        func check(_ name: String, _ body: () throws -> Void) {
            do {
                try body()
                passed += 1
                print("PASS  \(name)")
            } catch {
                failures += 1
                print("FAIL  \(name) — \(error)")
            }
        }

        // Known input: 1 s stereo 440 Hz sine at 0.8 amplitude, 44 100 Hz.
        let sr = 44_100
        var stereo = [Float]()
        stereo.reserveCapacity(sr * 2)
        for i in 0..<sr {
            let s = Float(0.8 * sin(2.0 * .pi * 440.0 * Double(i) / Double(sr)))
            stereo.append(s)
            stereo.append(s)
        }
        let provider = NoctilioTileProvider(sampleRate: sr, pcm: stereo)

        check("engine initialises and consumes the known tone") {
            try expect(provider.isAvailable, "C engine failed to initialise")
            try expect(provider.blockUntilPushed(), "push did not complete in time")
            try expect(provider.positionFrames == sr,
                       "positionFrames \(provider.positionFrames) != \(sr)")
        }

        check("adapter geometry equals the C API at runtime") {
            for level in 0..<provider.numLevels {
                var info = noctilio_spec_level_t()
                try expect(noctilio_spectro_level_info(UInt8(level), &info) == NOCTILIO_OK,
                           "level_info failed at level \(level)")
                let li = provider.levelInfo(level)
                try expect(li.fftSize == Int(info.fft_size) && li.hop == Int(info.hop)
                           && li.bins == Int(info.bins),
                           "level \(level): adapter (\(li.fftSize),\(li.hop),\(li.bins)) "
                           + "≠ C (\(info.fft_size),\(info.hop),\(info.bins))")
                try expect(provider.tilesX(at: level) == Int(noctilio_spectro_tiles_x(UInt8(level))),
                           "level \(level): tilesX disagrees with C")
                try expect(provider.tilesY(at: level) == Int(noctilio_spectro_tiles_y(UInt8(level))),
                           "level \(level): tilesY disagrees with C")
            }
            // Tile dimensions for the known input: level 4 (fft 4096 /
            // hop 256) holds exactly one complete tile of 16 384 bytes.
            guard let tile = provider.tile(level: 4, tileX: 0, tileY: 0) else {
                throw TestError("level-4 tile (0,0) missing (NOT_FOUND?)")
            }
            try expect(tile.values.count == NoctilioTiles.valuesPerTile,
                       "tile size \(tile.values.count)")
            try expect(tile.meta.binsUsed == NoctilioTiles.binsPerTile
                       && tile.meta.hop == 256 && tile.meta.t0Frame == 0,
                       "tile meta \(tile.meta)")
        }

        check("known tone lands in the expected bin; pickLevel delegates to C") {
            guard let tile = provider.tile(level: 4, tileX: 0, tileY: 0) else {
                throw TestError("level-4 tile (0,0) missing (NOT_FOUND?)")
            }
            var bestBin = 0
            var bestValue: UInt8 = 0
            for bin in 0..<NoctilioTiles.binsPerTile {
                var rowMax: UInt8 = 0
                for frame in 0..<NoctilioTiles.framesPerTile {
                    rowMax = max(rowMax, tile.values[bin * NoctilioTiles.framesPerTile + frame])
                }
                if rowMax > bestValue { bestValue = rowMax; bestBin = bin }
            }
            // 440 × 4096 / 44100 = 40.85 → bin 40 or 41, near full scale
            // (0.8 amplitude → 20·log10(0.8) = −1.94 dB).
            try expect(bestBin == 40 || bestBin == 41,
                       "peak at bin \(bestBin), expected ≈41 (440 Hz @ fft 4096)")
            try expect(bestValue >= 200, "peak value \(bestValue) too low")
            let peakDB = provider.decode(value: bestValue)
            try expect(abs(peakDB - (-1.94)) < 3.0, "peak dB \(peakDB), expected ≈ −1.94")

            // pickLevel must be the C function, not a Swift re-derivation.
            let cases: [(Float, Float, Float, Float)] = [
                (1200, 800, 60, 22050), (1200, 800, 0.1, 300), (128, 1, 3.0, 22050),
            ]
            for (w, h, span, fmax) in cases {
                let got = provider.pickLevel(pixelsW: w, pixelsH: h,
                                             spanSeconds: span, fmaxHz: fmax)
                let want = Int(noctilio_spectro_pick_level(w, h, span, fmax))
                try expect(got == want, "pickLevel(\(w),\(h),\(span),\(fmax)): "
                           + "adapter \(got) ≠ C \(want)")
            }
            print("  tone peak: bin=\(bestBin) value=\(bestValue) "
                  + String(format: "dB=%.2f", peakDB))
        }

        check("the Metal spectrogram renders real pixels in a bounded number of draw calls") {
            // The OFFSCREEN render seam runs the on-screen path verbatim:
            // the same pipelines, the same shaders, the same tile paging.
            // It proves two things at once:
            //   1. the shader compiles and the tiles land in the atlas (the
            //      picture is not black), and
            //   2. a frame costs a BOUNDED number of draw calls — the
            //      logarithmic frequency mapping is done in the FRAGMENT
            //      shader, so a band is ONE draw call (it used to be one per
            //      2 % slice, i.e. hundreds per frame).
            let timeline = TimelineModel()
            timeline.configure(totalFrames: sr)
            let renderer = SpectrogramRenderer(timeline: timeline)
            renderer.provider = provider
            // Frame the signal exactly like the app does when a tape loads.
            renderer.autoFitFrequency(provider: provider, paddingOctaves: 1.0,
                                      relativeRangeDb: 24.0)
            guard let tex = renderer.renderOffscreen(width: 640, height: 360,
                                                     provider: provider) else {
                throw TestError("offscreen render produced no texture")
            }
            let w = tex.width, h = tex.height
            var bytes = [UInt8](repeating: 0, count: w * h * 4)
            tex.getBytes(&bytes, bytesPerRow: w * 4,
                         from: MTLRegionMake2D(0, 0, w, h), mipmapLevel: 0)
            // The clear colour is (14, 15, 18) in 8-bit; anything brighter
            // is signal.
            var lit = 0
            var peak: Int = 0
            for i in stride(from: 0, to: bytes.count, by: 4) {
                let b = max(Int(bytes[i]), max(Int(bytes[i + 1]), Int(bytes[i + 2])))
                if b > 40 { lit += 1 }
                if b > peak { peak = b }
            }
            try expect(lit > 200, "only \(lit) lit pixels in a \(w)x\(h) render")
            try expect(peak > 120, "brightest pixel \(peak) is too dim to be signal")
            try expect(renderer.lastFrameDrawCallCount > 0, "no draw calls were issued")
            try expect(renderer.lastFrameDrawCallCount <= 64,
                       "\(renderer.lastFrameDrawCallCount) draw calls for one frame (expected <= 64)")
            print("  offscreen render: \(lit)/\(w * h) lit pixels, peak \(peak), "
                  + "\(renderer.lastFrameDrawCallCount) draw calls "
                  + "(CPU-side piecewise mapping would have cost \(renderer.lastFrameLegacyDrawCallCount))")

            // The frame TIME, not just the draw-call count — this is what
            // the interaction feels like.
            var frameTotal: Double = 0
            var frameWorst: Double = 0
            let frames = 20
            for _ in 0..<frames {
                let t0 = CACurrentMediaTime()
                _ = renderer.renderOffscreen(width: 640, height: 360, provider: provider)
                let dt = CACurrentMediaTime() - t0
                frameTotal += dt
                frameWorst = max(frameWorst, dt)
            }
            print(String(format: "  offscreen frame: mean %.2f ms, worst %.2f ms (640x360)",
                         frameTotal / Double(frames) * 1000.0, frameWorst * 1000.0))
            try expect(frameWorst < 0.050,
                       "the worst frame took \(frameWorst * 1000.0) ms (budget 50 ms)")
        }

        check("native zoom re-analyses the visible range past the pyramid's finest tier") {
            let timeline = TimelineModel()
            timeline.configure(totalFrames: sr)
            let renderer = SpectrogramRenderer(timeline: timeline)
            renderer.provider = provider
            renderer.autoFitFrequency(provider: provider, paddingOctaves: 1.0,
                                      relativeRangeDb: 24.0)
            let finestHop = provider.levelInfo(provider.numLevels - 1).hop
            // A window narrow enough that the display asks for FEWER frames
            // per pixel than the pyramid's finest tier can deliver — the
            // point where the picture used to become a stretched copy.
            let visible = Double(finestHop) * 60.0
            timeline.setWindow(start: 0, end: visible)
            renderer.updateDrawableSize(CGSize(width: 100, height: 300))

            // The refine runs off the main thread and publishes back on it,
            // so the wait has to keep the run loop turning.
            var waited = 0.0
            while renderer.refineLayerCount == 0, waited < 10.0 {
                renderer.pageVisibleTiles(provider: provider, pixelsW: 100, pixelsH: 300)
                RunLoop.current.run(until: Date().addingTimeInterval(0.05))
                waited += 0.05
            }
            try expect(renderer.refineLayerCount > 0,
                       "no native-zoom layer was published in \(waited) s")
            try expect(renderer.refineHop < finestHop,
                       "native-zoom hop \(renderer.refineHop) is not finer than the pyramid's \(finestHop)")
            print("  native zoom: hop=\(renderer.refineHop) (pyramid finest \(finestHop)), "
                  + "layers=\(renderer.refineLayerCount)")
        }

        check("a scrub drag owns the playhead until the mouse is released") {
            // The reported bug: while the cursor was held down to scrub, the
            // playhead SNAPPED BACK to 0 — the 60 Hz tick kept overwriting
            // the pointer's position with the engine's (not yet seeked)
            // cursor.
            let t = TimelineModel()
            t.configure(totalFrames: 44_100)
            // Idle: the engine's cursor is the playhead.
            try expect(t.resolvedPlayhead(engineFrame: 1_000, now: 10.0) == 1_000,
                       "idle playhead did not follow the engine")
            // Mouse down: the pointer owns the playhead, even though the
            // engine is still at its old position.
            t.noteScrub(atFrame: 20_000, time: 10.0)
            try expect(t.resolvedPlayhead(engineFrame: 1_000, now: 10.02) == 20_000,
                       "the playhead followed the engine DURING a scrub (snap-back bug)")
            try expect(t.resolvedPlayhead(engineFrame: 1_000, now: 10.10) == 20_000,
                       "the playhead let go of the pointer during a scrub")
            // Mouse up: the engine owns it again, at the released position.
            t.endScrub()
            try expect(t.resolvedPlayhead(engineFrame: 20_000, now: 10.2) == 20_000,
                       "the playhead did not stay where it was released")
        }

        check("waveform adapter pages C peaks; NOT_FOUND is unknown, never silence") {
            let level = provider.numLevels - 1
            // Adapter value must equal the C API called directly (same
            // struct copy — bitwise, not a Swift reimplementation).
            var direct = noctilio_peaks_t()
            try expect(noctilio_spectro_peaks(UInt8(level), 0, &direct) == NOCTILIO_OK,
                       "C peaks(level \(level), tile 0) not available")
            guard let adapted = provider.peaks(level: level, tileX: 0) else {
                throw TestError("adapter peaks(level \(level), tile 0) is nil")
            }
            try expect(adapted.min == direct.min && adapted.max == direct.max
                       && adapted.rms == direct.rms,
                       "adapter \(adapted) ≠ C (\(direct.min), \(direct.max), \(direct.rms))")
            // The 0.8-amplitude tone must read back through the adapter.
            try expect(abs(adapted.max - 0.8) < 0.05 && abs(adapted.min + 0.8) < 0.05,
                       "tone peaks (\(adapted.min), \(adapted.max)) ≠ ±0.8")
            // Far-past-the-end tile: C says NOT_FOUND, adapter says nil.
            try expect(provider.peaks(level: level, tileX: 1_000_000) == nil,
                       "past-the-end tile did not report NOT_FOUND")

            let env = WaveformEnvelope(provider: provider, pcm: stereo, totalFrames: sr)
            // Wide view (peaks path): covered tiles are known with tone
            // amplitude; tiles past the pushed data are unknown — blank,
            // never zeros drawn as silence.
            let cols = env.columns(startFrame: 0, visibleFrames: Double(sr), width: 64)
            try expect(cols.count == 64, "columns count \(cols.count)")
            let known = cols.filter { $0.isKnown }
            let unknown = cols.filter { !$0.isKnown }
            try expect(!known.isEmpty, "no known columns over pushed data")
            try expect(!unknown.isEmpty, "no unknown columns past pushed data")
            for c in known {
                try expect(abs(c.maxValue - 0.8) < 0.05 && abs(c.minValue + 0.8) < 0.05,
                           "known column (\(c.minValue), \(c.maxValue)) ≠ ±0.8")
            }
            // A range entirely past the pushed data is ALL unknown.
            let past = env.columns(startFrame: Double(sr) + 50_000,
                                     visibleFrames: 100_000, width: 8)
            try expect(past.count == 8 && past.allSatisfy({ !$0.isKnown }),
                       "past-the-end range is not all-unknown")
            // Deep zoom (direct path): sample-exact tone, all known.
            let deep = env.columns(startFrame: 0, visibleFrames: 1000, width: 64)
            try expect(deep.count == 64 && deep.allSatisfy({ $0.isKnown }),
                       "deep-zoom columns are not all known")
            let peak = deep.map({ $0.maxValue }).max() ?? 0
            try expect(abs(peak - 0.8) < 0.05, "deep-zoom peak \(peak) ≠ 0.8")
            print("  waveform: known=\(known.count)/64 unknown=\(unknown.count)/64 "
                  + "deepPeak=\(String(format: "%.3f", peak))")

            // The interaction cost of a MOVING playhead: the column cache
            // makes a repeated range free, a shifted range costs a rebuild.
            let cachedStart = CACurrentMediaTime()
            for _ in 0..<20 {
                _ = env.columns(startFrame: 0, visibleFrames: Double(sr), width: 64)
            }
            let cached = (CACurrentMediaTime() - cachedStart) / 20.0
            let movingStart = CACurrentMediaTime()
            for i in 0..<20 {
                _ = env.columns(startFrame: Double(i) * 512, visibleFrames: Double(sr), width: 64)
            }
            let moving = (CACurrentMediaTime() - movingStart) / 20.0
            print(String(format: "  waveform columns: cached %.2f ms, moving %.2f ms",
                         cached * 1000.0, moving * 1000.0))
            try expect(moving < 0.020,
                       "a moving-playhead column rebuild took \(moving * 1000.0) ms (budget 20 ms)")
        }

        // ── Playback engine ──────────────────────────────────────────────
        // The engine's playback half, exercised headlessly: no audio
        // device, no GUI, no timing dependence. Every check drives the
        // REAL C API and asserts on what the engine actually reported.

        var playbackPassed = 0

        func playbackCheck(_ name: String, _ body: () throws -> Void) {
            do {
                try body()
                playbackPassed += 1
                passed += 1
                print("PASS  \(name)")
            } catch {
                failures += 1
                print("FAIL  \(name) — \(error)")
            }
        }

        playbackCheck("playback engine initialises and shuts down cleanly") {
            if noctilio_is_initialised() { noctilio_shutdown() }
            var cfg = noctilio_config_t()
            cfg.sample_rate = 48000
            cfg.buffer_frames = 512
            cfg.max_tracks = UInt8(NOCTILIO_MAX_TRACKS)
            try expect(noctilio_init(&cfg) == NOCTILIO_OK, "noctilio_init failed")
            try expect(noctilio_is_initialised(), "the engine reports itself as not initialised")
            noctilio_shutdown()
            try expect(!noctilio_is_initialised(), "the engine is still initialised after shutdown")
        }

        playbackCheck("engine renders a known tone: finite, non-silent, deck advances and seeks") {
            try withPlaybackEngine {
                let tmp = Self.tempURL("tone")
                defer { try? FileManager.default.removeItem(at: tmp) }
                let frames = try Self.writeTestTone(url: tmp, sampleRate: 48000, seconds: 1.0,
                                                    frequency: 440, amplitude: 0.5)
                try expect(noctilio_track_load(0, tmp.path) == NOCTILIO_OK,
                           "noctilio_track_load failed")
                try expect(noctilio_track_length_frames(0) == UInt32(frames),
                           "length \(noctilio_track_length_frames(0)) != \(frames)")
                try expect(noctilio_track_play(0) == NOCTILIO_OK, "noctilio_track_play failed")

                let n = 1024
                var out = [noctilio_stereo_f32_t](repeating: noctilio_stereo_f32_t(left: 0, right: 0),
                                                 count: n)
                let rc = out.withUnsafeMutableBufferPointer { buf in
                    noctilio_process(buf.baseAddress, UInt32(n))
                }
                try expect(rc == NOCTILIO_OK, "noctilio_process returned \(rc.rawValue)")
                var peak: Float = 0
                var finite = true
                for frame in out {
                    if !frame.left.isFinite || !frame.right.isFinite { finite = false }
                    peak = max(peak, max(abs(frame.left), abs(frame.right)))
                }
                try expect(finite, "the render contains non-finite samples")
                try expect(peak > 0.2, "the render is silent (peak \(peak))")
                try expect(noctilio_track_position_frames(0) == UInt32(n),
                           "position \(noctilio_track_position_frames(0)) != \(n)")

                // Seek: the engine's seek is in milliseconds, the cursor in
                // source frames (48 kHz → 500 ms = 24 000 frames).
                try expect(noctilio_track_seek_ms(0, 500) == NOCTILIO_OK, "seek failed")
                try expect(noctilio_track_position_frames(0) == 24000,
                           "position after seek \(noctilio_track_position_frames(0)) != 24000")
                print("  render: frames=\(n) peak=\(String(format: "%.4f", peak)) "
                      + "position=\(noctilio_track_position_frames(0))")
            }
        }

        playbackCheck("master bus: gain round-trips, EQ band and preset stick, limiter sticks") {
            try withPlaybackEngine {
                try expect(noctilio_bus_set_volume(-12.5) == NOCTILIO_OK, "set_volume failed")
                var bus = noctilio_bus_t()
                try expect(noctilio_bus_get(&bus) == NOCTILIO_OK, "bus_get failed")
                try expect(abs(bus.gain_dB + 12.5) < 0.001, "gain read back \(bus.gain_dB)")

                // The C struct's EQ member is an anonymous struct that Swift
                // cannot import, so the bands are read back through the
                // wrapper's verified layout mirror.
                try expect(noctilio_bus_eq_set_band(2, 1000, 4.5, 1.2) == NOCTILIO_OK,
                           "eq_set_band failed")
                _ = noctilio_bus_get(&bus)
                let band = NoctilioPlaybackEngine.readBusEQ(&bus)
                try expect(band.count == Int(NOCTILIO_MAX_EQ_BANDS),
                           "EQ read-back returned \(band.count) bands")
                try expect(band[2].active && abs(band[2].freqHz - 1000) < 0.001
                           && abs(band[2].gainDB - 4.5) < 0.001 && abs(band[2].q - 1.2) < 0.001,
                           "EQ band 2 did not stick: \(band[2])")

                try expect(noctilio_bus_eq_set_preset(1) == NOCTILIO_OK, "eq_set_preset failed")
                _ = noctilio_bus_get(&bus)
                let preset = NoctilioPlaybackEngine.readBusEQ(&bus)
                for index in 0..<preset.count {
                    try expect(preset[index].active,
                               "EQ band \(index) is inactive after the WARM preset")
                }
                try expect(abs(preset[0].freqHz - 100) < 0.001 && abs(preset[0].gainDB - 4) < 0.001,
                           "WARM band 0 is \(preset[0]), expected 100 Hz / +4 dB")

                try expect(noctilio_bus_limiter_set(-6, 0.25) == NOCTILIO_OK, "limiter_set failed")
                _ = noctilio_bus_get(&bus)
                try expect(abs(bus.limiter_threshold_dB + 6) < 0.001
                           && abs(bus.limiter_release_s - 0.25) < 0.001,
                           "the limiter did not stick: \(bus.limiter_threshold_dB) dB / "
                           + "\(bus.limiter_release_s) s")
            }
        }

        playbackCheck("bus meters report OK after a render; dual mono correlates +1.0") {
            try withPlaybackEngine {
                let tmp = Self.tempURL("meters")
                defer { try? FileManager.default.removeItem(at: tmp) }
                _ = try Self.writeTestTone(url: tmp, sampleRate: 48000, seconds: 1.0,
                                            frequency: 440, amplitude: 0.5)
                try expect(noctilio_track_load(0, tmp.path) == NOCTILIO_OK, "track_load failed")
                try expect(noctilio_track_play(0) == NOCTILIO_OK, "track_play failed")
                var out = [noctilio_stereo_f32_t](repeating: noctilio_stereo_f32_t(left: 0, right: 0),
                                                 count: 2048)
                _ = out.withUnsafeMutableBufferPointer { buf in
                    noctilio_process(buf.baseAddress, UInt32(2048))
                }

                var rmsL: Float = 0, rmsR: Float = 0, peakL: Float = 0, peakR: Float = 0
                try expect(noctilio_bus_levels(&rmsL, &rmsR, &peakL, &peakR) == NOCTILIO_OK,
                           "noctilio_bus_levels reported NOT_FOUND after a render")
                // The engine reports LINEAR sample peaks and dBFS RMS.
                try expect(peakL > 0.4 && peakR > 0.4, "sample peaks \(peakL)/\(peakR)")
                try expect(rmsL < 0 && rmsR < 0, "the RMS is not in dBFS: \(rmsL)/\(rmsR)")

                var correlation: Float = 0
                try expect(noctilio_bus_correlation(&correlation) == NOCTILIO_OK,
                           "noctilio_bus_correlation reported NOT_FOUND after a render")
                try expect(abs(correlation - 1.0) < 0.001,
                           "the correlation of a dual-mono signal is \(correlation), expected +1.0")

                // The honesty contract: with no data since the reset the
                // engine says NOT_FOUND — never a zero.
                noctilio_bus_meter_reset()
                var afterReset: Float = 0
                try expect(noctilio_bus_correlation(&afterReset) == NOCTILIO_ERR_NOT_FOUND,
                           "the correlation after a meter reset must be NOT_FOUND, not \(afterReset)")
                var l: Float = 0, r: Float = 0, pL: Float = 0, pR: Float = 0
                try expect(noctilio_bus_levels(&l, &r, &pL, &pR) == NOCTILIO_ERR_NOT_FOUND,
                           "the levels after a meter reset must be NOT_FOUND")
                print("  meters: corr=\(String(format: "%.4f", correlation)) "
                      + String(format: "rmsL=%.2f dB peakL=%.4f", rmsL, peakL))
            }
        }

        playbackCheck("crossfade starts and its progress advances") {
            try withPlaybackEngine {
                let tmpA = Self.tempURL("xfadeA")
                let tmpB = Self.tempURL("xfadeB")
                defer {
                    try? FileManager.default.removeItem(at: tmpA)
                    try? FileManager.default.removeItem(at: tmpB)
                }
                _ = try Self.writeTestTone(url: tmpA, sampleRate: 48000, seconds: 1.0,
                                            frequency: 440, amplitude: 0.5)
                _ = try Self.writeTestTone(url: tmpB, sampleRate: 48000, seconds: 1.0,
                                            frequency: 660, amplitude: 0.5)
                try expect(noctilio_track_load(0, tmpA.path) == NOCTILIO_OK, "deck 0 load failed")
                try expect(noctilio_track_load(1, tmpB.path) == NOCTILIO_OK, "deck 1 load failed")
                try expect(noctilio_track_play(0) == NOCTILIO_OK, "deck 0 play failed")
                try expect(noctilio_track_play(1) == NOCTILIO_OK, "deck 1 play failed")

                try expect(noctilio_crossfade_start(0, 1, 100,
                                                     NOCTILIO_CROSSFADE_LINEAR) == NOCTILIO_OK,
                           "noctilio_crossfade_start failed")
                let before = noctilio_crossfade_progress()
                var out = [noctilio_stereo_f32_t](repeating: noctilio_stereo_f32_t(left: 0, right: 0),
                                                 count: 512)
                _ = out.withUnsafeMutableBufferPointer { buf in
                    noctilio_process(buf.baseAddress, UInt32(512))
                }
                let after = noctilio_crossfade_progress()
                try expect(after > before,
                           "the crossfade progress did not advance (\(before) → \(after))")
                noctilio_crossfade_abort()
                print("  crossfade: progress \(String(format: "%.3f", before)) → "
                      + String(format: "%.3f", after))
            }
        }

        playbackCheck("the Swift engine wrapper loads, plays, advances, seeks and meters") {
            let engine = NoctilioPlaybackEngine.shared
            let tmp = Self.tempURL("wrapper")
            defer { try? FileManager.default.removeItem(at: tmp) }
            _ = try Self.writeTestTone(url: tmp, sampleRate: 48000, seconds: 1.0,
                                        frequency: 440, amplitude: 0.5)
            try expect(engine.start(sampleRate: 48000, bufferFrames: 512),
                       "the wrapper could not start the engine: \(engine.lastError ?? "?")")
            defer { engine.shutdown() }
            try expect(engine.load(deck: 0, url: tmp),
                       "the wrapper could not load the tape: \(engine.lastError ?? "?")")
            try expect(engine.deckLoaded[0], "deck 0 reports no tape")
            try expect(engine.play(deck: 0), "the wrapper could not play deck 0")
            var out = [noctilio_stereo_f32_t](repeating: noctilio_stereo_f32_t(left: 0, right: 0),
                                             count: 512)
            out.withUnsafeMutableBufferPointer { buf in
                engine.render(into: buf.baseAddress!, frames: 512)
            }
            try expect(engine.positionFrames(deck: 0) == 512,
                       "the wrapper position is \(engine.positionFrames(deck: 0)), expected 512")
            try expect(engine.seek(deck: 0, frame: 24000), "the wrapper seek failed")
            try expect(engine.positionFrames(deck: 0) == 24000,
                       "the wrapper position after the seek is \(engine.positionFrames(deck: 0))")
            let meters = engine.meters()
            try expect(meters.isValid, "the wrapper meters report UNKNOWN after a render")
            try expect(abs(meters.correlation - 1.0) < 0.001,
                       "the wrapper correlation is \(meters.correlation), expected +1.0")
            try expect(meters.peakLeftDB < 0 && meters.peakLeftDB > -20,
                       "the wrapper peak is \(meters.peakLeftDB) dBFS")
        }

        playbackCheck("the transport configures a tape: the engine rate is the FILE's rate") {
            let tmp = Self.tempURL("transport")
            defer { try? FileManager.default.removeItem(at: tmp) }
            _ = try Self.writeTestTone(url: tmp, sampleRate: 44100, seconds: 0.5,
                                        frequency: 440, amplitude: 0.5)
            let transport = TapeTransport()
            try transport.configure(url: tmp)
            try expect(transport.isFileLoaded, "the transport reports no file")
            try expect(transport.duration > 0.49 && transport.duration < 0.51,
                       "duration \(transport.duration)")
            try expect(transport.pollFrame() == 0, "position \(transport.pollFrame())")
            // A seek must land WHERE IT WAS ASKED. The clamp is in FRAMES:
            // it used to be clamped against the duration in SECONDS, which
            // pinned every scrub of an 8-second tape to 8 frames — the
            // playhead snapped back to zero on every drag.
            transport.seek(toFrame: 11025)          // 0.25 s at 44.1 kHz
            try expect(transport.pollFrame() == 11025,
                       "the seek landed at frame \(transport.pollFrame()), expected 11025")
            transport.seek(toFrame: 22050)          // 0.5 s
            try expect(transport.pollFrame() == 22050,
                       "the second seek landed at frame \(transport.pollFrame()), expected 22050")
            // The seek LATENCY — the whole feel of a scrub depends on it.
            var worstSeek: Double = 0
            for i in 0..<10 {
                let t0 = CACurrentMediaTime()
                transport.seek(toFrame: Double(i) * 2205)
                worstSeek = max(worstSeek, CACurrentMediaTime() - t0)
            }
            print(String(format: "  seek latency: worst %.2f ms over 10 seeks",
                         worstSeek * 1000.0))
            try expect(worstSeek < 0.050,
                       "the worst seek took \(worstSeek * 1000.0) ms (budget 50 ms)")
            // The engine does NOT resample — it must run at the tape's rate.
            try expect(NoctilioPlaybackEngine.shared.sampleRate == 44100,
                       "the engine runs at \(NoctilioPlaybackEngine.shared.sampleRate) Hz, expected 44100")
            try expect(NoctilioPlaybackEngine.shared.deckLoaded[0], "deck 0 reports no tape")
            try expect(!NoctilioPlaybackEngine.shared.deckSource(0).converted,
                       "a 16-bit PCM WAV must take the NATIVE engine path")
        }

        playbackCheck("the transport converts a file the engine's codec cannot read") {
            let tmp = Self.tempURL("floatwav")
            defer { try? FileManager.default.removeItem(at: tmp) }
            let frames = 22050
            var pcm = [Float](repeating: 0, count: frames * 2)
            for i in 0..<frames {
                let s = Float(0.5 * sin(2.0 * .pi * 440.0 * Double(i) / 44100.0))
                pcm[2 * i] = s
                pcm[2 * i + 1] = s
            }
            try WAVWriter.write(url: tmp, channels: 2, sampleRate: 44100,
                                interleavedSamples: pcm, float: true)
            let transport = TapeTransport()
            try transport.configure(url: tmp)
            try expect(transport.isFileLoaded, "the transport reports no file")
            let source = NoctilioPlaybackEngine.shared.deckSource(0)
            try expect(source.converted, "a float WAV must be reported as CONVERTED")
            try expect(NoctilioPlaybackEngine.shared.deckLoaded[0], "deck 0 reports no tape")
            print("  transport: engine path = \(source.note)")
        }

        print("")
        print("selftest: \(passed) passed, \(failures) failed "
              + "(\(playbackPassed) playback-engine checks, \(passed - playbackPassed) spectral checks)")
        return failures == 0 ? 0 : 1
    }

    // MARK: - Helpers

    struct TestError: LocalizedError {
        let message: String
        init(_ message: String) { self.message = message }
        var errorDescription: String? { message }
    }

    private static func expect(_ cond: Bool, _ what: String) throws {
        if !cond { throw TestError(what) }
    }

    // MARK: - Playback-engine helpers

    /// A unique temporary file path for a generated test tape.
    private static func tempURL(_ name: String) -> URL {
        FileManager.default.temporaryDirectory
            .appendingPathComponent("CassettePlayerSelfTest-\(name)-\(UUID().uuidString).wav")
    }

    /// Write a 16-bit PCM WAV holding a dual-mono tone (L == R, so the
    /// engine's correlation must read +1.0).
    private static func writeTestTone(url: URL, sampleRate: Int, seconds: Double,
                                      frequency: Double, amplitude: Float) throws -> Int {
        let frames = Int(Double(sampleRate) * seconds)
        var pcm = [Float](repeating: 0, count: frames * 2)
        for i in 0..<frames {
            let s = amplitude * Float(sin(2.0 * .pi * frequency * Double(i) / Double(sampleRate)))
            pcm[2 * i] = s
            pcm[2 * i + 1] = s
        }
        try WAVWriter.write(url: url, channels: 2, sampleRate: sampleRate,
                            interleavedSamples: pcm)
        return frames
    }

    /// Run a body against a freshly initialised playback engine. The C
    /// engine is a process singleton, so it is always shut down again.
    private static func withPlaybackEngine(_ body: () throws -> Void) throws {
        if noctilio_is_initialised() { noctilio_shutdown() }
        var cfg = noctilio_config_t()
        cfg.sample_rate = 48000
        cfg.buffer_frames = 512
        cfg.max_tracks = UInt8(NOCTILIO_MAX_TRACKS)
        guard noctilio_init(&cfg) == NOCTILIO_OK else {
            throw TestError("noctilio_init failed")
        }
        defer { noctilio_shutdown() }
        try body()
    }
}
