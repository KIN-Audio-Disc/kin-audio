/**
 * @file vq_plan.c
 * @brief Pure plan derivation, validation, footprint and refusal names.
 *
 * This file owns EVERY number a consumer is allowed to assume. The analyser,
 * the footprint query and the tests all call noc_vq_derive(); none of them
 * restates a geometry rule. Validation is identical in all three entry
 * points, so a config accepted by init is always one the query accepted.
 */

#include "vq/vq_internal.h"

#include <math.h>
#include <string.h>

uint32_t noc_vq_pow2_ceil(uint32_t v) {
    uint32_t p = 1u;
    if (v == 0u)
        return 0u;
    while (p < v) {
        if (p > 0x40000000u)
            return 0u;
        p <<= 1u;
    }
    return p;
}

uint32_t noc_vq_floor_log2(uint32_t v) {
    uint32_t n = 0u;
    while (v > 1u) {
        v >>= 1u;
        n++;
    }
    return n;
}

float noc_vq_band_edge(const noctilio_vq_config_t *cfg, uint16_t band) {
    float octaves = log2f(cfg->max_hz / cfg->min_hz);
    return cfg->min_hz *
           powf(2.0f, octaves * (float)band / (float)cfg->bands);
}

/** Which octave analyses a band: the octave containing its LOWER edge, so
 *  a straddling band gets the longer (lower-octave) window. */
uint8_t noc_vq_band_level(const noc_vq_plan_t *p, float lo_hz) {
    uint8_t level = 0u;
    while ((uint32_t)level + 1u < (uint32_t)p->plan.levels &&
           lo_hz >= p->level_lo[(uint32_t)level + 1u]) {
        level++;
    }
    return level;
}

/** Inclusive bin range of one band at its level. DC is never used. */
void noc_vq_band_bins(const noc_vq_plan_t *p, uint16_t band,
                      uint16_t *first, uint16_t *last) {
    float lo = noc_vq_band_edge(&p->cfg, band);
    float hi = noc_vq_band_edge(&p->cfg, (uint16_t)(band + 1u));
    uint8_t level = noc_vq_band_level(p, lo);
    float bin_hz = p->bin_hz[level];
    float a = floorf(lo / bin_hz);
    float b = ceilf(hi / bin_hz) - 1.0f;
    uint32_t lo_bin = (a > 0.0f) ? (uint32_t)a : 0u;
    uint32_t hi_bin = (b > 0.0f) ? (uint32_t)b : 0u;
    uint32_t max_bin = (uint32_t)p->plan.bins[level] - 1u;

    if (lo_bin < 1u)
        lo_bin = 1u;
    if (lo_bin > max_bin)
        lo_bin = max_bin;
    if (hi_bin < lo_bin)
        hi_bin = lo_bin;
    if (hi_bin > max_bin)
        hi_bin = max_bin;
    *first = (uint16_t)lo_bin;
    *last = (uint16_t)hi_bin;
}

