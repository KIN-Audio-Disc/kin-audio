/**
 * @file vq_core.c
 * @brief Variable-Q octave-banded STFT: lifecycle, push, finish, band copy.
 *
 * One context owns every allocation. The producer path is pure F32 arithmetic
 * over init-owned rings and scratch; it never calls an allocator, a lock, a
 * clock or a consumer callback. Each octave level keeps its own window, ring
 * and packed real-FFT scratch, so a level's analysis is independent of the
 * push chunking and of the other levels.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "vq/vq_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

noctilio_vq_t *g_noc_vq_active = NULL;

noctilio_vq_t *noc_vq_resolve(const noctilio_vq_t *ctx) {
    if (ctx)
        return (noctilio_vq_t *)ctx;
    return g_noc_vq_active;
}

/* ── Ring + encoding ──────────────────────────────────────────────────── */

void noc_vq_ring_push(noc_vq_ring_t *r, float v) {
    uint32_t idx;
    if (r->count < r->cap) {
        idx = r->head + r->count;
        if (idx >= r->cap)
            idx -= r->cap;
        r->data[idx] = v;
        r->count++;
    } else {
        r->data[r->head] = v;
        r->head++;
        if (r->head >= r->cap)
            r->head = 0u;
    }
}

float noc_vq_ring_get(const noc_vq_ring_t *r, uint32_t offset) {
    uint32_t idx = r->head + offset;
    if (idx >= r->cap)
        idx -= r->cap;
    return r->data[idx];
}

void noc_vq_ring_drop(noc_vq_ring_t *r, uint32_t n) {
    if (n >= r->count) {
        r->head = 0u;
        r->count = 0u;
        return;
    }
    r->head += n;
    if (r->head >= r->cap)
        r->head -= r->cap;
    r->count -= n;
}

uint8_t noc_vq_encode(float mag, float ref_mag) {
    float db;
    float x;
    /* NaN fails every ordered comparison; floor it instead of casting a
     * non-finite value to an integer (undefined behaviour). */
    if (!isfinite(mag) || mag <= 0.0f || !isfinite(ref_mag) || ref_mag <= 0.0f)
        return 0u;
    db = 20.0f * log10f(mag / ref_mag);
    x = (db - NOCTILIO_VQ_DB_FLOOR) *
        (255.0f / (NOCTILIO_VQ_DB_CEIL - NOCTILIO_VQ_DB_FLOOR));
    if (x <= 0.0f)
        return 0u;
    if (x >= 255.0f)
        return 255u;
    return (uint8_t)(x + 0.5f);
}

/* ── Lifecycle ────────────────────────────────────────────────────────── */

void noctilio_vq_close(noctilio_vq_t *ctx) {
    uint32_t level;
    if (!ctx)
        return;
    if (g_noc_vq_active == ctx)
        g_noc_vq_active = NULL;
    if (!ctx->inited)
        return;
    for (level = 0u; level < (uint32_t)ctx->plan.plan.levels; level++) {
        noc_vq_level_t *lv = &ctx->levels[level];
        if (lv->rplan)
            noctilio_rfft_plan_destroy(lv->rplan);
        free(lv->ring.data);
        free(lv->window);
        free(lv->work);
        free(lv->spec);
        free(lv->mag);
        memset(lv, 0, sizeof(*lv));
    }
    free(ctx->band_level);
    free(ctx->band_bin0);
    free(ctx->band_bin1);
    free(ctx->edge_hz);
    free(ctx->values);
    memset(ctx, 0, sizeof(*ctx));
    free(ctx);
}

