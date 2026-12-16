//
// TileProvider.swift
// CassettePlayer
//
// The TileProvider seam — the frozen interface the app renders against.
//
// This file mirrors the Noctilio spectral tile contract EXACTLY so the
// real C engine (noctilio/include/noctilio/noctilio_tiles.h) sits
// behind one adapter with NO translation layer:
//
//   C constant                      Swift equivalent
//   NOCTILIO_TILE_BINS         128  NoctilioTiles.binsPerTile
//   NOCTILIO_TILE_FRAMES       128  NoctilioTiles.framesPerTile
//   NOCTILIO_TILE_VALUES       16384 NoctilioTiles.valuesPerTile
//   NOCTILIO_DB_FLOOR_DEFAULT  -100.0f  NoctilioTiles.dbFloor
//   NOCTILIO_DB_CEIL_DEFAULT   0.0f     NoctilioTiles.dbCeil
//   NOCTILIO_MAX_LEVELS        8     NoctilioTiles.maxLevels
//
// Level scheme (from the header): level 0 is the COARSEST. Each level doubles
// fft_size and halves hop. bins = fft_size/2 + 1.
//
// Tile memory layout (from the header):
//     values[bin * NOCTILIO_TILE_FRAMES + frame]
// i.e. row-major, one row per FREQUENCY BIN, row stride 128 bytes — written
// straight into a GPU texture region with x = frame (time) and
// y = bin (frequency), no transpose needed.
//
// Value encoding (from the header): u8 linear-in-dB, 0 = at/below dbFloor
// (silence), 255 = at/above dbCeil (full scale):
//     dB    = dbFloor + (value / 255) * (dbCeil - dbFloor)
//     value = (dB - dbFloor) / (dbCeil - dbFloor) * 255

import Foundation

/// Constants mirrored verbatim from noctilio_tiles.h.
enum NoctilioTiles {
    /// Frequency bins per tile (rows). 128 rows covers a useful display height.
    static let binsPerTile = 128
    /// Time frames per tile (columns). 128 columns keeps tiles square (128x128).
    static let framesPerTile = 128
    /// Total u8 values in one tile = binsPerTile * framesPerTile.
    static let valuesPerTile = binsPerTile * framesPerTile

    /// Default value range. 100 dB of range fits comfortably in 8 bits (~0.39 dB/step).
    static let dbFloor: Float = -100.0
    static let dbCeil: Float = 0.0

    /// Maximum pyramid tiers. At 2^K scaling this spans a 64x zoom range.
    static let maxLevels = 8

    /// Point at which the value quantisation hits full scale.
    static var valueSteps: Float { 255.0 }
}

/// One tier of the pyramid (mirrors noctilio_spec_level_t).
struct TileLevelInfo {
    /// Power of two: 256, 512, 1024, ...
    let fftSize: Int
    /// Frames advanced between columns.
    let hop: Int
    /// fftSize/2 + 1
    let bins: Int
}

/// Metadata for a fetched tile (mirrors noctilio_tile_view_t).
struct TileMeta {
    /// Pyramid tier this tile belongs to.
    var level: Int
    /// Time index within the level.
    var tileX: Int
    /// Frequency index within the level.
    var tileY: Int
    /// Absolute input frame of column 0 (window start of tileX * 128 * hop).
    var t0Frame: UInt64
    /// Frames per column at this level.
    var hop: Int
    /// Rows actually valid (a tail tile may be short of 128 rows).
    var binsUsed: Int
    /// Increments every time this tile is (re)produced.
    var generation: UInt64
}

/// A copied-out tile: 16384 u8 dB values + metadata (mirrors the consumer
/// side of noctilio_spectro_copy_tile).
struct TileFetch {
    let meta: TileMeta
    /// Exactly NoctilioTiles.valuesPerTile bytes.
    /// values[bin * 128 + frame], bin = 0 (DC) is row 0.
    let values: [UInt8]
}

/// One tile produced by the NATIVE ZOOM path (mirrors the
/// noctilio_tile_view_t the refine sink receives).
struct RefinedTile {
    /// The time index of the tile within the refined range.
    let tileX: Int
    /// The frequency index of the tile (the tile row).
    let tileY: Int
    /// The absolute input frame of the tile's first column.
    let t0Frame: Int
    /// The frames per column at this refinement's resolution.
    let hop: Int
    /// The number of valid bin rows in the tile.
    let binsUsed: Int
    /// The tile's values: 128 columns x 128 bin rows, bin-major.
    let values: [UInt8]
}

/// Aggregate producer statistics (mirrors noctilio_spectro_stats_t).
struct TileProviderStats {
    var tilesProduced: UInt32 = 0
    var tilesEvicted: UInt32 = 0
    var cacheCapacity: UInt32 = 0
    var cacheUsed: UInt32 = 0
    var framesConsumed: UInt64 = 0
    var realtimeLoad: Float = 0      // compute-seconds per audio-second, 0..1+
}

