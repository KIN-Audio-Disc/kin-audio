//
// WaveformEnvelope.swift
// CassettePlayer
//
// The waveform lane's data source. TWO inputs, ONE rule:
//
//   • THE ENGINE decides what is KNOWN. A pixel column is drawn only when
//     the engine has completed the peak tile that covers it
//     (`noctilio_spectro_peaks`, declared in noctilio_tiles.h — audit P2).
//     A tile the engine has not produced yet (the still-open tile), has
//     evicted, or never produced reports NOCTILIO_ERR_NOT_FOUND, which
//     surfaces here as Column(isKnown: false): the lane leaves that pixel
//     BLANK (background only), NEVER a zero-amplitude line. NOT_FOUND means
//     unknown, not silent — a correctness requirement, not a cosmetic one.
//
//   • THE RAW SAMPLES give each column its exact SHAPE. The C API reports
//     one (min, max, RMS) per peak tile, and a tile spans 128 × hop frames —
//     16 384 frames at the finest tier, which is ~0.37 s at 44.1 kHz. That
//     is FAR coarser than a pixel column at any normal zoom, so drawing the
//     tile's min/max as the column's min/max renders the lane as a row of
//     fat blocks instead of a waveform (this is the named C gap: the C API
//     has no sub-tile resolution). The app already holds the decoded PCM
//     (it is what feeds the tile engine), so the column's min/max/RMS is
//     computed from the samples that fall inside it — sample-exact — while
//     the engine's tile measurement BOUNDS it: the rendered column is
//     clamped into the engine's measured range, so a column can never
//     claim an amplitude the engine did not measure.
//
// WHY BOTH, AND NOT JUST THE SAMPLES
// ----------------------------------
// The engine's peak accumulator exists so a DEVICE can draw a waveform
// without holding the whole PCM in RAM. On the desktop the PCM is already
// there — but if the lane drew from the samples alone, it would paint a
// region the engine has not measured yet, and the lane would drift out of
// step with the spectrogram. Gating on the engine keeps the lane and the
// spectrogram honest about what has actually been analysed, and keeps the
// C peak path on the real render path (not decoration).
//
// WHAT THE C API STILL CANNOT DO (named gap, unchanged)
// ------------------------------------------------------
// Sub-tile peak resolution: the engine measures one (min, max, RMS) per
// 16 384-frame tile, so the lane's per-pixel shape cannot come from the
// engine alone. TODO(C): expose per-column or per-32-frame peaks so the
// envelope can drop its PCM retention entirely.

import CNoctilio
import Foundation

final class WaveformEnvelope {
    /// One pixel column's min/max/RMS. `isKnown == false` (the C call
    /// returned NOT_FOUND) means "no data yet" — the view draws nothing for
    /// it, never silence.
    struct Column {
        let minValue: Float
        let maxValue: Float
        let rmsValue: Float
        let isKnown: Bool
        /// False when the RMS could not be measured (no samples in the
        /// column and no engine tile) — the view draws the envelope without
        /// a core rather than inventing one.
        let isRMSKnown: Bool

        init(minValue: Float, maxValue: Float, rmsValue: Float = 0,
             isKnown: Bool = true, isRMSKnown: Bool = false) {
            self.minValue = minValue
            self.maxValue = maxValue
            self.rmsValue = rmsValue
            self.isKnown = isKnown
            self.isRMSKnown = isRMSKnown
        }

        /// The honest rendering of NOT_FOUND: blank, not zero.
        static let unknown = Column(minValue: 0, maxValue: 0, isKnown: false, isRMSKnown: false)
    }

    /// How far the engine has consumed the stream, in frames. The waveform
    /// lane watches this: the engine publishes its peak tiles ASYNCHRONOUSLY
    /// (on the producer queue), so a lane that is only repainted on a
    /// timeline change would stay blank until the playhead moves.
    var enginePositionFrames: Int { provider.positionFrames }

    let totalFrames: Int

    /// The engine this adapter pages. Retained strongly; the provider never
    /// references the envelope back, so there is no cycle.
    private let provider: NoctilioTileProvider

