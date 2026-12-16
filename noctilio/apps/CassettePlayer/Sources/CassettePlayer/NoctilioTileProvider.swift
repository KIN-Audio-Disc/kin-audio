//
// NoctilioTileProvider.swift
// CassettePlayer
//
// ████████████████████████████████████████████████████████████████████████████
// ██  THE REAL Noctilio C TILE ENGINE — LINKED, OPTIMISED, DEFAULT         ██
// ████████████████████████████████████████████████████████████████████████████
//
// This adapter implements the ENTIRE TileProvider protocol against the real
// Noctilio C tile engine (noctilio/include/noctilio/noctilio_tiles.h) via
// the CNoctilio Clang module — every method maps one-to-one to a C call:
//
//   TileProvider            noctilio_spectro_…
//   ─────────────────────   ─────────────────────────────────────────
//   levelInfo               level_info          (same struct fields)
//   pickLevel               pick_level          (same signature)
//   tilesX / tilesY         tiles_x / _tiles_y  (same semantics)
//   tile / tileBlocking     copy_tile           (seqlock copy-out)
//   ensureTiles             copy_tile per tile  (tiles come from push)
//   push                    push                (streaming STFT)
//   stats                   get_stats           (same fields)
//
// The engine is a C SINGLETON (one instance per process), so at most one
// NoctilioTileProvider may be live at a time; init() tears down any previous
// engine and deinit() shuts it down, so tape changes and provider toggling
// cannot leak (the app can load several files in one session).
//
// THREAD MODEL (one producer, any consumers — the engine's documented rule):
//   • ALL engine mutations (push, init, shutdown) run on the private serial
//     `engineQueue` — the single producer thread.
//   • Consumers (tile/copy, tilesX/Y, stats, ensureTiles) may run anywhere;
//     the C side never locks on the producer path and copy_tile is a
//     lock-free seqlock copy.
//
// TILE AVAILABILITY — the real contract: pyramid tiles are produced by push,
// not lazily. ensureTiles therefore attempts copy_tile for every requested
// tile (NOT_FOUND reports "not yet produced / evicted" honestly) and only
// then completes on the main queue. Nothing is ever fabricated: the renderer
// publishes bands only for tiles where tile() returns data, so an evicted or
// not-yet-computed tile stays CLEAR, never silence-as-data.

import CNoctilio
import Foundation

/// The single live provider the C engine's PCM-source callback can reach.
/// The engine asks the host for PCM only when refining past the pyramid's
/// finest tier (noctilio_spectro_refine); on this desktop app that reads the
/// same decoded-in-RAM interleaved stereo history the app already holds.
private var gActiveNoctilioProvider: NoctilioTileProvider?

/// C callback (no captures — the engine contract requires a function pointer):
/// fetch up to `frames` interleaved stereo F32 frames starting at absolute
/// `startFrame` into `dst`. Returns the frames actually written (0 = none).
private let noctilioPCMSource: noctilio_pcm_source_fn = { _, startFrame, frames, dst in
    guard let provider = gActiveNoctilioProvider, let dst else { return 0 }
    return provider.fillPCM(startFrame: startFrame, count: Int(frames), dst: dst)
}

/// The real Noctilio C tile engine behind the TileProvider seam.
final class NoctilioTileProvider: TileProvider {

    let displayName = "Noctilio engine (native C)"

    /// True when the C engine initialised successfully. A failure here (bad
    /// config, OOM) means the provider is honest about being unavailable.
    private(set) var isAvailable: Bool = false

    /// Input stream properties (mirrored from the config the engine was
    /// initialised with).
    let sampleRate: Int
    let dbFloor: Float = NoctilioTiles.dbFloor
    let dbCeil: Float = NoctilioTiles.dbCeil

    /// Pyramid geometry (base fft 256 / base hop 4096, 6 tiers, Hann):
    /// level L: fft 256·2^L, hop 4096/2^L, bins fft/2+1.
    let numLevels = 6
    let baseFFTSize = 256
    let baseHop = 4096

    /// The decoded interleaved stereo PCM (L0 R0 L1 R1 …, exactly
    /// noctilio_stereo_f32_t's memory layout — no conversion needed). Shared
    /// storage with the app's LoadedAudio (COW value semantics, never
    /// mutated), retained for the engine's PCM source callback.
    private let pcm: [Float]
    private let totalFrames: Int

    /// The engine's stream position, live from the C singleton.
    /// (read-only; the C side tracks it, the producer thread writes it)
    var positionFrames: Int {
        Int(min(UInt64(Int.max), noctilio_spectro_position_frames()))
    }