/// The consumer/producer seam the whole app renders against.
///
/// Implementation:
///   • NoctilioTileProvider — the REAL C tile engine, linked statically
///                            (the only provider).
protocol TileProvider: AnyObject {
    /// Short human-readable provider name (shown in the UI badge).
    var displayName: String { get }
    /// True when the underlying engine can actually produce tiles.
    var isAvailable: Bool { get }

    /// Input stream properties.
    var sampleRate: Int { get }
    /// Absolute number of input frames consumed so far (noctilio_spectro_position_frames).
    var positionFrames: Int { get }

    /// Value range (mirrors NOCTILIO_DB_FLOOR_DEFAULT / NOCTILIO_DB_CEIL_DEFAULT).
    var dbFloor: Float { get }
    var dbCeil: Float { get }

    /// Number of pyramid tiers.
    var numLevels: Int { get }

    /// Describe a configured tier (mirrors noctilio_spectro_level_info).
    func levelInfo(_ level: Int) -> (fftSize: Int, hop: Int, bins: Int)

    /// Choose the best pyramid level for a requested display resolution
    /// (mirrors noctilio_spectro_pick_level): the coarsest level that still
    /// has at least one value per pixel. Returns numLevels-1 if the request
    /// needs more detail than the pyramid holds.
    func pickLevel(pixelsW: Float, pixelsH: Float, spanSeconds: Float, fmaxHz: Float) -> Int

    /// Number of produced tiles along the time axis at a level (may grow).
    func tilesX(at level: Int) -> Int
    /// Number of tiles along the frequency axis at a level (fixed by bins).
    func tilesY(at level: Int) -> Int

    /// Copy a tile out of the cache (mirrors noctilio_spectro_copy_tile).
    /// Returns nil when the tile is unknown — consumers must treat nil as
    /// "not yet produced", never as silence.
    func tile(level: Int, tileX: Int, tileY: Int) -> TileFetch?

    /// Synchronous variant: computes the tile on the calling thread if it is
    /// not cached yet. Never call from the render hot path.
    func tileBlocking(level: Int, tileX: Int, tileY: Int) -> TileFetch?

    /// Demand-paging: ensure tiles in the given tile range exist, computing
    /// as needed. `completion` is invoked on the main queue once the range is
    /// ready (tiles may already have been present).
    func ensureTiles(level: Int, tileCols: ClosedRange<Int>, tileRows: ClosedRange<Int>,
                     completion: @escaping () -> Void)

    /// Producer side: feed interleaved stereo PCM in (mirrors
    /// noctilio_spectro_push). Frames must be contiguous with the previous call.
    func push(pcm: [Float], frameCount: Int)

    /// NATIVE ZOOM: re-analyse a time range at an arbitrary resolution
    /// (mirrors noctilio_spectro_refine).
    ///
    /// The pyramid has a fixed ladder of tiers. Past its finest tier the
    /// picture is a stretched copy of coarser data, so the refine path
    /// re-analyses the visible range at the resolution the display needs.
    ///
    /// BLOCKS the calling thread (the C contract): call it from a
    /// background queue. The tiles are delivered on that same thread.
    func refine(t0: Int, t1: Int, fftSize: Int, hop: Int,
                onTile: @escaping (RefinedTile) -> Void) -> Bool

    /// Producer/consumer statistics (mirrors noctilio_spectro_get_stats).
    func stats() -> TileProviderStats
}

// MARK: - Helpers shared by implementations

extension TileProvider {
    /// Value encoding from the header verbatim. Linear in dB; clamps at both ends (0/255).
    func encode(dB: Float) -> UInt8 {
        let t = (dB - dbFloor) / (dbCeil - dbFloor)
        let clamped = min(1.0, max(0.0, t))
        return UInt8((clamped * 255.0).rounded())
    }

    /// Inverse of encode() — also the header's formula.
    func decode(value: UInt8) -> Float {
        dbFloor + (Float(value) / 255.0) * (dbCeil - dbFloor)
    }

    /// Convert an absolute input frame into a (level, column) index.
    /// Returns nil when the frame predates the first column.
    func column(forFrame frame: Double, at level: Int) -> Int? {
        let info = levelInfo(level)
        let windowStart = frame - Double(info.fftSize) / 2.0
        guard windowStart >= 0 else { return nil }
        let c = Int(windowStart / Double(info.hop))
        let total = tilesX(at: level)
        guard c >= 0, c < total else { return nil }
        return c
    }

    /// Normalized frequency (0..1, 0 = DC, 1 = Nyquist) of a bin at a level.
    func normalizedFreq(ofBin bin: Int, at level: Int) -> Double {
        let bins = Double(levelInfo(level).bins)
        return Double(bin) / max(1.0, bins - 1.0)
    }
}