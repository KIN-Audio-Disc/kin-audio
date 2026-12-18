/**
 * @file noctilio_vq.h
 * @brief Noctilio variable-Q, octave-banded STFT + shared meter primitives.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 * Written from scratch. No CMSIS-DSP, no FFTW, no pthreads, no DOM.
 *
 * ─────────────────────────────────────────────────────────────────────────
 * WHAT THIS IS (and what it is not)
 * ─────────────────────────────────────────────────────────────────────────
 * A PROTOTYPE analysis core beside — not instead of — noctilio_spectro_*.
 * Nothing here changes the tile pyramid, its ABI, its goldens or its cache.
 * A consumer may use either engine; this one answers a different question:
 * give me a fixed `bands x columns` u8 image of a stream where each band is
 * logarithmically spaced and each octave is analysed by its own multirate
 * STFT (a longer window down low, a shorter one up high).
 *
 * ─────────────────────────────────────────────────────────────────────────
 * ABI CONTRACT (read before calling)
 * ─────────────────────────────────────────────────────────────────────────
 * 1. Geometry comes from the PLAN, never from a consumer constant. The plan
 *    is derived from the config by a pure function, exposed through
 *    noctilio_vq_footprint() / noctilio_vq_plan_of() and the getters below.
 *    `values` is ALWAYS `band_count * columns` bytes, band-major:
 *
 *        values[band * columns + column]
 *
 *    Row stride = columns bytes. Column stride = 1 byte. Query both with
 *    noctilio_vq_band_count() / noctilio_vq_columns(). No consumer hard-codes
 *    a size, a stride or a level count.
 * 2. Encoding is the engine's existing -100..0 dBFS u8 convention: value 0
 *    is at or below -100 dBFS, 255 is at or above 0 dBFS, linear in dB in
 *    between. Exactly the same scale noctilio_spectro_* publishes.
 * 3. Lifecycle: init allocates ONCE (control path); push, finish, the
 *    getters, the band copy and the meter are allocation-free and reusable
 *    from wasm and firmware. close() frees everything. There is no clock,
 *    no RNG, no thread, no lock and no file I/O in this core.
 * 4. Determinism: identical config + identical samples produce identical
 *    bytes on every target. The build's -ffp-contract=off applies.
 * 5. One producer thread may push. The returned band view is valid until
 *    the next push/finish/reset/close on that context.
 * 6. Every fallible call returns a `noctilio_err_t` from noctilio_types.h.
 *    The refusal names below make a bad config diagnosable without guessing
 *    which field was rejected.
 *
 * `ctx == NULL` on a getter or push means "the most recently initialised
 * live context" (a singleton convenience for wasm); explicit contexts are
 * preferred and always win. A getter with no live context returns 0 and
 * noctilio_vq_copy_band() returns NOCTILIO_ERR_STATE.
 */

#ifndef NOCTILIO_VQ_H
#define NOCTILIO_VQ_H

#include "noctilio/noctilio_types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Fixed bounds of the derived plan. All are part of the ABI. */
#define NOCTILIO_VQ_MAX_LEVELS   8u
#define NOCTILIO_VQ_MAX_BANDS    1024u
#define NOCTILIO_VQ_MAX_COLUMNS  4096u
#define NOCTILIO_VQ_MIN_FFT      32u
#define NOCTILIO_VQ_MAX_FFT      8192u

/** dB endpoints of the u8 output (the engine-wide spectro convention). */
#define NOCTILIO_VQ_DB_FLOOR (-100.0f)
#define NOCTILIO_VQ_DB_CEIL  (0.0f)

/* ── Bounded device profile (240x240 panel) ──────────────────────────
 * The panel is 240x240, but a full 240-band x 240-column image at a sane
 * q=1 costs 97,428 B on its own (measured; see docs/VQ_BENCH.md), so the
 * admitted device profile is 128x128 at 22.05 kHz and is scaled to the
 * panel by the consumer. These are the hard ceilings and the exact budget.
 */
