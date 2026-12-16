/**
 * @file noctilio_tiles.h
 * @brief Noctilio spectral tile engine — real-time FFT, native zoom, vector tiles.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 * Written from scratch. No third-party dependencies (no CMSIS-DSP, no vDSP).
 *
 * ────────────────────────────────────────────────────────────────────────
 * STRATEGY LIVES IN THE ADR — read docs/NOCTILIO_ARCHITECTURE.md
 * ────────────────────────────────────────────────────────────────────────
 *
 * This header states the API contract and nothing else. Why the zoom is a
 * HYBRID (a real multi-resolution pyramid for the overview, on-demand re-FFT
 * from PCM for detail finer than the pyramid's finest level), why every tier
 * is a real STFT instead of an averaged mip, the 4/3 cost model, why the cache
 * is windowed and bounded, and why the payload is a u8 VALUE rather than a
 * rendered pixel — all of that is argued once, with measurements, in
 * docs/NOCTILIO_ARCHITECTURE.md. Do not restate it here: the last copy of that
 * essay in this header had already drifted from the ADR.
 *
 * ── Thread safety (contract, not rationale) ─────────────────────────────
 *
 * Exactly ONE producer thread may call noctilio_spectro_push. Any number of
 * consumer threads may read published tiles; they are immutable once
 * published. `noctilio_spectro_copy_tile` never returns a torn tile and never
 * blocks the producer. No lock is taken on the producer path, and the producer
 * path does not allocate: it stays bounded for real-time use.
 *
 * ── Tile memory layout ──────────────────────────────────────────────────
 *
 * A tile is a rectangular block of the time-frequency plane:
 *
 *     values[bin * NOCTILIO_TILE_FRAMES + frame]
 *
 * i.e. row-major, one row per FREQUENCY BIN, row length NOCTILIO_TILE_FRAMES,
 * row stride NOCTILIO_TILE_FRAMES bytes. Written directly into a GPU texture
 * region with x = frame (time), y = bin (frequency), no transpose needed.
 *
 * Value encoding: 0 = at or below db_floor (silence), 255 = at or above
 * db_ceil (full scale). Linear in dB:
 *
 *     dB    = db_floor + (value / 255) * (db_ceil - db_floor)
 *     value = (dB - db_floor) / (db_ceil - db_floor) * 255
 *
 * dB is perceptual, so an 8-bit quantisation is visually indistinguishable
 * from f32 while costing a quarter of the memory.
 */

#ifndef NOCTILIO_TILES_H
#define NOCTILIO_TILES_H

#include "noctilio/noctilio_types.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Tile geometry ────────────────────────────────────────────────────── */

/** Frequency bins per tile (rows). 128 rows covers a useful display height. */
#define NOCTILIO_TILE_BINS      128u

/** Time frames per tile (columns). 128 columns keeps tiles square (128x128). */
#define NOCTILIO_TILE_FRAMES    128u

/** Total u8 values in one tile. */
#define NOCTILIO_TILE_VALUES    (NOCTILIO_TILE_BINS * NOCTILIO_TILE_FRAMES)

/** Default value range. 100 dB of range fits comfortably in 8 bits (~0.39 dB/step). */
#define NOCTILIO_DB_FLOOR_DEFAULT   (-100.0f)
#define NOCTILIO_DB_CEIL_DEFAULT    (0.0f)

/** Maximum pyramid tiers. At 2^K scaling this spans a 64x zoom range. */
#define NOCTILIO_MAX_LEVELS     8u

/* ── Configuration ────────────────────────────────────────────────────── */

/**
 * One tier of the pyramid.
 *
 * Level 0 is the COARSEST (fastest overview, smallest transform).
 * Level num_levels-1 is the FINEST precomputed tier.
 * Zooming in past the finest tier triggers on-demand re-FFT (see refine).
 */
typedef struct {
    uint16_t fft_size;      /* power of two: 256, 512, 1024, ... */
    uint16_t hop;           /* frames advanced between columns */
    uint16_t bins;          /* fft_size/2 + 1 */
    uint16_t pad;           /* keep struct 8-aligned */
} noctilio_spec_level_t;

