/**
 * @file spectro_internal.h
 * @brief Private state and cross-file declarations for the Noctilio
 *        spectral tile engine (src/spectro).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 *
 * Thread model (from include/noctilio/noctilio_tiles.h):
 *   - EXACTLY ONE producer thread calls noctilio_spectro_push().
 *   - Any number of consumer threads call noctilio_spectro_copy_tile().
 *   - The producer path never locks and never allocates.
 *
 * Seqlock protocol for the tile cache (see spectro_cache.c):
 *   Every cache slot carries a monotonically increasing `seq` counter which
 *   is EVEN when the slot holds a coherent published tile. The producer
 *   overwrites a slot in two phases: seq -> odd (invalidate), write the
 *   payload, seq -> even (publish). Because payload bytes are only ever
 *   written while seq is odd, a consumer that observes the same even seq
 *   value before and after copying has copied a coherent tile; a torn copy
 *   is detected by a seq mismatch and retried (bounded). `seq` is marked
 *   volatile (classic seqlock practice — identical to the Linux kernel
 *   seqlock) to stop the compiler from hoisting payload reads above the seq
 *   load on the consumer path.
 */

#ifndef NOCTILIO_SPECTRO_INTERNAL_H
#define NOCTILIO_SPECTRO_INTERNAL_H

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"
#include <stdatomic.h>
#include <stdint.h>

/* Reset sentinel written into evicted/invalidated cache slots: no valid
 * pyramid level is 0xFF, so consumers can never match it. */
#define NOCTILIO_SPECTRO_INVALID_LEVEL 0xFFu