noctilio_err_t noc_vq_derive(const noctilio_vq_config_t *cfg, noc_vq_plan_t *p) {
    uint32_t level;
    uint32_t band;

    if (!p)
        return NOCTILIO_ERR_PARAM;
    memset(p, 0, sizeof(*p));
    if (!cfg) {
        p->refusal = NOCTILIO_VQ_REFUSAL_NULL;
        return NOCTILIO_ERR_PARAM;
    }
    if (cfg->sample_rate < 8000u || cfg->sample_rate > NOCTILIO_MAX_SAMPLE_RATE) {
        p->refusal = NOCTILIO_VQ_REFUSAL_RATE;
        return NOCTILIO_ERR_PARAM;
    }
    if (cfg->bands == 0u || cfg->bands > NOCTILIO_VQ_MAX_BANDS) {
        p->refusal = NOCTILIO_VQ_REFUSAL_BANDS;
        return NOCTILIO_ERR_PARAM;
    }
    if (cfg->columns == 0u || cfg->columns > NOCTILIO_VQ_MAX_COLUMNS) {
        p->refusal = NOCTILIO_VQ_REFUSAL_COLUMNS;
        return NOCTILIO_ERR_PARAM;
    }
    if (!isfinite(cfg->min_hz) || !isfinite(cfg->max_hz) ||
        cfg->min_hz <= 0.0f || cfg->max_hz <= cfg->min_hz ||
        cfg->max_hz > (float)cfg->sample_rate * 0.5f) {
        p->refusal = NOCTILIO_VQ_REFUSAL_FREQS;
        return NOCTILIO_ERR_PARAM;
    }
    if (!isfinite(cfg->q) || cfg->q <= 0.0f) {
        p->refusal = NOCTILIO_VQ_REFUSAL_Q;
        return NOCTILIO_ERR_PARAM;
    }

    p->cfg = *cfg;
    p->refusal = NOCTILIO_VQ_REFUSAL_OK;
    p->plan.bands = cfg->bands;
    p->plan.columns = cfg->columns;

    /* Levels count the whole octaves spanned by [min_hz, max_hz], clamped at
     * 8. Iterative doubling (not log2) keeps the boundary deterministic at
     * exact powers of two. */
    level = 0u;
    {
        float f = cfg->min_hz;
        while (f < cfg->max_hz && level < NOCTILIO_VQ_MAX_LEVELS) {
            f *= 2.0f;
            level++;
        }
    }
    p->plan.levels = (uint8_t)level;
    if (p->plan.levels == 0u) {
        memset(p, 0, sizeof(*p));
        p->refusal = NOCTILIO_VQ_REFUSAL_LEVELS;
        return NOCTILIO_ERR_PARAM;
    }

    p->level_lo[0] = cfg->min_hz;
    for (level = 1u; level < (uint32_t)p->plan.levels; level++)
        p->level_lo[level] = p->level_lo[level - 1u] * 2.0f;

    for (level = 0u; level < (uint32_t)p->plan.levels; level++) {
        float want = cfg->q * (float)cfg->sample_rate / p->level_lo[level];
        uint32_t n;
        if (!isfinite(want) || want <= 1.0f) {
            n = NOCTILIO_VQ_MIN_FFT;
        } else if (want >= (float)NOCTILIO_VQ_MAX_FFT) {
            n = NOCTILIO_VQ_MAX_FFT;
        } else {
            n = noc_vq_pow2_ceil((uint32_t)want);
            if (n < NOCTILIO_VQ_MIN_FFT)
                n = NOCTILIO_VQ_MIN_FFT;
            if (n > NOCTILIO_VQ_MAX_FFT)
                n = NOCTILIO_VQ_MAX_FFT;
        }
        p->plan.fft[level] = (uint16_t)n;
        p->plan.hop[level] = (uint16_t)(n >> 2u);
        p->plan.bins[level] = (uint16_t)(n / 2u + 1u);
        p->bin_hz[level] = (float)cfg->sample_rate / (float)n;
    }

    /* scale[] is derived from the ACTUAL band map, not guessed: it is the
     * largest bin span any band at that level folds into one u8. */
    for (band = 0u; band < cfg->bands; band++) {
        uint16_t first;
        uint16_t last;
        uint8_t lv;
        uint32_t span;
        noc_vq_band_bins(p, band, &first, &last);
        lv = noc_vq_band_level(p, noc_vq_band_edge(cfg, band));
        span = (uint32_t)last - (uint32_t)first + 1u;
        if (span > (uint32_t)p->plan.scale[lv])
            p->plan.scale[lv] = (uint16_t)span;
    }

    /* Lowest level's window is the longest, so it needs the most history. */
    p->fill_frames = ((uint32_t)cfg->columns - 1u) *
                         (uint32_t)p->plan.hop[0] +
                     (uint32_t)p->plan.fft[0];

    /* The budget is a control-path refusal, checked by ALL three public
     * entry points because all three call derive. Zero is the historic
     * default: no budget, no refusal, no change to existing configs. */
    if (cfg->sram_budget_bytes != 0u) {
        noctilio_vq_footprint_t fp = noc_vq_footprint_of(p);
        if (fp.total_bytes > cfg->sram_budget_bytes) {
            memset(p, 0, sizeof(*p));
            p->refusal = NOCTILIO_VQ_REFUSAL_SRAM;
            return NOCTILIO_ERR_PARAM;
        }
    }

    return NOCTILIO_OK;
}

noctilio_vq_footprint_t noc_vq_footprint_of(const noc_vq_plan_t *p) {
    noctilio_vq_footprint_t fp;
    uint32_t level;

    memset(&fp, 0, sizeof(fp));
    fp.context_bytes = sizeof(struct noctilio_vq);
    fp.band_map_bytes = (uint64_t)p->cfg.bands * 5u + 4u; /* level + 2 bins + edge */
    fp.values_bytes = (uint64_t)p->cfg.bands * (uint64_t)p->cfg.columns;
    for (level = 0u; level < (uint32_t)p->plan.levels; level++) {
        uint32_t n = p->plan.fft[level];
        fp.per_level_bytes += (uint64_t)n * 4u;       /* window */
        fp.per_level_bytes += (uint64_t)(n + 8u) * 4u; /* ring */
        fp.per_level_bytes += (uint64_t)n * 4u;       /* packed work */
        fp.per_level_bytes += (uint64_t)(n + 2u) * 4u; /* spectrum */
        fp.per_level_bytes += (uint64_t)p->plan.bins[level] * 4u; /* magnitudes */
    }
    fp.total_bytes = fp.context_bytes + fp.band_map_bytes + fp.values_bytes +
                     fp.per_level_bytes;
    fp.levels = p->plan.levels;
    fp.max_fft = p->plan.fft[0];
    return fp;
}