typedef struct {
    uint32_t sample_rate;       /* 48000 base, up to 192000 pro */
    uint16_t base_fft_size;     /* level 0 FFT size, e.g. 256 */
    uint16_t base_hop;          /* level 0 hop, e.g. 4096 */
    uint8_t  num_levels;        /* tiers to build; each doubles fft, halves hop */
    noctilio_window_type_t window; /* HANN recommended */
    uint16_t pad;
    float    db_floor;          /* normally NOCTILIO_DB_FLOOR_DEFAULT */
    float    db_ceil;           /* normally NOCTILIO_DB_CEIL_DEFAULT */
    uint32_t max_tiles;         /* derived/internal: explicit tile-slot bound.
                                   0 = derive from max_history_s (the documented
                                   cache bound). Kept as a field; do not remove. */
    uint32_t max_history_s;     /* how many seconds of tiles to retain (desktop: large).
                                   This is the documented cache bound. */
    uint32_t sram_budget_bytes; /* optional SRAM budget for the whole engine
                                   footprint (cache + staging + per-level
                                   buffers + FFT plans). 0 = no budget
                                   enforced. When non-zero,
                                   noctilio_spectro_init returns
                                   NOCTILIO_ERR_NOMEM without allocating if
                                   noctilio_spectro_footprint(cfg) exceeds it.
                                   Use the footprint query to see the
                                   breakdown and find what overflowed. */
} noctilio_spectro_config_t;

/* ── Memory footprint (device budget gate) ──────────────────────────── */

/**
 * Computed SRAM footprint of a spectro config, in bytes. Every figure is
 * a REQUESTED allocation size (what the engine passes to calloc/malloc),
 * not what the allocator rounds it up to — expect a few dozen bytes per
 * allocation block of allocator overhead on top, negligible next to the
 * tile memory (tens to hundreds of KiB).
 *
 * Contract:
 *   - total_bytes == cache_bytes + staging_bytes + window_bytes +
 *     fftbuf_bytes + ring_bytes + peaks_bytes + plan_bytes (exact).
 *   - Usable WITHOUT initialising the engine: it is a pure function of
 *     @p cfg (same validation as init; NOCTILIO_ERR_PARAM on bad config).
 *   - init enforces cfg->sram_budget_bytes (when non-zero) against
 *     total_bytes and fails with NOCTILIO_ERR_NOMEM before allocating.
 *     Call this query to see which part overflowed.
 *   - The producer path is unaffected: push still never allocates.
 */
typedef struct {
    uint32_t max_tiles_resolved;  /* cache slots (derived if cfg 0) */
    uint64_t cache_bytes;         /* slots: max_tiles * slot bytes */
    uint64_t staging_bytes;       /* sum over tiers of ny * 16 KB */
    uint64_t window_bytes;        /* sum of fft_size floats per tier */
    uint64_t fftbuf_bytes;        /* sum of (2*fft+2) floats per tier */
    uint64_t ring_bytes;          /* sum of (fft+hop) floats per tier */
    uint64_t peaks_bytes;         /* per-tier peak-envelope rings */
    uint64_t plan_bytes;          /* FFT plan structs + twiddle tables */
    uint64_t total_bytes;         /* exact sum of the seven parts above */
} noctilio_spectro_footprint_t;

/**
 * Compute the footprint of @p cfg without touching engine state.
 * @return NOCTILIO_OK and fills @p out, or NOCTILIO_ERR_PARAM for a bad
 *         config (same validation as init) or NULL argument.
 */
noctilio_err_t noctilio_spectro_footprint(const noctilio_spectro_config_t *cfg,
                                          noctilio_spectro_footprint_t *out);

/* ── Published tile view (consumer side, read-only) ───────────────────── */

typedef struct {
    uint8_t        level;       /* pyramid tier this tile belongs to */
    uint8_t        reserved;
    uint16_t       bins_used;   /* rows actually valid (tail tile may be short) */
    uint32_t       tile_x;      /* time index within the level */
    uint32_t       tile_y;      /* frequency index within the level */
    uint64_t       t0_frame;    /* absolute input frame of column 0 */
    uint32_t       hop;         /* frames per column at this level */
    uint32_t       generation;  /* increments every time this slot is written */
    const uint8_t *values;      /* NOCTILIO_TILE_VALUES bytes, see layout above */
} noctilio_tile_view_t;

/* ── PCM source (host-provided, used for refinement beyond the pyramid) ── */

/**
 * Fetch up to @p frames of interleaved stereo F32 starting at absolute
 * @p start_frame. Returns the number of frames actually written (0 if
 * unavailable). Must be safe to call from the producer thread.
 *
 * Desktop: read from the decoded-in-RAM history.
 * Device : seek + decode from file. Expect this to be slow; the engine
 *          treats refinement as a background-able operation.
 */