    /// Interleaved stereo Float32 PCM, retained for the per-column shape
    /// (the app already holds this buffer for the tile provider, and Swift
    /// arrays are copy-on-write, so this adds no new memory until a
    /// mutation — which never happens).
    private let pcm: [Float]

    /// Bind to a live provider. The provider must already have been fed (push
    /// runs on its own queue; tiles appear progressively and NOT_FOUND
    /// columns flip to known on later repaints — no callback needed).
    init(provider: NoctilioTileProvider, pcm: [Float], totalFrames: Int) {
        self.provider = provider
        self.pcm = pcm
        self.totalFrames = totalFrames
    }

    /// The only tier paged here: the finest pyramid level. Even its tile span
    /// (128 * hop = 16 384 frames) is the coarsest measurement the C API
    /// offers, so there is no level-selection logic to keep — a "zoom
    /// matching" level would always clamp to the finest.
    private var finestLevel: Int { max(0, provider.numLevels - 1) }

    /// The frame span of one peak tile at the finest level (128 × hop).
    private var tileSpanFrames: Double {
        Double(NoctilioTiles.framesPerTile * provider.levelInfo(finestLevel).hop)
    }

    // MARK: - The column cache

    /// The last computed columns, and the inputs they were computed from.
    ///
    /// WHY: the waveform lane repaints on every timeline change — and the
    /// playhead moves on EVERY frame during playback. Recomputing the
    /// envelope means walking every visible sample (350 000+ at the whole-
    /// tape overview), so an uncached lane re-reads the entire file 60
    /// times a second for a picture that did not change.
    ///
    /// The cache key is (visible range, width, tile epoch). The tile epoch
    /// is the engine's position divided by the tile span: it changes only
    /// when a peak tile COMPLETES, which is exactly when a column can
    /// change from unknown to known. So the envelope is recomputed a few
    /// times a second while a tape plays (once per completed tile) instead
    /// of once per frame.
    private var cachedColumns: [Column] = []
    private var cachedStart: Double = .nan
    private var cachedVisible: Double = .nan
    private var cachedWidth: Int = 0
    private var cachedEpoch: Int = -1

    // MARK: - Per-pixel-column queries

