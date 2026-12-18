/**
 * @file vq_internal.h
 * @brief Private state and pure plan derivation for src/vq.
 *
 * No allocator on the push path: every pointer here is owned by the context
 * and allocated in noctilio_vq_init(), or points into the single values
 * block. The plan is a pure function of the config and is shared verbatim
 * by the footprint query, the tests and the analyser, so a consumer's idea
 * of a size cannot drift from the engine's.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifndef NOCTILIO_VQ_INTERNAL_H
#define NOCTILIO_VQ_INTERNAL_H

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_vq.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Internal plan: the public geometry plus the derived analysis constants. */
typedef struct {
    noctilio_vq_plan_t plan;      /* must be first: public getters read it */
    noctilio_vq_config_t cfg;     /* validated, as given */
    float level_lo[NOCTILIO_VQ_MAX_LEVELS]; /* octave lower edge, Hz */
    float bin_hz[NOCTILIO_VQ_MAX_LEVELS];   /* sample_rate / fft */
    float ref_mag[NOCTILIO_VQ_MAX_LEVELS];  /* 0 dB ref, 0.5*sum(window) */
    uint32_t fill_frames;         /* frames needed to fill all columns */
    noctilio_vq_refusal_t refusal;
} noc_vq_plan_t;

/** Derive the whole plan from a config. Pure: no allocation, no state.
 *  On failure fills p->refusal and leaves the rest zeroed. */
noctilio_err_t noc_vq_derive(const noctilio_vq_config_t *cfg, noc_vq_plan_t *p);

/** Exact byte cost of a derived (valid) plan. */
noctilio_vq_footprint_t noc_vq_footprint_of(const noc_vq_plan_t *p);

/** Log-spaced band edge. Shared by derive (scale) and init (band map) so
 *  the two cannot disagree about where a band sits. */
float noc_vq_band_edge(const noctilio_vq_config_t *cfg, uint16_t band);

/** Octave (level) that analyses a band, from its lower edge. */
uint8_t noc_vq_band_level(const noc_vq_plan_t *p, float lo_hz);

/** Inclusive level-bin range of a band; DC (bin 0) is never used. */
void noc_vq_band_bins(const noc_vq_plan_t *p, uint16_t band,
                      uint16_t *first, uint16_t *last);

/** Next power of two >= v (v > 0); 0 on overflow. */
uint32_t noc_vq_pow2_ceil(uint32_t v);

/** Integer floor of log2(v) for v > 0. */
uint32_t noc_vq_floor_log2(uint32_t v);

/** Ring of mono F32 samples. cap is a power of two bigger than fft. */
typedef struct {
    float   *data;
    uint32_t cap;
    uint32_t head;     /* index of the oldest valid sample */
    uint32_t count;    /* valid samples retained */
} noc_vq_ring_t;

void noc_vq_ring_push(noc_vq_ring_t *r, float v);
float noc_vq_ring_get(const noc_vq_ring_t *r, uint32_t offset);
void noc_vq_ring_drop(noc_vq_ring_t *r, uint32_t n);

/** One octave level's streaming STFT state. */
typedef struct {
    noc_vq_ring_t ring;
    noctilio_rfft_plan_t *rplan; /* packed real plan (owns the half plan) */
    float *window;     /* fft floats (symmetric Hann) */
    float *work;       /* fft floats: fft/2 complex packed input */
    float *spec;       /* fft + 2 floats: rfft output */
    float *mag;        /* bins floats: |spectrum| */
    uint32_t next_col; /* number of columns already analysed */
} noc_vq_level_t;

/** The analysis context. */
struct noctilio_vq {
    noc_vq_plan_t plan;
    bool inited;
    bool finished;
    uint32_t position;        /* mono frames accepted by push */
    uint8_t *band_level;      /* bands bytes */
    uint16_t *band_bin0;      /* bands entries */
    uint16_t *band_bin1;      /* bands entries */
    float *edge_hz;           /* bands + 1 log-spaced edges */
    uint8_t *values;          /* bands * columns, band-major */
    noc_vq_level_t levels[NOCTILIO_VQ_MAX_LEVELS];
};

/** The context a NULL ctx argument resolves to. Defined in vq_core.c. */
extern noctilio_vq_t *g_noc_vq_active;

/** Resolve NULL to the singleton; NULL when there is no live context. */
noctilio_vq_t *noc_vq_resolve(const noctilio_vq_t *ctx);

/** Encode a magnitude in the -100..0 dBFS u8 convention (NaN/Inf -> 0). */
uint8_t noc_vq_encode(float mag, float ref_mag);

/** Analyse one STFT column of level L into ctx->values. Allocation-free. */
void noc_vq_column(noctilio_vq_t *ctx, uint8_t level);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_VQ_INTERNAL_H */