#define NOCTILIO_VQ_DEVICE_SR_MAX          22050u
#define NOCTILIO_VQ_DEVICE_BANDS_MAX       128u
#define NOCTILIO_VQ_DEVICE_COLUMNS_MAX     128u
#define NOCTILIO_VQ_DEVICE_MIN_HZ          40.0f
#define NOCTILIO_VQ_DEVICE_Q               1.0f
/** 60 KiB: measured profile footprint 55,652 B + ~5.8 KiB of allocator
 *  slack, and still below the task's 64 KiB ceiling. */
#define NOCTILIO_VQ_DEVICE_SRAM_BUDGET     (60u * 1024u)

/* ── Configuration ────────────────────────────────────────────────────── */

/**
 * Everything the plan needs. Band centres are log-spaced from min_hz to
 * max_hz. `q` is window cycles per lowest band: the lowest octave's FFT
 * length is next_pow2(q * sample_rate / min_hz), clamped to 32..8192; every
 * higher octave halves it. The hop is fft/4 (a power of two).
 */
typedef struct {
    uint32_t sample_rate;  /* 8000 .. 192000 Hz */
    uint16_t bands;        /* 1 .. NOCTILIO_VQ_MAX_BANDS */
    uint16_t columns;      /* 1 .. NOCTILIO_VQ_MAX_COLUMNS */
    float min_hz;          /* > 0, < max_hz, below Nyquist */
    float max_hz;          /* <= sample_rate / 2 */
    float q;               /* finite, > 0; typical 1 .. 8 */
    uint64_t sram_budget_bytes; /* 0 = no budget; otherwise init and the two
                                 * pure queries refuse with NOCTILIO_ERR_PARAM
                                 * + NOCTILIO_VQ_REFUSAL_SRAM when the exact
                                 * footprint exceeds it. Zero keeps the
                                 * original happy-path defaults valid. */
} noctilio_vq_config_t;

/**
 * The derived, queryable geometry. This is the ONLY source of sizes and
 * strides a consumer may use. `scale[level]` is the largest number of level
 * bins folded into one display band at that level (>= 1).
 */
typedef struct {
    uint8_t  levels;
    uint16_t bands;
    uint16_t columns;
    uint16_t fft[NOCTILIO_VQ_MAX_LEVELS];
    uint16_t hop[NOCTILIO_VQ_MAX_LEVELS];
    uint16_t bins[NOCTILIO_VQ_MAX_LEVELS];
    uint16_t scale[NOCTILIO_VQ_MAX_LEVELS];
} noctilio_vq_plan_t;

/**
 * Exact SRAM cost of a config, in bytes. Every number is a REQUESTED size,
 * not an allocator rounding. Pure: callable without init.
 *
 * `total_bytes` is the exact sum of context_bytes + band_map_bytes +
 * values_bytes + per_level_bytes (window + ring + work + spectrum + mags).
 */
typedef struct {
    uint64_t context_bytes;
    uint64_t band_map_bytes;
    uint64_t values_bytes;
    uint64_t per_level_bytes;
    uint64_t total_bytes;
    uint32_t levels;
    uint32_t max_fft;
} noctilio_vq_footprint_t;

/**
 * Build the bounded device profile. Requested sample_rate is clamped into
 * [8000, NOCTILIO_VQ_DEVICE_SR_MAX]; bands/columns are clamped into
 * [1, 128]. min_hz=40, max_hz=Nyquist, q=1, and sram_budget_bytes is the
 * 60 KiB device ceiling, so a larger request can NEVER exceed the budget.
 * Pure: no allocation, no state; the result is ready for footprint/init.
 */
noctilio_vq_config_t noc_vq_device_config(uint32_t sample_rate,
                                          uint16_t bands, uint16_t columns);

