/**
 * @file vq_bench.c
 * @brief HOST-ONLY cost and footprint probe for the variable-Q core.
 *
 * This is NOT a device benchmark. Every wall-clock number comes from the
 * host's CLOCK_MONOTONIC at whatever clock speed the host happens to run;
 * no figure here is an ARM cycle count, a Cortex-M55 timing, or a real-time
 * guarantee. The useful, target-independent outputs are the exact plan,
 * the exact requested-byte footprint, and the hash of the u8 image (which
 * must be identical on every target for the same config and samples).
 *
 * `--smoke` runs one tiny config and exits: that is the CTest entry, and it
 * asserts nothing about timing. No argument runs the two representative
 * configs plus the worst-case footprint arithmetic.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

/* clock_gettime + CLOCK_MONOTONIC are POSIX, not C11: request them before
 * any system header, and include the header that declares them. The host
 * gate refused this file on Linux CI while macOS happened to expose them
 * transitively. This is a build fix; no timing claim or benchmark changes. */
#define _POSIX_C_SOURCE 199309L

#include "noctilio/noctilio_vq.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <time.h>

#define CHUNK 4096u

static uint64_t mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0u;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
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

static uint32_t lcg = 0x13579bdfu;
static float noise(void) {
    lcg = lcg * 1664525u + 1013904223u;
    return (float)((lcg >> 8) & 0xffffu) / 65535.0f - 0.5f;
}

static void gen(noctilio_stereo_f32_t *out, uint32_t frames, uint32_t offset) {
    uint32_t i;
    for (i = 0u; i < frames; i++) {
        uint32_t n = offset + i;
        float t = (float)n / 48000.0f;
        float s = 0.5f * sinf(2.0f * 3.14159265358979323846f * 220.0f * t) +
                  0.02f * noise();
        out[i].left = s;
        out[i].right = 0.5f * s + 0.01f * noise();
    }
}

static void print_plan(const noctilio_vq_config_t *cfg,
                       const noctilio_vq_plan_t *plan) {
    uint8_t lv;
    printf("  config    : sr=%u bands=%u columns=%u min=%.1fHz max=%.1fHz "
           "q=%.2f budget=%" PRIu64 "\n",
           cfg->sample_rate, cfg->bands, cfg->columns, cfg->min_hz,
           cfg->max_hz, cfg->q, cfg->sram_budget_bytes);
    printf("  plan      : levels=%u fft=[", plan->levels);
    for (lv = 0u; lv < plan->levels; lv++)
        printf("%s%u", lv ? "," : "", plan->fft[lv]);
    printf("] hop=[");
    for (lv = 0u; lv < plan->levels; lv++)
        printf("%s%u", lv ? "," : "", plan->hop[lv]);
    printf("] bins=[");
    for (lv = 0u; lv < plan->levels; lv++)
        printf("%s%u", lv ? "," : "", plan->bins[lv]);
    printf("] scale=[");
    for (lv = 0u; lv < plan->levels; lv++)
        printf("%s%u", lv ? "," : "", plan->scale[lv]);
    printf("]\n");
}

static int run(const char *name, noctilio_vq_config_t cfg, uint32_t frames) {
    noctilio_vq_plan_t plan;
    noctilio_vq_footprint_t fp;
    noctilio_vq_t *ctx = NULL;
    noctilio_stereo_f32_t *buf;
    uint8_t *image;
    uint64_t t0, push_ns, t1, finish_ns;
    uint32_t done = 0u;
    size_t bytes;
    int rc = 1;

    if (noctilio_vq_plan_of(&cfg, &plan) != NOCTILIO_OK ||
        noctilio_vq_footprint(&cfg, &fp) != NOCTILIO_OK) {
        fprintf(stderr, "  %s: config refused\n", name);
        return 1;
    }
    lcg = 0x13579bdfu; /* image hash independent of which configs ran before */
    buf = (noctilio_stereo_f32_t *)malloc((size_t)CHUNK * sizeof(*buf));
    bytes = (size_t)cfg.bands * cfg.columns;
    image = (uint8_t *)malloc(bytes);
    if (!buf || !image)
        goto done;

    printf("\n== %s (HOST ONLY) ==\n", name);
    print_plan(&cfg, &plan);
    printf("  footprint : total=%" PRIu64 " B (context=%" PRIu64
           ", band_map=%" PRIu64 ", values=%" PRIu64 ", per_level=%" PRIu64
           ") requested host heap at init\n",
           fp.total_bytes, fp.context_bytes, fp.band_map_bytes,
           fp.values_bytes, fp.per_level_bytes);

    if (noctilio_vq_init(&cfg, &ctx) != NOCTILIO_OK)
        goto done;

    t0 = mono_ns();
    while (done < frames) {
        uint32_t n = CHUNK;
        if (n > frames - done)
            n = frames - done;
        gen(buf, n, done);
        if (noctilio_vq_push_f32(ctx, buf, n) != NOCTILIO_OK)
            goto done;
        done += n;
    }
    push_ns = mono_ns() - t0;
    t1 = mono_ns();
    if (noctilio_vq_finish(ctx) != NOCTILIO_OK)
        goto done;
    finish_ns = mono_ns() - t1;
    if (noctilio_vq_copy_all(ctx, image, bytes) != NOCTILIO_OK)
        goto done;

    printf("  push      : %u frames, wall %.2f ms => %.0f frames/s "
           "(%.2fx realtime, HOST ONLY)\n",
           frames, (double)push_ns / 1e6,
           (double)frames * 1e9 / (double)(push_ns ? push_ns : 1u),
           (double)frames * (double)1000000000 /
               ((double)(push_ns ? push_ns : 1u) * (double)cfg.sample_rate));
    {
        uint32_t fill = plan.levels
                            ? (cfg.columns - 1u) * plan.hop[0] + plan.fft[0]
                            : 0u;
        printf("  finish    : wall %.2f ms (zero-pad to %u frames, HOST ONLY)\n",
               (double)finish_ns / 1e6, fill);
    }
    printf("  output    : %u bands x %u columns = %zu bytes, "
           "fnv1a=%016" PRIx64 "\n",
           cfg.bands, cfg.columns, bytes, fnv1a(image, bytes));
    rc = 0;

done:
    noctilio_vq_close(ctx);
    free(image);
    free(buf);
    return rc;
}