noctilio_vq_config_t noc_vq_device_config(uint32_t sample_rate,
                                          uint16_t bands, uint16_t columns) {
    noctilio_vq_config_t cfg;

    memset(&cfg, 0, sizeof(cfg));
    /* Clamp FIRST: the whole point of this helper is that no caller request
     * can produce a config the 60 KiB device budget refuses. */
    cfg.sample_rate = sample_rate;
    if (cfg.sample_rate < 8000u)
        cfg.sample_rate = 8000u;
    if (cfg.sample_rate > NOCTILIO_VQ_DEVICE_SR_MAX)
        cfg.sample_rate = NOCTILIO_VQ_DEVICE_SR_MAX;
    cfg.bands = (bands == 0u) ? 1u : bands;
    if (cfg.bands > NOCTILIO_VQ_DEVICE_BANDS_MAX)
        cfg.bands = NOCTILIO_VQ_DEVICE_BANDS_MAX;
    cfg.columns = (columns == 0u) ? 1u : columns;
    if (cfg.columns > NOCTILIO_VQ_DEVICE_COLUMNS_MAX)
        cfg.columns = NOCTILIO_VQ_DEVICE_COLUMNS_MAX;
    cfg.min_hz = NOCTILIO_VQ_DEVICE_MIN_HZ;
    cfg.max_hz = (float)cfg.sample_rate * 0.5f;
    cfg.q = NOCTILIO_VQ_DEVICE_Q;
    cfg.sram_budget_bytes = NOCTILIO_VQ_DEVICE_SRAM_BUDGET;
    return cfg;
}

noctilio_err_t noctilio_vq_validate(const noctilio_vq_config_t *cfg,
                                    noctilio_vq_diagnostics_t *out) {
    noc_vq_plan_t p;
    noctilio_err_t rc;

    if (!out)
        return NOCTILIO_ERR_PARAM;
    memset(out, 0, sizeof(*out));
    rc = noc_vq_derive(cfg, &p);
    out->refusal = p.refusal;
    if (rc != NOCTILIO_OK)
        return rc;
    out->levels = p.plan.levels;
    out->fft = p.plan.fft[0];
    out->hop = p.plan.hop[0];
    out->bin_hz = p.bin_hz[0];
    out->band_hz = log2f(p.cfg.max_hz / p.cfg.min_hz) /
                   (float)p.cfg.bands;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_footprint(const noctilio_vq_config_t *cfg,
                                     noctilio_vq_footprint_t *out) {
    noc_vq_plan_t p;
    noctilio_err_t rc;

    if (!out)
        return NOCTILIO_ERR_PARAM;
    memset(out, 0, sizeof(out[0]));
    rc = noc_vq_derive(cfg, &p);
    if (rc != NOCTILIO_OK)
        return rc;
    *out = noc_vq_footprint_of(&p);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_plan_of(const noctilio_vq_config_t *cfg,
                                   noctilio_vq_plan_t *out) {
    noc_vq_plan_t p;
    noctilio_err_t rc;

    if (!out)
        return NOCTILIO_ERR_PARAM;
    rc = noc_vq_derive(cfg, &p);
    if (rc != NOCTILIO_OK)
        return rc;
    *out = p.plan;
    return NOCTILIO_OK;
}

const char *noctilio_vq_refusal_name(noctilio_vq_refusal_t refusal) {
    switch (refusal) {
    case NOCTILIO_VQ_REFUSAL_OK:         return "ok";
    case NOCTILIO_VQ_REFUSAL_NULL:       return "null";
    case NOCTILIO_VQ_REFUSAL_RATE:       return "rate";
    case NOCTILIO_VQ_REFUSAL_BANDS:      return "bands";
    case NOCTILIO_VQ_REFUSAL_COLUMNS:    return "columns";
    case NOCTILIO_VQ_REFUSAL_FREQS:      return "freqs";
    case NOCTILIO_VQ_REFUSAL_Q:          return "q";
    case NOCTILIO_VQ_REFUSAL_LEVELS:     return "levels";
    case NOCTILIO_VQ_REFUSAL_STATE:      return "state";
    case NOCTILIO_VQ_REFUSAL_NOT_FOUND:  return "not-found";
    case NOCTILIO_VQ_REFUSAL_SRAM:       return "sram";
    default:                             return "unknown";
    }
}