/** Named, deterministic reasons a config or call was refused. */
typedef enum {
    NOCTILIO_VQ_REFUSAL_OK = 0,
    NOCTILIO_VQ_REFUSAL_NULL,      /* NULL config or out pointer */
    NOCTILIO_VQ_REFUSAL_RATE,      /* sample_rate outside 8000..192000 */
    NOCTILIO_VQ_REFUSAL_BANDS,     /* bands outside 1..1024 */
    NOCTILIO_VQ_REFUSAL_COLUMNS,   /* columns outside 1..4096 */
    NOCTILIO_VQ_REFUSAL_FREQS,     /* min/max Hz bad, not ordered, past Nyquist */
    NOCTILIO_VQ_REFUSAL_Q,         /* q non-finite or <= 0 */
    NOCTILIO_VQ_REFUSAL_LEVELS,    /* derived level geometry collapsed */
    NOCTILIO_VQ_REFUSAL_STATE,     /* no live context / wrong lifecycle state */
    NOCTILIO_VQ_REFUSAL_NOT_FOUND, /* band out of range */
    NOCTILIO_VQ_REFUSAL_SRAM,      /* footprint > sram_budget_bytes (0 = off) */
} noctilio_vq_refusal_t;

typedef struct {
    noctilio_vq_refusal_t refusal;  /* OK on success */
    uint32_t levels;
    uint16_t fft;       /* lowest-octave (largest) transform */
    uint16_t hop;
    float bin_hz;       /* of the lowest-octave transform */
    float band_hz;      /* log spacing at min_hz */
} noctilio_vq_diagnostics_t;

/** Stable lowercase name of a refusal, e.g. "freqs". Never NULL. */
const char *noctilio_vq_refusal_name(noctilio_vq_refusal_t refusal);

/** Validate a config and report derived geometry. Returns NOCTILIO_ERR_PARAM
 *  with `out->refusal` set for an invalid config; NOCTILIO_OK on success. */
noctilio_err_t noctilio_vq_validate(const noctilio_vq_config_t *cfg,
                                    noctilio_vq_diagnostics_t *out);

/** Pure footprint query (same validation as init, including the SRAM
 *  budget refusal). Never allocates; usable before init. */
noctilio_err_t noctilio_vq_footprint(const noctilio_vq_config_t *cfg,
                                     noctilio_vq_footprint_t *out);

/** Pure plan query (same validation as init). */
noctilio_err_t noctilio_vq_plan_of(const noctilio_vq_config_t *cfg,
                                   noctilio_vq_plan_t *out);

/* ── Lifecycle ────────────────────────────────────────────────────────── */

typedef struct noctilio_vq noctilio_vq_t;

/** Allocate and initialise a context. Allocates here and NOWHERE else.
 *  Refuses before allocating when cfg->sram_budget_bytes is non-zero and the
 *  footprint exceeds it (NOCTILIO_ERR_PARAM / REFUSAL_SRAM, *out stays NULL).
 *  Sets the singleton fallback used when a caller passes NULL as ctx. */
noctilio_err_t noctilio_vq_init(const noctilio_vq_config_t *cfg,
                                noctilio_vq_t **out);

/** Free every allocation. NULL-safe; clears the singleton if it was ctx. */
void noctilio_vq_close(noctilio_vq_t *ctx);

/** Zero all bands, stream position and meter state; keep allocations. */
void noctilio_vq_reset(noctilio_vq_t *ctx);

/* ── Producer path (allocation-free) ──────────────────────────────────── */

/** Feed interleaved stereo S16 (scaled by 1/32768 at the I/O boundary). */
noctilio_err_t noctilio_vq_push_s16(noctilio_vq_t *ctx,
                                    const noctilio_stereo_s16_t *pcm,
                                    uint32_t frames);

/** Feed interleaved stereo F32. Any frame count works, including 0. */
noctilio_err_t noctilio_vq_push_f32(noctilio_vq_t *ctx,
                                    const noctilio_stereo_f32_t *pcm,
                                    uint32_t frames);