noctilio_err_t noctilio_vq_init(const noctilio_vq_config_t *cfg,
                                noctilio_vq_t **out) {
    noc_vq_plan_t plan;
    noctilio_vq_t *ctx;
    uint32_t level;
    uint32_t band;
    noctilio_err_t rc;

    if (!out)
        return NOCTILIO_ERR_PARAM;
    *out = NULL;
    rc = noc_vq_derive(cfg, &plan);
    if (rc != NOCTILIO_OK)
        return rc;

    ctx = (noctilio_vq_t *)calloc(1u, sizeof(*ctx));
    if (!ctx)
        return NOCTILIO_ERR_NOMEM;
    ctx->plan = plan;
    ctx->inited = true;
    *out = ctx; /* partial cleanup on failure goes through the public close */

    ctx->band_level = (uint8_t *)calloc(plan.cfg.bands, 1u);
    ctx->band_bin0 = (uint16_t *)calloc(plan.cfg.bands, sizeof(uint16_t));
    ctx->band_bin1 = (uint16_t *)calloc(plan.cfg.bands, sizeof(uint16_t));
    ctx->edge_hz = (float *)calloc((size_t)plan.cfg.bands + 1u, sizeof(float));
    ctx->values = (uint8_t *)calloc((size_t)plan.cfg.bands * plan.cfg.columns, 1u);
    if (!ctx->band_level || !ctx->band_bin0 || !ctx->band_bin1 ||
        !ctx->edge_hz || !ctx->values) {
        noctilio_vq_close(ctx);
        return NOCTILIO_ERR_NOMEM;
    }

    for (band = 0u; band < plan.cfg.bands; band++) {
        ctx->edge_hz[band] = noc_vq_band_edge(&plan.cfg, band);
        noc_vq_band_bins(&ctx->plan, band, &ctx->band_bin0[band],
                         &ctx->band_bin1[band]);
        ctx->band_level[band] =
            noc_vq_band_level(&ctx->plan, ctx->edge_hz[band]);
    }
    ctx->edge_hz[plan.cfg.bands] =
        noc_vq_band_edge(&plan.cfg, plan.cfg.bands);

    for (level = 0u; level < (uint32_t)plan.plan.levels; level++) {
        uint32_t n = plan.plan.fft[level];
        noc_vq_level_t *lv = &ctx->levels[level];
        float sum = 0.0f;
        uint32_t i;

        lv->rplan = noctilio_rfft_plan_create((uint16_t)n);
        if (!lv->rplan) {
            noctilio_vq_close(ctx);
            return NOCTILIO_ERR_NOMEM;
        }
        lv->window = (float *)calloc(n, sizeof(float));
        lv->ring.data = (float *)calloc(n + 8u, sizeof(float));
        lv->work = (float *)calloc(n, sizeof(float));
        lv->spec = (float *)calloc(n + 2u, sizeof(float));
        lv->mag = (float *)calloc(plan.plan.bins[level], sizeof(float));
        if (!lv->window || !lv->ring.data || !lv->work || !lv->spec ||
            !lv->mag) {
            noctilio_vq_close(ctx);
            return NOCTILIO_ERR_NOMEM;
        }
        lv->ring.cap = n + 8u;
        noctilio_window_generate(NOCTILIO_WINDOW_HANN, lv->window, (uint16_t)n);
        for (i = 0u; i < n; i++)
            sum += lv->window[i];
        ctx->plan.ref_mag[level] = 0.5f * sum;
    }

    g_noc_vq_active = ctx;
    return NOCTILIO_OK;
}

void noctilio_vq_reset(noctilio_vq_t *ctx) {
    uint32_t level;
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited)
        return;
    ctx->position = 0u;
    ctx->finished = false;
    memset(ctx->values, 0,
           (size_t)ctx->plan.cfg.bands * ctx->plan.cfg.columns);
    for (level = 0u; level < (uint32_t)ctx->plan.plan.levels; level++) {
        noc_vq_level_t *lv = &ctx->levels[level];
        lv->ring.head = 0u;
        lv->ring.count = 0u;
        memset(lv->ring.data, 0, (size_t)lv->ring.cap * sizeof(float));
        lv->next_col = 0u;
    }
}

/* ── One STFT column ──────────────────────────────────────────────────── */