typedef uint32_t (*noctilio_pcm_source_fn)(void *user,
                                           uint64_t start_frame,
                                           uint32_t frames,
                                           noctilio_stereo_f32_t *dst);

/* ── Lifecycle ────────────────────────────────────────────────────────── */

/**
 * Initialise the tile engine. Allocates the tile cache and the per-level FFT
 * plans. Allocation happens HERE and nowhere else — the push path is
 * allocation-free.
 */
noctilio_err_t noctilio_spectro_init(const noctilio_spectro_config_t *cfg);

/** Tear down, free every allocation. Safe to call when not initialised. */
void noctilio_spectro_shutdown(void);

bool noctilio_spectro_is_initialised(void);

/** Drop all tile data and reset stream position to frame 0 (keeps configs). */
void noctilio_spectro_reset(void);

/* ── Producer path (realtime; one thread; allocation-free) ────────────── */

/**
 * Feed PCM into the engine. Runs one STFT pass PER LEVEL over the new frames
 * and publishes completed tiles.
 *
 * Caller contract: frames must be contiguous with the previous call (the
 * engine tracks the absolute stream position). The engine retains an internal
 * per-level overlap tail, so you may push any frame count — it does not need
 * to be a multiple of hop.
 *
 * Real-time safe: no allocation, no locks, bounded work per frame. The cost
 * of one call is proportional to frames * num_levels.
 *
 * @return NOCTILIO_OK, or NOCTILIO_ERR_STATE if not initialised.
 */
noctilio_err_t noctilio_spectro_push(const noctilio_stereo_f32_t *pcm,
                                     uint32_t frames);

/** Absolute number of input frames consumed so far. */
uint64_t noctilio_spectro_position_frames(void);

/* ── Level queries ────────────────────────────────────────────────────── */

/** Describe a configured tier. Returns NOCTILIO_ERR_PARAM if out of range. */
noctilio_err_t noctilio_spectro_level_info(uint8_t level,
                                           noctilio_spec_level_t *out);

/** Number of tiles along the time axis at @p level so far (may grow). */
uint32_t noctilio_spectro_tiles_x(uint8_t level);

/** Number of tiles along the frequency axis at @p level (fixed by bins). */
uint32_t noctilio_spectro_tiles_y(uint8_t level);

/* ── Waveform peak envelope (audit P2) ────────────────────────────────── */

/**
 * Peak envelope of one time tile at @p level: min / max / RMS of the mono
 * mix ((L+R)/2) over the tile's frames.
 */
typedef struct {
    float min;  /* smallest mono sample in the tile */
    float max;  /* largest mono sample in the tile */
    float rms;  /* sqrt(mean(x^2)) over the tile's frames */
} noctilio_peaks_t;

/**
 * Read a completed tile's peak envelope.
 *
 * WHAT IT RETURNS: min, max, and RMS of the exact mono samples the
 * producer was fed for absolute frames
 * [tile_x*128*hop, (tile_x+1)*128*hop) at this level's hop — the same
 * stream the STFT reads, bucketed by the same tile grid, so the envelope
 * lines up sample-exactly with the STFT tile of the same (level, tile_x)
 * (same t0_frame). Non-finite pushed samples are excluded, never counted.
 *
 * TIME ALIGNMENT: only COMPLETED tiles are readable. The tile whose
 * frames are still arriving (the open tile) returns NOCTILIO_ERR_NOT_FOUND,
 * exactly like an STFT tile not yet produced — never silence, never a
 * partial value. Likewise NOT_FOUND once the tile has fallen out of the
 * bounded per-level peaks history (a fair share of the tile-cache bound,
 * at least 2 entries), or when the engine was just initialised/reset and
 * nothing has completed yet.
 *
 * @return NOCTILIO_OK, NOCTILIO_ERR_STATE if not initialised,
 *         NOCTILIO_ERR_PARAM for a bad level or NULL @p out,
 *         NOCTILIO_ERR_NOT_FOUND if the tile is not (or no longer)
 *         available. The copy is a plain 12-byte read, so it is
 *         memory-safe concurrently with push; a read racing a
 *         tile-finalize may mix fields from adjacent completed tiles
 *         (each field stays a real measured value, never silence) — a
 *         per-frame polling consumer self-heals on the next read.
 */
noctilio_err_t noctilio_spectro_peaks(uint8_t level,
                                      uint32_t tile_x,
                                      noctilio_peaks_t *out);

/* ── Consumer path (any thread; lock-free copy-out) ───────────────────── */