/** Zero-pad to the exact frame count that fills every configured column, so
 *  a short stream still yields a complete, deterministic image. Idempotent. */
noctilio_err_t noctilio_vq_finish(noctilio_vq_t *ctx);

/** Absolute mono frames accepted by push (does not include finish padding). */
uint64_t noctilio_vq_position(const noctilio_vq_t *ctx);

/* ── Plan getters (NULL ctx = singleton) ──────────────────────────────── */

uint8_t  noctilio_vq_levels(const noctilio_vq_t *ctx);
uint16_t noctilio_vq_fft(const noctilio_vq_t *ctx, uint8_t level);
uint16_t noctilio_vq_hop(const noctilio_vq_t *ctx, uint8_t level);
uint16_t noctilio_vq_bins(const noctilio_vq_t *ctx, uint8_t level);
uint16_t noctilio_vq_scale(const noctilio_vq_t *ctx, uint8_t level);
uint16_t noctilio_vq_band_count(const noctilio_vq_t *ctx);
uint16_t noctilio_vq_columns(const noctilio_vq_t *ctx);

/** Copy the whole active plan out in one call (same values as the getters). */
noctilio_err_t noctilio_vq_get_plan(const noctilio_vq_t *ctx,
                                    noctilio_vq_plan_t *out);

/* ── Band mapping + copy ──────────────────────────────────────────────── */

/**
 * Which level analyses `band`, and which of that level's bins it folds.
 * `bin_first <= bin_last`, both within [0, bins(level)). Bands outside the
 * configured frequency range never occur; every band is assigned.
 */
noctilio_err_t noctilio_vq_band_map(const noctilio_vq_t *ctx, uint16_t band,
                                    uint8_t *level, uint16_t *bin_first,
                                    uint16_t *bin_last);

/** Zero-copy band view. Rows are band-major with stride `columns`. */
noctilio_err_t noctilio_vq_band_view(const noctilio_vq_t *ctx, uint16_t band,
                                     const uint8_t **values, uint16_t *columns);

/** Copy exactly `columns` bytes of one band into caller storage. */
noctilio_err_t noctilio_vq_copy_band(const noctilio_vq_t *ctx, uint16_t band,
                                     uint8_t *dst);

/** Capacity-checked variant: refuses when `dst_cap < columns`. */
noctilio_err_t noctilio_vq_copy_band_checked(const noctilio_vq_t *ctx,
                                             uint16_t band, uint8_t *dst,
                                             size_t dst_cap);

/** Copy the whole band-major image: band_count * columns bytes. */
noctilio_err_t noctilio_vq_copy_all(const noctilio_vq_t *ctx, uint8_t *dst,
                                    size_t dst_cap);

/* ── Shared meter (no allocation, no engine dependency) ──────────────── */

/**
 * Caller-owned, fixed-size meter state. Accumulates over a block or many
 * blocks; reset() returns it to "unknown" (levels/correlation report
 * NOCTILIO_ERR_NOT_FOUND until something is fed).
 */
typedef struct {
    double sum_lr;     /* sum(L*R)  */
    double sum_ll;     /* sum(L^2)  */
    double sum_rr;     /* sum(R^2)  */
    float  peak_l;     /* max |L| since reset */
    float  peak_r;     /* max |R| since reset */
    uint64_t frames;   /* finite frames accumulated */
} noctilio_vq_meter_t;

void noctilio_vq_meter_init(noctilio_vq_meter_t *meter);
void noctilio_vq_meter_reset(noctilio_vq_meter_t *meter);

/** Feed a block of interleaved stereo F32 / S16. NULL with frames == 0 is
 *  a valid no-op; NULL with frames > 0 is NOCTILIO_ERR_PARAM. Non-finite
 *  samples are excluded from every accumulator (never poison the sums). */