    /// Min/max/RMS per pixel column for the visible range.
    ///
    /// The engine decides which columns are KNOWN; the raw samples give each
    /// known column its exact shape, bounded by the engine's measurement.
    /// Unknown columns stay blank — never silence.
    ///
    /// This is the only entry point the waveform lane needs per redraw.
    func columns(startFrame: Double, visibleFrames: Double, width: Int) -> [Column] {
        guard totalFrames > 0, width > 1, visibleFrames > 0 else { return [] }
        let level = finestLevel
        let hop = provider.levelInfo(level).hop
        // SAME tile_x math as the spectrogram renderer: one tile covers
        // 128 columns of hop frames, so tileX = floor(frame / (128 * hop)).
        // Tile boundaries nest across levels (hop halves per level), which
        // is what keeps the lane aligned with every spectrogram tier for
        // free.
        let tileSpan = Double(NoctilioTiles.framesPerTile * hop)
        guard tileSpan > 0 else { return [] }
        let ppf = visibleFrames / Double(width)

        // The cache: same view, same width, and no new tile has completed
        // since the last computation → the columns cannot have changed.
        let epoch = Int(Double(provider.positionFrames) / tileSpan)
        if cachedWidth == width, cachedWidth > 1,
           cachedStart == startFrame, cachedVisible == visibleFrames,
           cachedEpoch == epoch {
            return cachedColumns
        }

        var out = [Column](repeating: .unknown, count: width)

        // ── Pass 1: the raw samples — the exact shape of every column ───
        var colMin = [Float](repeating: Float.greatestFiniteMagnitude, count: width)
        var colMax = [Float](repeating: -Float.greatestFiniteMagnitude, count: width)
        var colSumSq = [Double](repeating: 0, count: width)
        var colCount = [Int](repeating: 0, count: width)

        let f0 = max(0, Int(floor(startFrame)))
        let f1 = min(totalFrames, Int(ceil(startFrame + visibleFrames)))
        if f1 > f0 {
            // One pass: each raw frame lands in exactly one pixel column.
            for f in f0..<f1 {
                let col = Int((Double(f) - startFrame) / visibleFrames * Double(width))
                guard col >= 0, col < width else { continue }
                let m = min(max((pcm[2 * f] + pcm[2 * f + 1]) * 0.5, -1.0), 1.0)
                if m < colMin[col] { colMin[col] = m }
                if m > colMax[col] { colMax[col] = m }
                colSumSq[col] += Double(m * m)
                colCount[col] += 1
            }
        }

        // ── Pass 2: the engine — which regions are KNOWN, and their bounds ─
        for x in 0..<width {
            let a = startFrame + Double(x) * ppf
            let b = a + ppf
            let tx0 = Int(floor(a / tileSpan))
            let tx1 = max(tx0, Int(ceil(b / tileSpan)) - 1)
            var tileLo = Float.greatestFiniteMagnitude
            var tileHi = -Float.greatestFiniteMagnitude
            var tilePower = 0.0
            var tileWeight = 0.0
            var known = false
            for tx in tx0...tx1 {
                // nil == NOT_FOUND (not produced / still open / evicted):
                // contributes nothing; a pixel with no known tile stays
                // .unknown (blank), never zero.
                guard let p = provider.peaks(level: level, tileX: tx) else { continue }
                known = true
                if p.min < tileLo { tileLo = p.min }
                if p.max > tileHi { tileHi = p.max }
                let tileStart = Double(tx) * tileSpan
                let covered = max(0.0, min(b, tileStart + tileSpan) - max(a, tileStart))
                if covered > 0 {
                    tileWeight += covered
                    tilePower += covered * Double(p.rms * p.rms)
                }
            }
            // The engine has not measured this region yet → UNKNOWN, blank.
            guard known else { continue }

            var lo: Float
            var hi: Float
            var rms: Float
            var rmsKnown: Bool
            if colCount[x] > 0 {
                // The samples give the exact shape; the engine's measured
                // tile range BOUNDS it — a column can never claim an
                // amplitude the engine did not measure.
                lo = max(colMin[x], tileLo)
                hi = min(colMax[x], tileHi)
                rms = Float((colSumSq[x] / Double(colCount[x])).squareRoot())
                rmsKnown = true
            } else {
                // No sample in this column (zoomed in past the sample
                // resolution): the engine's tile measurement is all there is.
                lo = tileLo
                hi = tileHi
                rms = tileWeight > 0 ? Float((tilePower / tileWeight).squareRoot()) : 0
                rmsKnown = tileWeight > 0
            }
            out[x] = Column(minValue: lo, maxValue: hi, rmsValue: rms,
                            isKnown: true, isRMSKnown: rmsKnown)
        }

        // ── Pass 3: sample-hold for the sub-sample columns ───────────────
        // When ppf < 1 there are more pixels than samples, so some columns
        // hold no sample at all. They inherit the last measured column, so
        // a zoomed-in waveform stays continuous instead of dotted.
        var lastMin = Float.greatestFiniteMagnitude
        var lastMax = -Float.greatestFiniteMagnitude
        var lastRMS: Float = 0
        var lastRMSKnown = false
        for x in 0..<width where out[x].isKnown && colCount[x] == 0 {
            if lastMin <= lastMax {
                out[x] = Column(minValue: lastMin, maxValue: lastMax, rmsValue: lastRMS,
                                isKnown: true, isRMSKnown: lastRMSKnown)
            }
        }
        for x in 0..<width where out[x].isKnown && colCount[x] > 0 {
            lastMin = out[x].minValue
            lastMax = out[x].maxValue
            lastRMS = out[x].rmsValue
            lastRMSKnown = out[x].isRMSKnown
        }

        cachedColumns = out
        cachedStart = startFrame
        cachedVisible = visibleFrames
        cachedWidth = width
        cachedEpoch = epoch
        return out
    }
}