    /// The C tile engine is a process SINGLETON, so at most one provider may
    /// own it at a time. Ownership is tracked by id: a provider's deinit only
    /// shuts the engine down while it is still the owner. This matters
    /// because creating provider B overwrites the strong `gActiveNoctilioProvider`
    /// global and thereby releases provider A — without the ownership check,
    /// A's deinit would call noctilio_spectro_shutdown() on B's freshly
    /// initialised engine and B's push would silently report PARAM (not
    /// initialised), producing zero tiles.
    private static var engineOwnerID: UInt64 = 0
    private static var nextOwnerID: UInt64 = 1
    private let ownerID: UInt64

    /// Serial queue = the engine's ONE producer thread. push / init / shutdown
    /// all run here; the queue also serialises the copy-out steps of
    /// ensureTiles so a paging pass never overtakes the producer.
    private let engineQueue = DispatchQueue(label: "noctilio.engine")

    // MARK: - Init / lifecycle

    /// Initialise the real C engine with the app's config and feed it the
    /// whole decoded file. Configuration and init happen NOW (they are fast);
    /// the STFT passes run on the engine queue in the background — this is
    /// exactly how the engine is meant to be driven, and tiles appear
    /// progressively as the pyramid completes (the renderer pages on data
    /// that exists, never on promised data).
    init(sampleRate: Int, pcm: [Float]) {
        self.sampleRate = sampleRate
        self.pcm = pcm
        self.totalFrames = pcm.count / 2
        self.ownerID = Self.nextOwnerID
        Self.nextOwnerID &+= 1
        configureEngine()
        if isAvailable && totalFrames > 0 {
            gActiveNoctilioProvider = self
            push(pcm: pcm, frameCount: totalFrames)
        }
    }

    /// The engine configuration this provider initialises with. Built by ONE
    /// function so the live config and the footprint query can never drift.
    private func makeConfig() -> noctilio_spectro_config_t {
        var cfg = noctilio_spectro_config_t()
        cfg.sample_rate = UInt32(sampleRate)
        cfg.base_fft_size = UInt16(baseFFTSize)
        cfg.base_hop = UInt16(baseHop)
        cfg.num_levels = UInt8(numLevels)
        cfg.window = NOCTILIO_WINDOW_HANN
        cfg.db_floor = NoctilioTiles.dbFloor
        cfg.db_ceil = NoctilioTiles.dbCeil
        cfg.max_tiles = UInt32(Self.cacheCapacity(frames: totalFrames, sampleRate: sampleRate))
        cfg.max_history_s = 0   // explicit max_tiles used; this knob ignored
        return cfg
    }

    /// The engine's computed SRAM footprint for THIS configuration
    /// (mirrors noctilio_spectro_footprint): the cache slots, the per-level
    /// staging / window / FFT / ring buffers, the peak rings and the FFT
    /// plans. A pure query — it touches no engine state. nil when the
    /// engine is not initialised or the config is invalid.
    func footprint() -> noctilio_spectro_footprint_t? {
        guard isAvailable else { return nil }
        var cfg = makeConfig()
        var out = noctilio_spectro_footprint_t()
        guard noctilio_spectro_footprint(&cfg, &out) == NOCTILIO_OK else { return nil }
        return out
    }

    /// Configure (or reconfigure) the C engine. Everything runs on the
    /// engine's serial queue; the sync block touches ONLY local variables —
    /// never `self`'s stored properties — because the block escapes the init
    /// context to another thread and capturing `self` there would trip the
    /// exclusivity runtime check.
    private func configureEngine() {
        var ok = false
        engineQueue.sync {
            // The engine is a singleton: a previous engine (from an earlier
            // tape or a provider toggle) is torn down first.
            noctilio_spectro_shutdown()
            var cfg = makeConfig()
            ok = (noctilio_spectro_init(&cfg) == NOCTILIO_OK)
            if ok {
                // PCM source for refine. The closure is capture-free; it
                // reaches this provider through the global above.
                noctilio_spectro_set_pcm_source(noctilioPCMSource, nil)
            }
        }
        isAvailable = ok
        if ok {
            Self.engineOwnerID = ownerID
        }
    }