noctilio_err_t noctilio_vq_meter_feed_f32(noctilio_vq_meter_t *meter,
                                          const noctilio_stereo_f32_t *pcm,
                                          uint32_t frames);
noctilio_err_t noctilio_vq_meter_feed_s16(noctilio_vq_meter_t *meter,
                                          const noctilio_stereo_s16_t *pcm,
                                          uint32_t frames);

/** RMS dBFS (10*log10(mean square); silence reads -INFINITY) and sample
 *  peaks. All four out pointers are required. */
noctilio_err_t noctilio_vq_meter_levels(const noctilio_vq_meter_t *meter,
                                        float *rms_db_l, float *rms_db_r,
                                        float *peak_l, float *peak_r);

/** Normalised stereo correlation in [-1, +1]; 0 for 0/0 silence. */
noctilio_err_t noctilio_vq_meter_correlation(const noctilio_vq_meter_t *meter,
                                             float *out);

/* ── Convenience aliases (same functions, one spelling each) ─────────── */

static inline noctilio_err_t noctilio_vq_create(const noctilio_vq_config_t *c,
                                                 noctilio_vq_t **out) {
    return noctilio_vq_init(c, out);
}
static inline void noctilio_vq_shutdown(noctilio_vq_t *ctx) {
    noctilio_vq_close(ctx);
}
static inline uint16_t noctilio_vq_bands(const noctilio_vq_t *ctx) {
    return noctilio_vq_band_count(ctx);
}
static inline uint16_t noctilio_vq_num_levels(const noctilio_vq_t *ctx) {
    return (uint16_t)noctilio_vq_levels(ctx);
}
static inline noctilio_err_t noctilio_vq_band_copy(const noctilio_vq_t *ctx,
                                                   uint16_t band, uint8_t *dst) {
    return noctilio_vq_copy_band(ctx, band, dst);
}
static inline noctilio_err_t noctilio_vq_meter_push_f32(
    noctilio_vq_meter_t *meter, const noctilio_stereo_f32_t *pcm,
    uint32_t frames) {
    return noctilio_vq_meter_feed_f32(meter, pcm, frames);
}
static inline noctilio_err_t noctilio_vq_meter_push_s16(
    noctilio_vq_meter_t *meter, const noctilio_stereo_s16_t *pcm,
    uint32_t frames) {
    return noctilio_vq_meter_feed_s16(meter, pcm, frames);
}
static inline noctilio_err_t noctilio_vq_plan(const noctilio_vq_t *c,
                                              noctilio_vq_plan_t *out) {
    return noctilio_vq_get_plan(c, out);
}
static inline noctilio_vq_config_t noctilio_vq_device_config(
    uint32_t sample_rate, uint16_t bands, uint16_t columns) {
    return noc_vq_device_config(sample_rate, bands, columns);
}
static inline uint8_t noctilio_vq_get_levels(const noctilio_vq_t *c) {
    return noctilio_vq_levels(c);
}
static inline uint16_t noctilio_vq_get_band_count(const noctilio_vq_t *c) {
    return noctilio_vq_band_count(c);
}
static inline uint16_t noctilio_vq_get_columns(const noctilio_vq_t *c) {
    return noctilio_vq_columns(c);
}
static inline uint16_t noctilio_vq_get_fft(const noctilio_vq_t *c, uint8_t l) {
    return noctilio_vq_fft(c, l);
}
static inline uint16_t noctilio_vq_get_hop(const noctilio_vq_t *c, uint8_t l) {
    return noctilio_vq_hop(c, l);
}
static inline uint16_t noctilio_vq_get_bins(const noctilio_vq_t *c, uint8_t l) {
    return noctilio_vq_bins(c, l);
}
static inline uint16_t noctilio_vq_get_scale(const noctilio_vq_t *c, uint8_t l) {
    return noctilio_vq_scale(c, l);
}

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_VQ_H */