#ifdef __cplusplus
extern "C" {
#endif

/* ── Shared small helpers ─────────────────────────────────────────────── */

/** Monotonic clock in nanoseconds (POSIX clock_gettime; portable fallback). */
uint64_t noc_mono_ns(void);

/** Monotonic per-slot ring buffer of mono F32 (used by push and refine). */
typedef struct {
  float *data;    /* ring_cap floats, circular */
  uint32_t cap;   /* ring capacity */
  uint32_t head;  /* index of the oldest valid sample */
  uint32_t count; /* valid samples currently retained */
  uint64_t base;  /* absolute input frame of data[head] */
} noc_ring_t;

void noc_ring_init(noc_ring_t *r, float *data, uint32_t cap);

/** Append one mono sample (at absolute frame base+count); drops oldest if full.
 */
void noc_ring_push(noc_ring_t *r, float v);

/** Sample at absolute frame @p abs (caller must ensure the sample is retained). */
float noc_ring_get(const noc_ring_t *r, uint64_t abs);

/* ── Per-pyramid-level streaming STFT state ───────────────────────────── */

typedef struct {
  uint16_t fft_size; /* power of two (32..8192) */
  uint16_t hop;      /* frames per column */
  uint16_t bins;     /* fft_size/2 + 1 */
  uint8_t ny;        /* tiles along the frequency axis */
  uint8_t pad;
  float ref_mag; /* 0 dB reference: N * window_mean / 2 */

  /* Audit P1: the old full-size (N-point) complex plan is gone. Every
   * level owns a packed real plan (rplan) plus its borrowed half plan,
   * which together do ~half the butterflies for the same unique bins. */
  noctilio_rfft_plan_t *rplan; /* packed real plan for fft_size (owns half) */
  noctilio_fft_plan_t *half;   /* borrowed from rplan: the M = N/2 plan */
  float *window;             /* fft_size floats, generated at init */
  float *fftbuf;             /* 2*fft_size + 2 floats: [0, N) is the packed
                              * half-transform scratch (N/2 complex), [N,
                              * 2N+2) is the N+2-float packed spectrum from
                              * the split pass. Grown by 2 floats vs the old
                              * 2N complex scratch. */

  noc_ring_t ring;   /* overlap/input tail carried across pushes */
  uint64_t next_col; /* next column index to produce */

  /* In-progress time tile (staged, published when 128 columns are in).
   * Every level owns its own staging region (ny * NOCTILIO_TILE_VALUES
   * bytes, one 128-column band per frequency-axis tile) because levels
   * run SEQUENTIALLY inside one push: a shared region would let the
   * finer tier (processed last) overwrite the partially-staged columns
   * of a coarser tier whenever a push boundary lands between them, and
   * the coarser tier would publish corrupted tiles. Per-level staging
   * makes each level's columns untouched by the others' passes — the
   * "each level keeps its own analysis buffer" discipline from the
   * header. Cost: sum over levels of ny(L)*16384 bytes, ~2x the finest
   * level's staging alone. */
  uint8_t *staging;
  uint32_t tile_cols; /* staged columns of the current tile */

  /* ── Waveform peak/RMS accumulators (audit P2) ──────────────────────
   *
   * The pyramid IS a multi-resolution waveform mip — it just never
   * recorded amplitude. These accumulators run over the SAME mono stream
   * the STFT reads (the (L+R)/2 mix fed to the ring), bucketed by the
   * same tile grid: open tile pk_open covers absolute mono frames
   * [pk_open*128*hop, (pk_open+1)*128*hop). A tile's envelope is
   * published to the peaks ring when its last frame lands, so only
   * COMPLETED tiles are queryable (the open tile reads NOT_FOUND, same
   * as an STFT tile not yet produced). Refine never touches these —
   * peaks describe the pushed stream only.
   *
   * Sums stay F32 per the library rule; the running sum of squares over
   * at most 128*hop frames keeps float rounding (~1e-7 relative) far
   * below the envelope's use. Non-finite pushed samples are SKIPPED
   * (never poison min/max/RMS — the tile encoder floors them to 0, here
   * the honest equivalent is to exclude them and not count them). */
  float pk_min;          /* open tile's running minimum */
  float pk_max;          /* open tile's running maximum */
  float pk_sumsq;        /* open tile's running sum of squares */
  uint32_t pk_count;     /* finite frames accumulated in the open tile */
  uint32_t pk_open;      /* tile_x currently accumulating */
  noctilio_peaks_t *peaks; /* completed-tile ring, peaks_cap entries */
  uint32_t peaks_cap;    /* fair share of the tile-cache bound (>= 2) */
  uint32_t peaks_done;   /* completed tiles (tile_x values [0, done)) */
} noctilio_spectro_level_t;

/* ── Tile cache slot ──────────────────────────────────────────────────── */

typedef struct {
  atomic_uint seq; /* seqlock; even = coherent published tile */
  uint8_t level;   /* pyramid level this tile belongs to */
  uint8_t pad1;
  uint16_t bins_used; /* valid rows (tail tile may be short) */
  uint32_t tile_x;    /* time index within the level */
  uint32_t tile_y;    /* frequency index within the level */
  uint8_t values[NOCTILIO_TILE_VALUES]; /* row-major, rows = bins */
} noctilio_tile_slot_t;

/* ── Engine state (single instance; the tiles API is a singleton) ─────── */

typedef struct {
  noctilio_spectro_config_t cfg; /* as initialised */
  bool inited;
  uint8_t num_levels;

  /* Pyramid */
  noctilio_spectro_level_t levels[NOCTILIO_MAX_LEVELS];

  /* Tile cache (spectro_cache.c owns eviction + lookup) */
  noctilio_tile_slot_t *slots; /* max_tiles slots, ring-assigned */
  uint32_t max_tiles;
  uint32_t slot_next; /* next slot to write (oldest first) */
  uint32_t tiles_produced;
  uint32_t tiles_evicted;

  /* Stream / stats (written only by the producer thread) */
  uint64_t position; /* absolute input frames consumed */
  uint64_t stat_ns;  /* accumulated time in spectro_push */

  /* PCM source for refine() */
  noctilio_pcm_source_fn pcm_source;
  void *pcm_user;
} noctilio_spectro_t;

/** Unique engine instance (defined in spectro.c). */
extern noctilio_spectro_t g_noctilio_spectro;

/* ── spectro_cache.c ──────────────────────────────────────────────────── */

/**
 * Publish one completed tile into the bounded cache.
 * Producer thread only; allocation-free; takes no locks.
 * Values are copied from @p src (NOCTILIO_TILE_VALUES bytes); the seqlock
 * seq bump is the release point.
 */
void noc_cache_publish(uint8_t level, uint32_t tile_x, uint32_t tile_y,
                       uint16_t bins_used, const uint8_t *src);

/**
 * Lock-free seqlock copy-out. Never returns a torn tile: on seq mismatch the
 * copy is retried a bounded number of times. NOCTILIO_ERR_NOT_FOUND if the
 * tile was evicted or never produced. Any thread may call this concurrently
 * with the producer.
 */
noctilio_err_t noc_cache_copy(uint8_t level, uint32_t tile_x, uint32_t tile_y,
                              uint8_t *out_values,
                              noctilio_tile_view_t *out_meta);

/** Invalidate every slot (reset). Producer thread only. */
void noc_cache_invalidate_all(void);

/* ── spectro_column.c: ONE shared STFT column kernel (audit D2) ────── */

/**
 * 0 dB reference for a window: N * window_mean / 2, i.e. the bin magnitude
 * a full-scale cosine produces through it. Computed once at plan time
 * from the RAW generated taps; the post-FFT magnitude is divided by it
 * in noc_encode_mag. Both the push and refine paths use this, so the
 * normalisation arithmetic is identical by construction.
 */
float noc_stft_ref_mag(const float *window, uint32_t n);

/**
 * Magnitude -> dB -> u8 tile value. THE quantiser: both paths call this,
 * so a given magnitude always encodes to the same byte. NaN/Inf/<=0
 * magnitudes floor to 0 deterministically (audit I11).
 */
uint8_t noc_encode_mag(float mag, float ref_mag, float db_floor,
                       float db_ceil);

/**
 * Zero the invalid tail rows of the last frequency tile (rows beyond
 * bins are never written by any column). Idempotent: call once per time
 * tile, when its column 0 is staged.
 */
void noc_zero_tail_rows(uint8_t *staging, uint32_t ny, uint16_t bins);

/**
 * Produce ONE STFT column: window+pack the ring window
 * [start, start+fft_size) into the packed half-transform scratch, run the
 * half-size forward FFT, split out the N/2+1 packed spectrum, encode
 * magnitudes into staging column @p col (tile layout:
 * bin * NOCTILIO_TILE_FRAMES + frame). fftbuf holds 2*fft_size+2 floats:
 * [0, fft_size) is the N/2-complex work area, [fft_size, 2*fft_size+2) is
 * the N+2-float packed spectrum. Callers own the PCM source, the loop,
 * and the tile sink; the arithmetic between is shared, so push and refine
 * cannot diverge.
 */
void noc_stft_column(const noc_ring_t *ring, uint64_t start,
                     const float *window, float *fftbuf,
                     noctilio_rfft_plan_t *rplan, noctilio_fft_plan_t *half,
                     uint16_t fft_size, uint16_t bins, float ref_mag,
                     float db_floor, float db_ceil, uint8_t *staging,
                     uint32_t col);

/* ── spectro_refine.c ─────────────────────────────────────────────────── */

/** Install the PCM source used by refine (NULL disables). */
void noc_refine_set_source(noctilio_pcm_source_fn fn, void *user);

noctilio_err_t noc_refine_run(uint64_t t0_frame, uint64_t t1_frame,
                              uint16_t fft_size, uint16_t hop,
                              noctilio_tile_sink_fn sink, void *user);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_SPECTRO_INTERNAL_H */