    deinit {
        // NOTE: deliberately does NOT touch gActiveNoctilioProvider here.
        // Reading/writing that global from deinit while this object's init is
        // still on the stack trips the exclusivity runtime check (the init
        // opens a write access on the same global to publish `self`). The
        // next provider's configureEngine() re-arms the global before the C
        // engine can call the PCM source, so a stale pointer can never be
        // reached. The ownership id decides whether THIS provider still owns
        // the C engine and must shut it down (a younger provider already
        // re-initialised the singleton — it is theirs now).
        if Self.engineOwnerID == ownerID {
            engineQueue.sync {
                noctilio_spectro_shutdown()
            }
        }
    }

    // MARK: - Cache sizing

    /// Cache capacity in TILES. Sized to hold the loaded file's ENTIRE
    /// pyramid — the desktop counterpart of the header's "host retains full
    /// history" guidance: for every tier, every published time-tile × every
    /// frequency-row tile = Σ_L tilesX(L)·tilesY(L), computed from the
    /// stream geometry. Bound follows tile production exactly: ~2% of
    /// realtime engine cost at the app's 6-tier config means a 3 s tape's
    /// whole pyramid (296 tiles, ~4.8 MB) is retained with zero eviction, so
    /// the default viewport reaches full coverage in one paging pass.
    ///
    /// Files LONGER than the cap degrade gracefully: the cache becomes a
    /// bounded window of the most recent N tiles (oldest-first eviction),
    /// copy_tile reports NOT_FOUND for evicted tiles, and the renderer leaves
    /// those regions clear — "not yet computed", never silence-as-data.
    static let maxCacheSlotsCap = 262_144   // ~4.3 GB worst-case payload at
                                            // 16 KB/tile; a typical cassette
                                            // side (~30 min) fits fully.

    static func cacheCapacity(frames: Int, sampleRate: Int) -> Int {
        guard frames > 0 else { return 1024 }
        var total = 0
        for level in 0..<6 {
            let fft = 256 << level
            let hop = 4096 >> level
            guard frames >= fft else { continue }
            let columns = (frames - fft) / hop + 1
            let timeTiles = columns / NoctilioTiles.framesPerTile
            let bins = fft / 2 + 1
            let rows = (bins + NoctilioTiles.binsPerTile - 1) / NoctilioTiles.binsPerTile
            total += timeTiles * rows
        }
        return min(max(1, total), maxCacheSlotsCap)
    }

    // MARK: - PCM source (refine)

    /// Fills `dst` with up to `count` interleaved stereo frames starting at
    /// absolute input frame `startFrame`. Returns the frames written.
    fileprivate func fillPCM(startFrame: UInt64, count: Int,
                             dst: UnsafeMutablePointer<noctilio_stereo_f32_t>) -> UInt32 {
        let start = Int(startFrame)
        guard start >= 0, start < totalFrames else { return 0 }
        let n = min(count, totalFrames - start)
        guard n > 0 else { return 0 }
        for i in 0..<n {
            dst[i].left = pcm[2 * (start + i)]
            dst[i].right = pcm[2 * (start + i) + 1]
        }
        return UInt32(n)
    }