/** Worst allowed config: footprint only, never analysed on the host. */
static void worst_footprint(void) {
    noctilio_vq_config_t cfg;
    noctilio_vq_plan_t plan;
    noctilio_vq_footprint_t fp;
    noctilio_vq_diagnostics_t diag;

    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = 192000u;
    cfg.bands = NOCTILIO_VQ_MAX_BANDS;
    cfg.columns = NOCTILIO_VQ_MAX_COLUMNS;
    cfg.min_hz = 20.0f;
    cfg.max_hz = 96000.0f;
    cfg.q = 4.0f;
    if (noctilio_vq_plan_of(&cfg, &plan) != NOCTILIO_OK ||
        noctilio_vq_footprint(&cfg, &fp) != NOCTILIO_OK)
        return;
    printf("\n== worst allowed config (footprint only, no analysis) ==\n");
    print_plan(&cfg, &plan);
    printf("  footprint : %" PRIu64 " B total = context %" PRIu64
           " + band_map %" PRIu64 " + values %" PRIu64
           " + per_level %" PRIu64 "\n",
           fp.total_bytes, fp.context_bytes, fp.band_map_bytes,
           fp.values_bytes, fp.per_level_bytes);

    /* Deterministic budget refusal proof, with no allocation at all. */
    cfg.sram_budget_bytes = fp.total_bytes - 1u;
    printf("  budget    : %" PRIu64 " B -> %s (footprint refused, %s)\n",
           cfg.sram_budget_bytes,
           noctilio_vq_footprint(&cfg, &fp) == NOCTILIO_OK ? "accepted"
                                                           : "refused",
           noctilio_vq_validate(&cfg, &diag) == NOCTILIO_OK
               ? "ok"
               : noctilio_vq_refusal_name(diag.refusal));
}

int main(int argc, char **argv) {
    printf("variable-Q host benchmark — HOST-ONLY wall clock; these numbers "
           "are NOT device cycles or device RAM.\n");
    if (argc > 1 && strcmp(argv[1], "--smoke") == 0) {
        noctilio_vq_config_t c;
        memset(&c, 0, sizeof(c));
        c.sample_rate = 48000u;
        c.bands = 32u;
        c.columns = 8u;
        c.min_hz = 40.0f;
        c.max_hz = 10000.0f;
        c.q = 2.0f;
        return run("smoke", c, 3000u);
    }
    {
        noctilio_vq_config_t a;
        memset(&a, 0, sizeof(a));
        a.sample_rate = 22050u;
        a.bands = 512u;
        a.columns = 512u;
        a.min_hz = 40.0f;
        a.max_hz = 10000.0f;
        a.q = 2.0f;
        if (run("A desktop 22k/512x512", a, 263040u) != 0)
            return 1;
    }
    {
        noctilio_vq_config_t b;
        memset(&b, 0, sizeof(b));
        b.sample_rate = 48000u;
        b.bands = 256u;
        b.columns = 32u;
        b.min_hz = 40.0f;
        b.max_hz = 10000.0f;
        b.q = 2.0f;
        if (run("B narrow 48k/256x32", b, 36096u) != 0)
            return 1;
    }
    {
        noctilio_vq_config_t d = noc_vq_device_config(48000u, 240u, 240u);
        noctilio_vq_plan_t dp;
        uint32_t frames = 0u;
        if (noctilio_vq_plan_of(&d, &dp) != NOCTILIO_OK)
            return 1;
        frames = (d.columns - 1u) * dp.hop[0] + dp.fft[0];
        if (run("device 22k/128x128 (60 KiB budget)", d, frames) != 0)
            return 1;
    }
    worst_footprint();
    return 0;
}