/**
 * Copy a tile's values out of the cache.
 *
 * @param out_values  caller buffer of at least NOCTILIO_TILE_VALUES bytes.
 * @param out_meta    metadata for the copied tile (values pointer is left
 *                    pointing at the caller's buffer, not the internal cache).
 *
 * Returns NOCTILIO_ERR_NOT_FOUND if that tile has been evicted from the
 * bounded cache, or has not been produced yet. Consumers must treat
 * NOT_FOUND as "unknown", never as silence.
 *
 * Safe to call concurrently with noctilio_spectro_push. Internally a seqlock:
 * it copies, checks the slot generation, and retries a bounded number of
 * times, so it never returns a torn tile.
 */
noctilio_err_t noctilio_spectro_copy_tile(uint8_t level,
                                          uint32_t tile_x,
                                          uint32_t tile_y,
                                          uint8_t *out_values,
                                          noctilio_tile_view_t *out_meta);

/**
 * Choose the best pyramid level for a requested display resolution.
 *
 * Given the pixel height and width of the target viewport and the time span
 * and frequency span it covers, returns the level whose bin-to-pixel and
 * column-to-pixel ratios are closest to 1:1 without undersampling (i.e. the
 * coarsest level that still has at least one value per pixel).
 *
 * This is the function the renderer calls on every zoom change. Returning a
 * level whose resolution matches the pixel grid is what keeps zoom crisp:
 * you never magnify interpolated data that does not exist.
 *
 * @return level index, or num_levels-1 if the request needs more detail than
 *         the pyramid holds (the caller should then use refine_*).
 */
uint8_t noctilio_spectro_pick_level(float pixels_w, float pixels_h,
                                    float span_s, float fmax_hz);

/* ── On-demand refinement (zoom past the finest pyramid level) ─────────── */

/**
 * Sink called with each refined tile as it is produced, on the CALLING thread.
 * @param values  NOCTILIO_TILE_VALUES u8 values, valid only for the call.
 * @param meta    tile metadata (generation unused here).
 * @return false to abort refinement early.
 */
typedef bool (*noctilio_tile_sink_fn)(void *user,
                                      const uint8_t *values,
                                      const noctilio_tile_view_t *meta);

/**
 * Re-analyse an arbitrary time range at an arbitrary resolution, on demand.
 *
 * This is the "native zoom / re-processing in tiles" path: when the user
 * zooms in past the finest pyramid tier, call this with the requested
 * fft_size/hop and the visible time range. The engine pulls PCM through the
 * registered noctilio_pcm_source_fn, STFTs it, and streams tiles to @p sink.
 *
 * Blocks the calling thread. It is the caller's job to invoke it off the
 * render thread (or to chunk the range) if a stall would be visible. Tiles
 * produced here are streamed to the sink and do NOT enter the pyramid cache.
 *
 * @param fft_size   desired transform size (power of two)
 * @param hop        desired hop; smaller = more time detail
 * @param t0_frame   first input frame of the range
 * @param t1_frame   one past the last input frame
 */
noctilio_err_t noctilio_spectro_refine(uint64_t t0_frame,
                                       uint64_t t1_frame,
                                       uint16_t fft_size,
                                       uint16_t hop,
                                       noctilio_tile_sink_fn sink,
                                       void *user);

/** Install the PCM source used by refine. Pass NULL to disable refinement. */
void noctilio_spectro_set_pcm_source(noctilio_pcm_source_fn fn, void *user);

/* ── Introspection (for the host's stats overlay / tests) ─────────────── */

typedef struct {
    uint32_t tiles_produced;        /* total tiles published since reset */
    uint32_t tiles_evicted;         /* tiles dropped due to the cache bound */
    uint32_t cache_capacity;        /* total tile slots */
    uint32_t cache_used;            /* slots currently holding data */
    uint64_t frames_consumed;       /* input frames pushed */
    uint64_t samples_clock_ns;      /* time spent in spectro_push */
    float    realtime_load;         /* samples_clock_ns per second of audio, 0..1+ */
} noctilio_spectro_stats_t;

noctilio_err_t noctilio_spectro_get_stats(noctilio_spectro_stats_t *out);

/** Human-readable name of the configured window, for diagnostics. */
const char *noctilio_spectro_window_name(void);

/* ── Configuration validation (cross-target contract) ───────────────────
 *
 * init/footprint refuse an invalid config with NOCTILIO_ERR_PARAM (their
 * historic contract). A consumer that needs to NAME the refusal calls the
 * validators below: they return the same ERR_PARAM but fill `refusal` with
 * a stable enum, and noctilio_spectro_refusal_name() renders it as text.
 * The engine is the only place that defines which rates, windows, band
 * maps and dt estimates are legal; hosts must not guess.
 */