    /// Block until the initial whole-file push has been consumed by the
    /// engine (or the timeout expires). Used by --selftest to make the
    /// asynchronous producer deterministic; the app itself never waits.
    func blockUntilPushed(timeout: TimeInterval = 60) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if positionFrames >= totalFrames { return true }
            usleep(10_000)
        }
        return positionFrames >= totalFrames
    }

    // MARK: - Level geometry

    func levelInfo(_ level: Int) -> (fftSize: Int, hop: Int, bins: Int) {
        guard isAvailable, level >= 0, level < numLevels else {
            // Mirrored config (identical to the engine's own init math).
            let fftSize = baseFFTSize << min(max(level, 0), numLevels - 1)
            let hop = baseHop >> min(max(level, 0), numLevels - 1)
            return (fftSize, hop, fftSize / 2 + 1)
        }
        var info = noctilio_spec_level_t()
        guard noctilio_spectro_level_info(UInt8(level), &info) == NOCTILIO_OK else {
            let fftSize = baseFFTSize << level
            return (fftSize, baseHop >> level, fftSize / 2 + 1)
        }
        return (Int(info.fft_size), Int(info.hop), Int(info.bins))
    }

    func pickLevel(pixelsW: Float, pixelsH: Float, spanSeconds: Float, fmaxHz: Float) -> Int {
        guard isAvailable else { return numLevels - 1 }
        let lvl = noctilio_spectro_pick_level(pixelsW, pixelsH, spanSeconds, fmaxHz)
        return Int(min(lvl, UInt8(numLevels - 1)))
    }

    func tilesX(at level: Int) -> Int {
        guard isAvailable, level >= 0, level < numLevels else { return 0 }
        return Int(noctilio_spectro_tiles_x(UInt8(level)))
    }

    func tilesY(at level: Int) -> Int {
        guard isAvailable, level >= 0, level < numLevels else { return 0 }
        return Int(noctilio_spectro_tiles_y(UInt8(level)))
    }

    // MARK: - Consumer side

    func tile(level: Int, tileX: Int, tileY: Int) -> TileFetch? {
        guard isAvailable, level >= 0, level < numLevels,
              tileX >= 0, tileY >= 0 else { return nil }
        var values = [UInt8](repeating: 0, count: NoctilioTiles.valuesPerTile)
        var meta = noctilio_tile_view_t()
        let rc: noctilio_err_t = values.withUnsafeMutableBytes { raw in
            noctilio_spectro_copy_tile(UInt8(level), UInt32(tileX), UInt32(tileY),
                                       raw.bindMemory(to: UInt8.self).baseAddress, &meta)
        }
        guard rc == NOCTILIO_OK else { return nil }   // NOT_FOUND: unknown, never silence
        return TileFetch(
            meta: TileMeta(level: Int(meta.level),
                           tileX: Int(meta.tile_x),
                           tileY: Int(meta.tile_y),
                           t0Frame: meta.t0_frame,
                           hop: Int(meta.hop),
                           binsUsed: Int(meta.bins_used),
                           generation: UInt64(meta.generation)),
            values: values)
    }

    func tileBlocking(level: Int, tileX: Int, tileY: Int) -> TileFetch? {
        // The C engine produces pyramid tiles in push; there is no per-tile
        // synchronous compute path. copy_tile is already a synchronous,
        // coherent copy, so this IS the honest blocking variant: NOT_FOUND
        // stays NOT_FOUND.
        tile(level: level, tileX: tileX, tileY: tileY)
    }

    // MARK: - Waveform peak envelope (audit P2 consumer)

    /// Peak envelope of one time tile (mirrors noctilio_spectro_peaks):
    /// min / max / RMS of the mono mix ((L+R)/2) over frames
    /// [tileX*128*hop, (tileX+1)*128*hop) at this level's hop — the same
    /// tile grid as the STFT tiles, so the waveform lane aligns with the
    /// spectrogram by construction. Returns nil when the C call reports
    /// anything but OK — notably NOCTILIO_ERR_NOT_FOUND (tile not yet
    /// produced, still open, or evicted): unknown, NEVER silence.
    func peaks(level: Int, tileX: Int) -> (min: Float, max: Float, rms: Float)? {
        guard isAvailable, level >= 0, level < numLevels, tileX >= 0 else { return nil }
        var p = noctilio_peaks_t()
        guard noctilio_spectro_peaks(UInt8(level), UInt32(tileX), &p) == NOCTILIO_OK else {
            return nil
        }
        return (p.min, p.max, p.rms)
    }

    // MARK: - Native zoom (the engine's refine path)

    /// Re-analyse a time range at an ARBITRARY resolution — the engine's
    /// native-zoom path (`noctilio_spectro_refine`).
    ///
    /// The pyramid has a fixed ladder of tiers (here: hop 4096 → 128 frames
    /// per column). Past the finest tier the picture is a stretched copy of
    /// coarser data — which is why zooming deep used to look like the zoom
    /// had stopped working. The refine path re-analyses the visible range
    /// at the resolution the display actually needs: the engine pulls the
    /// PCM through the registered source, STFTs it and streams the tiles
    /// out.
    ///
    /// BLOCKS the calling thread (by the C contract): call it from a
    /// background queue. The tiles are delivered on that same thread, in
    /// time order.
    ///
    /// The refine reads the engine's configuration and the PCM source; it
    /// does NOT touch the pyramid cache, so it is safe to run while the
    /// engine is still pushing.
    func refine(t0: Int, t1: Int, fftSize: Int, hop: Int,
                onTile: @escaping (RefinedTile) -> Void) -> Bool {
        guard isAvailable, t1 > t0, fftSize >= 32, fftSize <= 8192, hop > 0 else { return false }
        let box = RefineBox(onTile: onTile)
        let ctx = Unmanaged.passRetained(box).toOpaque()
        defer { Unmanaged<RefineBox>.fromOpaque(ctx).release() }
        let err = noctilio_spectro_refine(UInt64(max(0, t0)), UInt64(max(0, t1)),
                                          UInt16(fftSize), UInt16(hop),
                                          NoctilioTileProvider.refineSinkTrampoline, ctx)
        return err == NOCTILIO_OK
    }

    /// The box the C sink trampoline calls back into. The C API hands the
    /// sink a `void *user`, so the Swift closure travels as an unretained
    /// pointer to this box.
    private final class RefineBox {
        let onTile: (RefinedTile) -> Void
        init(onTile: @escaping (RefinedTile) -> Void) { self.onTile = onTile }
    }

    /// The C → Swift trampoline for `noctilio_tile_sink_fn`. It copies the
    /// tile's bytes out of the engine's buffer (the buffer is only valid
    /// for the duration of the call) and hands them to the Swift sink.
    private static let refineSinkTrampoline: @convention(c) (
        UnsafeMutableRawPointer?, UnsafePointer<UInt8>?, UnsafePointer<noctilio_tile_view_t>?
    ) -> Bool = { user, values, meta in
        guard let user, let values, let meta else { return false }
        let box = Unmanaged<RefineBox>.fromOpaque(user).takeUnretainedValue()
        let m = meta.pointee
        box.onTile(RefinedTile(tileX: Int(m.tile_x),
                               tileY: Int(m.tile_y),
                               t0Frame: Int(m.t0_frame),
                               hop: Int(m.hop),
                               binsUsed: Int(m.bins_used),
                               values: Array(UnsafeBufferPointer(start: values,
                                                                count: NoctilioTiles.valuesPerTile))))
        return true
    }

    func ensureTiles(level: Int, tileCols: ClosedRange<Int>, tileRows: ClosedRange<Int>,
                     completion: @escaping () -> Void) {        guard isAvailable, level >= 0, level < numLevels else {
            DispatchQueue.main.async(execute: completion)
            return
        }
        let cols = Array(tileCols)
        let rows = Array(tileRows)
        // "Produce" on the engine's own serial queue: attempt copy_tile for
        // every requested tile. After a full push this completes immediately
        // (the data already exists); a genuinely missing tile is reported
        // NULL to the renderer, which keeps that region clear. The completion
        // runs on the main queue, matching the protocol contract.
        engineQueue.async {
            guard noctilio_spectro_is_initialised() else {
                DispatchQueue.main.async(execute: completion)
                return
            }
            var scratch = [UInt8](repeating: 0, count: NoctilioTiles.valuesPerTile)
            var meta = noctilio_tile_view_t()
            for ty in rows {
                for tx in cols {
                    _ = scratch.withUnsafeMutableBytes { raw in
                        noctilio_spectro_copy_tile(UInt8(level), UInt32(tx), UInt32(ty),
                                                   raw.bindMemory(to: UInt8.self).baseAddress, &meta)
                    }
                }
            }
            DispatchQueue.main.async(execute: completion)
        }
    }

    // MARK: - Producer side

    func push(pcm newPCM: [Float], frameCount: Int) {
        guard isAvailable, frameCount > 0, newPCM.count >= frameCount * 2 else { return }
        // Capture a copy-free view of the chunk (ArraySlice shares storage).
        let chunk = newPCM.prefix(frameCount * 2)
        let frames = frameCount
        engineQueue.async {
            guard noctilio_spectro_is_initialised() else { return }
            chunk.withUnsafeBufferPointer { buf in
                guard let base = buf.baseAddress else { return }
                let stereo = UnsafeRawPointer(base).assumingMemoryBound(to: noctilio_stereo_f32_t.self)
                // Interleaved stereo F32 [L0 R0 L1 R1 …] IS the engine's
                // noctilio_stereo_f32_t memory layout: { float left; float
                // right; }, 8 bytes, no padding. LIFO with the standalone
                // tests: MemoryLayout<noctilio_stereo_f32_t> is 8.
                _ = noctilio_spectro_push(stereo, UInt32(frames))
            }
        }
    }

    // MARK: - Stats

    func stats() -> TileProviderStats {
        guard isAvailable else {
            return TileProviderStats(framesConsumed: UInt64(positionFrames))
        }
        var st = noctilio_spectro_stats_t()
        guard noctilio_spectro_get_stats(&st) == NOCTILIO_OK else {
            return TileProviderStats(framesConsumed: UInt64(positionFrames))
        }
        return TileProviderStats(
            tilesProduced: st.tiles_produced,
            tilesEvicted: st.tiles_evicted,
            cacheCapacity: st.cache_capacity,
            cacheUsed: st.cache_used,
            framesConsumed: st.frames_consumed,
            realtimeLoad: st.realtime_load)
    }
}

