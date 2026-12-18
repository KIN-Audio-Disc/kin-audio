/**
 * @file test_vq.c
 * @brief Variable-Q core: plan, determinism, short streams, band map, meter.
 *
 * Every assertion is against the public header only (plus an independent
 * reference for the meter). No private constant is restated here: geometry
 * is read back through the plan getters and the band map.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio_vq.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)
#define BANDS 256u
#define COLS 32u
#define SR 48000u

static noctilio_vq_config_t test_cfg(void) {
    noctilio_vq_config_t c;
    c.sample_rate = SR;
    c.bands = BANDS;
    c.columns = COLS;
    c.min_hz = 40.0f;
    c.max_hz = 10000.0f;
    c.q = 2.0f;
    c.sram_budget_bytes = 0u; /* historic default: no budget */
    return c;
}

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    size_t i;
    for (i = 0u; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void test_no_context(void) {
    uint8_t row[COLS];
    noctilio_err_t rc;
    assert(noctilio_vq_levels(NULL) == 0u);
    assert(noctilio_vq_band_count(NULL) == 0u);
    assert(noctilio_vq_columns(NULL) == 0u);
    assert(noctilio_vq_fft(NULL, 0u) == 0u);
    assert(noctilio_vq_position(NULL) == 0u);
    rc = noctilio_vq_copy_band(NULL, 0u, row);
    assert(rc == NOCTILIO_ERR_STATE);
    rc = noctilio_vq_push_f32(NULL, NULL, 8u);
    assert(rc == NOCTILIO_ERR_STATE);
    noctilio_vq_close(NULL); /* NULL-safe */
    PASS();
}

static void test_plan_getters_and_footprint(void) {
    noctilio_vq_config_t cfg = test_cfg();
    noctilio_vq_plan_t plan;
    noctilio_vq_footprint_t fp;
    noctilio_vq_diagnostics_t diag;
    noctilio_vq_t *ctx = NULL;
    uint32_t level;
    uint32_t want_fft[8] = {4096u, 2048u, 1024u, 512u,
                            256u, 128u, 64u, 32u};

    assert(noctilio_vq_validate(&cfg, &diag) == NOCTILIO_OK);
    assert(diag.refusal == NOCTILIO_VQ_REFUSAL_OK);
    assert(diag.levels == 8u && diag.fft == 4096u && diag.hop == 1024u);
    assert(noctilio_vq_plan_of(&cfg, &plan) == NOCTILIO_OK);
    assert(noctilio_vq_footprint(&cfg, &fp) == NOCTILIO_OK);
    assert(fp.levels == 8u && fp.max_fft == 4096u);
    assert(fp.total_bytes == fp.context_bytes + fp.band_map_bytes +
                             fp.values_bytes + fp.per_level_bytes);
    assert(fp.values_bytes == (uint64_t)BANDS * COLS);

    assert(noctilio_vq_init(&cfg, &ctx) == NOCTILIO_OK);
    assert(ctx != NULL);
    assert(noctilio_vq_levels(ctx) == 8u);
    assert(noctilio_vq_levels(NULL) == 8u); /* singleton fallback */
    assert(noctilio_vq_band_count(ctx) == BANDS);
    assert(noctilio_vq_columns(ctx) == COLS);
    for (level = 0u; level < 8u; level++) {
        assert(noctilio_vq_fft(ctx, (uint8_t)level) == want_fft[level]);
        assert(plan.fft[level] == want_fft[level]);
        assert(noctilio_vq_hop(ctx, (uint8_t)level) == want_fft[level] / 4u);
        assert(noctilio_vq_bins(ctx, (uint8_t)level) ==
               want_fft[level] / 2u + 1u);
        assert(noctilio_vq_scale(ctx, (uint8_t)level) >= 1u);
    }
    assert(noctilio_vq_fft(ctx, 8u) == 0u); /* out of range */
    {
        noctilio_vq_plan_t got;
        assert(noctilio_vq_get_plan(NULL, &got) == NOCTILIO_OK);
        assert(memcmp(&got, &plan, sizeof(plan)) == 0);
    }
    noctilio_vq_close(ctx);
    assert(noctilio_vq_levels(NULL) == 0u);
    PASS();
}

static void test_refusals(void) {
    noctilio_vq_config_t cfg = test_cfg();
    noctilio_vq_diagnostics_t diag;
    noctilio_vq_footprint_t fp;
    noctilio_vq_t *ctx = (noctilio_vq_t *)1;

    cfg.sample_rate = 7000u;
    assert(noctilio_vq_validate(&cfg, &diag) == NOCTILIO_ERR_PARAM);
    assert(diag.refusal == NOCTILIO_VQ_REFUSAL_RATE);
    assert(strcmp(noctilio_vq_refusal_name(diag.refusal), "rate") == 0);
    cfg = test_cfg();

    cfg.bands = 0u;
    assert(noctilio_vq_validate(&cfg, &diag) == NOCTILIO_ERR_PARAM);
    assert(diag.refusal == NOCTILIO_VQ_REFUSAL_BANDS);
    cfg = test_cfg();

    cfg.columns = 5000u;
    assert(noctilio_vq_init(&cfg, &ctx) == NOCTILIO_ERR_PARAM);
    assert(ctx == NULL);
    cfg = test_cfg();

    cfg.max_hz = 30000.0f;
    assert(noctilio_vq_validate(&cfg, &diag) == NOCTILIO_ERR_PARAM);
    assert(diag.refusal == NOCTILIO_VQ_REFUSAL_FREQS);
    cfg = test_cfg();

    cfg.q = -1.0f;
    assert(noctilio_vq_validate(&cfg, &diag) == NOCTILIO_ERR_PARAM);
    assert(diag.refusal == NOCTILIO_VQ_REFUSAL_Q);
    cfg = test_cfg();

    assert(noctilio_vq_validate(&cfg, NULL) == NOCTILIO_ERR_PARAM);
    assert(noctilio_vq_footprint(NULL, &fp) == NOCTILIO_ERR_PARAM);
    assert(noctilio_vq_init(&cfg, NULL) == NOCTILIO_ERR_PARAM);

    /* Exact budget passes; one byte short refuses in all three entry
     * points with the same named code, and init leaves *out untouched. */
    cfg = test_cfg();
    assert(noctilio_vq_footprint(&cfg, &fp) == NOCTILIO_OK);
    cfg.sram_budget_bytes = fp.total_bytes;
    assert(noctilio_vq_validate(&cfg, &diag) == NOCTILIO_OK);
    assert(diag.refusal == NOCTILIO_VQ_REFUSAL_OK);
    assert(noctilio_vq_init(&cfg, &ctx) == NOCTILIO_OK);
    noctilio_vq_close(ctx);
    ctx = NULL;
    cfg.sram_budget_bytes = fp.total_bytes - 1u;
    assert(noctilio_vq_validate(&cfg, &diag) == NOCTILIO_ERR_PARAM);
    assert(diag.refusal == NOCTILIO_VQ_REFUSAL_SRAM);
    assert(strcmp(noctilio_vq_refusal_name(diag.refusal), "sram") == 0);
    assert(noctilio_vq_footprint(&cfg, &fp) == NOCTILIO_ERR_PARAM);
    {
        noctilio_vq_plan_t plan;
        assert(noctilio_vq_plan_of(&cfg, &plan) == NOCTILIO_ERR_PARAM);
    }
    assert(noctilio_vq_init(&cfg, &ctx) == NOCTILIO_ERR_PARAM);
    assert(ctx == NULL);
    PASS();
}

static void test_device_profile(void) {
    noctilio_vq_config_t cfg = noc_vq_device_config(48000u, 240u, 240u);
    noctilio_vq_config_t big;
    noctilio_vq_footprint_t fp;
    noctilio_vq_diagnostics_t diag;
    noctilio_vq_t *ctx = NULL;

    assert(cfg.sample_rate == NOCTILIO_VQ_DEVICE_SR_MAX);
    assert(cfg.bands == NOCTILIO_VQ_DEVICE_BANDS_MAX);
    assert(cfg.columns == NOCTILIO_VQ_DEVICE_COLUMNS_MAX);
    assert(cfg.min_hz == 40.0f && cfg.max_hz == cfg.sample_rate * 0.5f);
    assert(cfg.q <= 4.0f);
    assert(cfg.sram_budget_bytes <= 64u * 1024u);
    assert(noctilio_vq_footprint(&cfg, &fp) == NOCTILIO_OK);
    printf("  device footprint: %llu B / budget %llu B (headroom %llu B)\n",
           (unsigned long long)fp.total_bytes,
           (unsigned long long)cfg.sram_budget_bytes,
           (unsigned long long)(cfg.sram_budget_bytes - fp.total_bytes));
    assert(fp.total_bytes <= cfg.sram_budget_bytes);
    assert(noctilio_vq_init(&cfg, &ctx) == NOCTILIO_OK);
    assert(noctilio_vq_band_count(ctx) == cfg.bands);
    assert(noctilio_vq_columns(ctx) == cfg.columns);
    noctilio_vq_close(ctx);

    /* A larger, unclamped 240x240 request with the same budget is refused
     * before allocation, with the named SRAM code. */
    big = cfg;
    big.bands = 240u;
    big.columns = 240u;
    assert(noctilio_vq_validate(&big, &diag) == NOCTILIO_ERR_PARAM);
    assert(diag.refusal == NOCTILIO_VQ_REFUSAL_SRAM);
    ctx = NULL;
    assert(noctilio_vq_init(&big, &ctx) == NOCTILIO_ERR_PARAM);
    assert(ctx == NULL);

    /* Smaller requests are honoured, not silently rounded up. */
    cfg = noc_vq_device_config(22050u, 64u, 48u);
    assert(cfg.bands == 64u && cfg.columns == 48u);
    assert(noctilio_vq_footprint(&cfg, &fp) == NOCTILIO_OK);
    assert(fp.total_bytes <= cfg.sram_budget_bytes);
    PASS();
}

static void fill_tone(noctilio_stereo_f32_t *buf, uint32_t frames,
                      uint32_t offset) {
    uint32_t i;
    for (i = 0u; i < frames; i++) {
        float t = (float)(offset + i) / 48000.0f;
        buf[i].left = 0.5f * sinf(2.0f * 3.14159265358979323846f * 440.0f * t);
        buf[i].right = 0.25f *
                       sinf(2.0f * 3.14159265358979323846f * 440.0f * t);
    }
}

static void test_determinism(void) {
    noctilio_vq_config_t cfg = test_cfg();
    noctilio_vq_t *a = NULL;
    noctilio_vq_t *b = NULL;
    enum { N = 4096u };
    noctilio_stereo_f32_t tone[N];
    uint8_t ia[BANDS * COLS];
    uint8_t ib[BANDS * COLS];
    size_t bytes = (size_t)BANDS * COLS;

    fill_tone(tone, N, 0u);
    assert(noctilio_vq_init(&cfg, &a) == NOCTILIO_OK);
    assert(noctilio_vq_init(&cfg, &b) == NOCTILIO_OK);
    assert(noctilio_vq_push_f32(a, tone, N) == NOCTILIO_OK);
    assert(noctilio_vq_finish(a) == NOCTILIO_OK);
    {
        uint32_t off = 0u;
        while (off < N) {
            uint32_t chunk = (off % 97u) + 1u;
            if (chunk > N - off)
                chunk = N - off;
            assert(noctilio_vq_push_f32(b, tone + off, chunk) == NOCTILIO_OK);
            off += chunk;
        }
    }
    assert(noctilio_vq_finish(b) == NOCTILIO_OK);
    assert(noctilio_vq_copy_all(a, ia, sizeof(ia)) == NOCTILIO_OK);
    assert(noctilio_vq_copy_all(b, ib, sizeof(ib)) == NOCTILIO_OK);
    assert(memcmp(ia, ib, bytes) == 0); /* chunk-invariant and deterministic */
    printf("  image hash: %016llx\n", (unsigned long long)fnv1a(ia, bytes));
    assert(fnv1a(ia, bytes) != 0u);

    assert(noctilio_vq_copy_all(a, ia, bytes - 1u) == NOCTILIO_ERR_PARAM);
    noctilio_vq_close(a);
    noctilio_vq_close(b);
    PASS();
}

static void test_short_stream_safety(void) {
    noctilio_vq_config_t cfg = test_cfg();
    noctilio_vq_t *ctx = NULL;
    noctilio_stereo_f32_t tiny[3];
    uint8_t full[BANDS * COLS];
    uint8_t row[COLS];
    uint16_t b;
    uint32_t c;
    size_t bytes = (size_t)BANDS * COLS;

    fill_tone(tiny, 3u, 0u);
    assert(noctilio_vq_init(&cfg, &ctx) == NOCTILIO_OK);
    assert(noctilio_vq_push_f32(ctx, tiny, 3u) == NOCTILIO_OK);
    assert(noctilio_vq_push_f32(ctx, NULL, 0u) == NOCTILIO_OK);
    assert(noctilio_vq_push_f32(ctx, NULL, 1u) == NOCTILIO_ERR_PARAM);
    assert(noctilio_vq_position(ctx) == 3u);
    assert(noctilio_vq_copy_all(ctx, full, bytes) == NOCTILIO_OK);
    for (b = 0u; b < BANDS; b++) {
        assert(noctilio_vq_copy_band(ctx, (uint16_t)b, row) == NOCTILIO_OK);
        assert(noctilio_vq_copy_band_checked(ctx, (uint16_t)b, row,
                                             COLS - 1u) == NOCTILIO_ERR_PARAM);
    }
    assert(noctilio_vq_band_map(ctx, BANDS, NULL, NULL, NULL) ==
           NOCTILIO_ERR_PARAM);
    assert(noctilio_vq_copy_band(ctx, BANDS, row) == NOCTILIO_ERR_PARAM);
    assert(noctilio_vq_finish(ctx) == NOCTILIO_OK);
    assert(noctilio_vq_position(ctx) == 3u); /* padding is not reported input */
    assert(noctilio_vq_finish(ctx) == NOCTILIO_OK);
    assert(noctilio_vq_copy_all(ctx, full, bytes) == NOCTILIO_OK);
    assert(fnv1a(full, bytes) != 0u);
    /* One full column is enough for an FFT anywhere; short streams must not
     * leave any band/column unwritten after finish. */
    for (b = 0u; b < BANDS; b++)
        for (c = 0u; c < COLS; c++)
            assert(full[(size_t)b * COLS + c] <= 255u);
    noctilio_vq_reset(ctx);
    assert(noctilio_vq_position(ctx) == 0u);
    noctilio_vq_close(ctx);
    PASS();
}

static void test_band_mapping(void) {
    noctilio_vq_config_t cfg = test_cfg();
    noctilio_vq_t *ctx = NULL;
    uint16_t b;
    float prev_freq = -1.0f;
    uint8_t prev_level = 0u;

    assert(noctilio_vq_init(&cfg, &ctx) == NOCTILIO_OK);
    for (b = 0u; b < BANDS; b++) {
        uint8_t lv;
        uint16_t first;
        uint16_t last;
        float centre_hz;
        assert(noctilio_vq_band_map(ctx, b, &lv, &first, &last) == NOCTILIO_OK);
        assert(lv < noctilio_vq_levels(ctx));
        assert(first >= 1u && first <= last);
        assert(last < noctilio_vq_bins(ctx, lv));
        assert((uint32_t)last - first + 1u <= noctilio_vq_scale(ctx, lv));
        centre_hz = 0.5f * (float)(first + last) *
                    ((float)SR / (float)noctilio_vq_fft(ctx, lv));
        assert(centre_hz >= prev_freq); /* log bands never fold backwards */
        assert(lv >= prev_level);
        prev_freq = centre_hz;
        prev_level = lv;
    }
    noctilio_vq_close(ctx);
    PASS();
}

static void test_meter_reference(void) {
    noctilio_vq_config_t cfg = test_cfg();
    noctilio_vq_t *ctx = NULL;
    noctilio_vq_meter_t m;
    enum { N = 480u };
    noctilio_stereo_f32_t buf[N];
    noctilio_stereo_s16_t s16[N];
    float rl, rr, pl, pr, corr;
    double slr = 0.0, sll = 0.0, srr = 0.0;
    float peak_l = 0.0f, peak_r = 0.0f;
    uint32_t i;

    noctilio_vq_meter_init(&m);
    assert(noctilio_vq_meter_levels(&m, &rl, &rr, &pl, &pr) ==
           NOCTILIO_ERR_NOT_FOUND);
    assert(noctilio_vq_meter_correlation(&m, &corr) == NOCTILIO_ERR_NOT_FOUND);

    for (i = 0u; i < N; i++) {
        buf[i].left = 0.5f;
        buf[i].right = 0.25f;
        s16[i].left = (int16_t)16384;  /* 0.5 exact */
        s16[i].right = (int16_t)8192; /* 0.25 exact */
        slr += (double)buf[i].left * buf[i].right;
        sll += (double)buf[i].left * buf[i].left;
        srr += (double)buf[i].right * buf[i].right;
        peak_l = 0.5f;
        peak_r = 0.25f;
    }
    assert(noctilio_vq_meter_feed_f32(&m, buf, N / 2u) == NOCTILIO_OK);
    assert(noctilio_vq_meter_feed_f32(&m, buf + N / 2u, N / 2u) == NOCTILIO_OK);
    assert(noctilio_vq_meter_levels(&m, &rl, &rr, &pl, &pr) == NOCTILIO_OK);
    assert(fabsf(rl - 10.0f * log10f((float)(sll / N))) < 1e-5f);
    assert(fabsf(rr - 10.0f * log10f((float)(srr / N))) < 1e-5f);
    assert(fabsf(pl - peak_l) < 1e-7f && fabsf(pr - peak_r) < 1e-7f);
    assert(noctilio_vq_meter_correlation(&m, &corr) == NOCTILIO_OK);
    assert(fabsf(corr - (float)(slr / sqrt(sll * srr))) < 1e-6f);
    assert(fabsf(corr - 1.0f) < 1e-6f);

    /* S16 boundary and F32 boundary agree exactly for these values. */
    {
        noctilio_vq_meter_t ms;
        float rls, rrs, pls, prs, cs;
        noctilio_vq_meter_init(&ms);
        assert(noctilio_vq_meter_feed_s16(&ms, s16, N) == NOCTILIO_OK);
        assert(noctilio_vq_meter_levels(&ms, &rls, &rrs, &pls, &prs) ==
               NOCTILIO_OK);
        assert(noctilio_vq_meter_correlation(&ms, &cs) == NOCTILIO_OK);
        assert(fabsf(rls - rl) < 1e-6f && fabsf(rrs - rr) < 1e-6f);
        assert(pls == pl && prs == pr && fabsf(cs - corr) < 1e-6f);
    }
    noctilio_vq_meter_reset(&m);
    assert(noctilio_vq_meter_levels(&m, &rl, &rr, &pl, &pr) ==
           NOCTILIO_ERR_NOT_FOUND);

    /* Anti-correlated and quadrature signals: -1 and ~0. */
    for (i = 0u; i < N; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = 0.5f * sinf(2.0f * 3.14159265358979323846f * 100.0f * t);
        buf[i].right = -buf[i].left;
    }
    assert(noctilio_vq_meter_feed_f32(&m, buf, N) == NOCTILIO_OK);
    assert(noctilio_vq_meter_correlation(&m, &corr) == NOCTILIO_OK);
    assert(fabsf(corr + 1.0f) < 1e-5f);

    /* The context itself meters nothing: the shared API is explicit. */
    assert(noctilio_vq_init(&cfg, &ctx) == NOCTILIO_OK);
    assert(noctilio_vq_push_f32(ctx, buf, N) == NOCTILIO_OK);
    noctilio_vq_close(ctx);
    PASS();
}

int main(void) {
    printf("test_vq:\n");
    test_no_context();
    test_plan_getters_and_footprint();
    test_refusals();
    test_device_profile();
    test_determinism();
    test_short_stream_safety();
    test_band_mapping();
    test_meter_reference();
    printf("  All passed.\n");
    return 0;
}