void noc_vq_column(noctilio_vq_t *ctx, uint8_t level) {
    noc_vq_level_t *lv = &ctx->levels[level];
    uint32_t fft = ctx->plan.plan.fft[level];
    uint32_t bins = ctx->plan.plan.bins[level];
    uint32_t col = lv->next_col;
    uint32_t k;
    uint32_t b;

    /* Window + pack into the half-size complex scratch, then use the
     * engine's shared split pass. No second copy, no new FFT code. */
    for (k = 0u; k < fft / 2u; k++) {
        lv->work[2u * k] =
            noc_vq_ring_get(&lv->ring, k * 2u) * lv->window[k * 2u];
        lv->work[2u * k + 1u] =
            noc_vq_ring_get(&lv->ring, k * 2u + 1u) * lv->window[k * 2u + 1u];
    }
    noctilio_fft_forward(noctilio_rfft_half_plan(lv->rplan), lv->work);
    noctilio_rfft_split(lv->rplan, lv->work, lv->spec);

    for (b = 0u; b < bins; b++) {
        float re = lv->spec[2u * b];
        float im = lv->spec[2u * b + 1u];
        lv->mag[b] = sqrtf(re * re + im * im);
    }

    /* Fold this level's bins into each display band that belongs to it.
     * Max magnitude keeps a partial from vanishing between neighbouring
     * log bands; the dB conversion happens once per band, not per bin. */
    for (b = 0u; b < ctx->plan.cfg.bands; b++) {
        if (ctx->band_level[b] != level)
            continue;
        {
            uint16_t first = ctx->band_bin0[b];
            uint16_t last = ctx->band_bin1[b];
            uint16_t j;
            float best = 0.0f;
            for (j = first; j <= last; j++)
                if (lv->mag[j] > best)
                    best = lv->mag[j];
            ctx->values[(size_t)b * ctx->plan.cfg.columns + col] =
                noc_vq_encode(best, ctx->plan.ref_mag[level]);
        }
    }
    lv->next_col++;
}

/* ── Producer path ────────────────────────────────────────────────────── */

static void noc_vq_push_mono(noctilio_vq_t *ctx, float mono) {
    uint32_t level;
    for (level = 0u; level < (uint32_t)ctx->plan.plan.levels; level++) {
        noc_vq_level_t *lv = &ctx->levels[level];
        if (lv->next_col >= ctx->plan.cfg.columns)
            continue;
        noc_vq_ring_push(&lv->ring, mono);
        if (lv->ring.count >= ctx->plan.plan.fft[level]) {
            noc_vq_column(ctx, (uint8_t)level);
            noc_vq_ring_drop(&lv->ring, ctx->plan.plan.hop[level]);
        }
    }
}

noctilio_err_t noctilio_vq_push_f32(noctilio_vq_t *ctx,
                                    const noctilio_stereo_f32_t *pcm,
                                    uint32_t frames) {
    uint32_t i;
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited)
        return NOCTILIO_ERR_STATE;
    if (frames == 0u)
        return NOCTILIO_OK;
    if (!pcm)
        return NOCTILIO_ERR_PARAM;
    for (i = 0u; i < frames; i++) {
        float mono = 0.5f * (pcm[i].left + pcm[i].right);
        if (!isfinite(mono))
            mono = 0.0f;
        noc_vq_push_mono(ctx, mono);
        ctx->position++;
    }
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_push_s16(noctilio_vq_t *ctx,
                                    const noctilio_stereo_s16_t *pcm,
                                    uint32_t frames) {
    uint32_t i;
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited)
        return NOCTILIO_ERR_STATE;
    if (frames == 0u)
        return NOCTILIO_OK;
    if (!pcm)
        return NOCTILIO_ERR_PARAM;
    for (i = 0u; i < frames; i++) {
        float l = (float)pcm[i].left / 32768.0f;
        float r = (float)pcm[i].right / 32768.0f;
        noc_vq_push_mono(ctx, 0.5f * (l + r));
        ctx->position++;
    }
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_finish(noctilio_vq_t *ctx) {
    uint32_t p;
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited)
        return NOCTILIO_ERR_STATE;
    p = ctx->position;
    while (p < ctx->plan.fill_frames) {
        noc_vq_push_mono(ctx, 0.0f);
        p++;
    }
    ctx->finished = true;
    return NOCTILIO_OK;
}

uint64_t noctilio_vq_position(const noctilio_vq_t *ctx) {
    ctx = noc_vq_resolve(ctx);
    return ctx ? (uint64_t)ctx->position : 0u;
}

/* ── Plan getters ─────────────────────────────────────────────────────── */