typedef enum {
    NOCTILIO_SPECTRO_REFUSAL_OK = 0,
    NOCTILIO_SPECTRO_REFUSAL_NULL,     /* NULL config or diagnostics */
    NOCTILIO_SPECTRO_REFUSAL_RATE,     /* rate outside [8000, 192000] Hz */
    NOCTILIO_SPECTRO_REFUSAL_FFT,      /* fft not a power of two in [32,8192] */
    NOCTILIO_SPECTRO_REFUSAL_LEVELS,   /* level count / finest transform */
    NOCTILIO_SPECTRO_REFUSAL_HOP,      /* hop zero or vanishes at a level */
    NOCTILIO_SPECTRO_REFUSAL_WINDOW,   /* window outside the enum domain */
    NOCTILIO_SPECTRO_REFUSAL_DB,       /* dB floor >= ceiling, non-finite */
    NOCTILIO_SPECTRO_REFUSAL_NYQUIST,  /* bin map finer than 1 Hz (fft > rate) */
    NOCTILIO_SPECTRO_REFUSAL_DT,       /* hop/rate <= 0, > 1 s or non-finite */
    NOCTILIO_SPECTRO_REFUSAL_BANDS,    /* band count outside 1..bins */
    NOCTILIO_SPECTRO_REFUSAL_TILES     /* neither max_tiles nor history bound */
} noctilio_spectro_refusal_t;

typedef struct {
    noctilio_spectro_refusal_t refusal; /* named reason (OK on success) */
    float   bin_hz;      /* finest level: sample_rate / fft_size */
    float   nyquist_hz;  /* sample_rate / 2 */
    float   dt_s;        /* finest level: hop / sample_rate */
    uint32_t bins;       /* finest level: fft_size/2 + 1 */
    uint8_t  level;      /* level passed to validate_band_map, else 0 */
} noctilio_spectro_diagnostics_t;

/** Validate a spectro config and report named derived geometry. */
noctilio_err_t noctilio_spectro_validate_config(
    const noctilio_spectro_config_t *cfg,
    noctilio_spectro_diagnostics_t *out);

/** Validate a consumer band request: fmax must be within Nyquist and the
 *  band count within 1..bins of the requested level. */
noctilio_err_t noctilio_spectro_validate_band_map(
    const noctilio_spectro_config_t *cfg,
    uint8_t level, uint32_t band_count, float fmax_hz,
    noctilio_spectro_diagnostics_t *out);

/** Stable lowercase name of a refusal, e.g. "nyquist". Never NULL. */
const char *noctilio_spectro_refusal_name(noctilio_spectro_refusal_t refusal);

/* ── Engine-owned colour mapping ────────────────────────────────────────
 *
 * A u8 tile value is NOT a colour. Colour belongs to the engine so web,
 * Swift and firmware cannot restate dB stops or a LUT. Both ramps below
 * are the exact 256-entry RGBA8 ramps formerly built in the Swift app's
 * Colormap: six/seven float stops, linear per channel, rounded to the
 * nearest byte (ties away from zero), alpha 255. The vectors in
 * tests/fixtures/spectro-golden/ pin the resulting bytes.
 */
#define NOCTILIO_SPECTRO_LUT_SIZE 256u

typedef enum {
    NOCTILIO_SPECTRO_RAMP_VIRIDIS = 0,
    NOCTILIO_SPECTRO_RAMP_INFERNO = 1,
} noctilio_spectro_ramp_t;

/** Fill out_rgba with NOCTILIO_SPECTRO_LUT_SIZE*4 bytes (R,G,B,A). */
noctilio_err_t noctilio_spectro_rgba_lut(noctilio_spectro_ramp_t ramp,
                                         uint8_t *out_rgba);

/** Map `count` u8 tile values to `count*4` RGBA bytes. No allocation,
 *  no float at the I/O boundary: input and output are both u8. */
noctilio_err_t noctilio_spectro_tile_rgba(const uint8_t *values,
                                          uint8_t *out_rgba,
                                          uint32_t count,
                                          noctilio_spectro_ramp_t ramp);

/** Stable lowercase name of a ramp, e.g. "viridis". Never NULL. */
const char *noctilio_spectro_ramp_name(noctilio_spectro_ramp_t ramp);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_TILES_H */