uint8_t noctilio_vq_levels(const noctilio_vq_t *ctx) {
    ctx = noc_vq_resolve(ctx);
    return ctx ? ctx->plan.plan.levels : 0u;
}

uint16_t noctilio_vq_fft(const noctilio_vq_t *ctx, uint8_t level) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || level >= ctx->plan.plan.levels)
        return 0u;
    return ctx->plan.plan.fft[level];
}

uint16_t noctilio_vq_hop(const noctilio_vq_t *ctx, uint8_t level) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || level >= ctx->plan.plan.levels)
        return 0u;
    return ctx->plan.plan.hop[level];
}

uint16_t noctilio_vq_bins(const noctilio_vq_t *ctx, uint8_t level) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || level >= ctx->plan.plan.levels)
        return 0u;
    return ctx->plan.plan.bins[level];
}

uint16_t noctilio_vq_scale(const noctilio_vq_t *ctx, uint8_t level) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || level >= ctx->plan.plan.levels)
        return 0u;
    return ctx->plan.plan.scale[level];
}

uint16_t noctilio_vq_band_count(const noctilio_vq_t *ctx) {
    ctx = noc_vq_resolve(ctx);
    return ctx ? ctx->plan.plan.bands : 0u;
}

uint16_t noctilio_vq_columns(const noctilio_vq_t *ctx) {
    ctx = noc_vq_resolve(ctx);
    return ctx ? ctx->plan.plan.columns : 0u;
}

noctilio_err_t noctilio_vq_get_plan(const noctilio_vq_t *ctx,
                                    noctilio_vq_plan_t *out) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !out)
        return NOCTILIO_ERR_STATE;
    *out = ctx->plan.plan;
    return NOCTILIO_OK;
}

/* ── Band mapping + copy ──────────────────────────────────────────────── */

noctilio_err_t noctilio_vq_band_map(const noctilio_vq_t *ctx, uint16_t band,
                                    uint8_t *level, uint16_t *bin_first,
                                    uint16_t *bin_last) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited)
        return NOCTILIO_ERR_STATE;
    if (band >= ctx->plan.cfg.bands)
        return NOCTILIO_ERR_PARAM;
    if (level)
        *level = ctx->band_level[band];
    if (bin_first)
        *bin_first = ctx->band_bin0[band];
    if (bin_last)
        *bin_last = ctx->band_bin1[band];
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_band_view(const noctilio_vq_t *ctx, uint16_t band,
                                     const uint8_t **values,
                                     uint16_t *columns) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited || !values)
        return NOCTILIO_ERR_STATE;
    if (band >= ctx->plan.cfg.bands)
        return NOCTILIO_ERR_PARAM;
    *values = ctx->values + (size_t)band * ctx->plan.cfg.columns;
    if (columns)
        *columns = ctx->plan.cfg.columns;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_copy_band(const noctilio_vq_t *ctx, uint16_t band,
                                     uint8_t *dst) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited || !dst)
        return NOCTILIO_ERR_STATE;
    if (band >= ctx->plan.cfg.bands)
        return NOCTILIO_ERR_PARAM;
    memcpy(dst, ctx->values + (size_t)band * ctx->plan.cfg.columns,
           ctx->plan.cfg.columns);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_vq_copy_band_checked(const noctilio_vq_t *ctx,
                                             uint16_t band, uint8_t *dst,
                                             size_t dst_cap) {
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited)
        return NOCTILIO_ERR_STATE;
    if (band >= ctx->plan.cfg.bands || !dst || dst_cap < ctx->plan.cfg.columns)
        return NOCTILIO_ERR_PARAM;
    return noctilio_vq_copy_band(ctx, band, dst);
}

noctilio_err_t noctilio_vq_copy_all(const noctilio_vq_t *ctx, uint8_t *dst,
                                    size_t dst_cap) {
    size_t need;
    ctx = noc_vq_resolve(ctx);
    if (!ctx || !ctx->inited)
        return NOCTILIO_ERR_STATE;
    need = (size_t)ctx->plan.cfg.bands * ctx->plan.cfg.columns;
    if (!dst || dst_cap < need)
        return NOCTILIO_ERR_PARAM;
    memcpy(dst, ctx->values, need);
    return NOCTILIO_OK;
}
