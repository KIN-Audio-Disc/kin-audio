/**
 * @file test_simd_parity.c
 * @brief Differential SIMD test: active backend vs the scalar reference.
 *
 * The build compiles exactly ONE SIMD backend into libnoctilio
 * (NOCTILIO_SIMD_<backend>, selected via CMake). This test runs identical
 * pseudorandom multi-frame input through the public API — which dispatches
 * to whichever backend is compiled — AND through symbol-renamed copies of
 * the scalar backend, then compares the results sample by sample.
 *
 * The scalar backend is the portable reference: when NOCTILIO_SIMD=scalar
 * this compares the scalar backend to itself and passes trivially; in the
 * neon/sse/mve builds it is the real differential check that catches
 * interleaved-layout bugs (the whole reason the scalar reference exists).
 *
 * ── THE TOLERANCE CONTRACT (worklist P1.4) ─────────────────────────────
 * This test used to allow 1e-6 (f32) and ±1 LSB (s16) for EVERY kernel,
 * which quietly papered over kernels that are in fact bit-exact and left a
 * reader unable to tell a real 1-ulp regression from the expected bound.
 * The policy is now per kernel AND per backend, with the reason in the
 * failure message and the measured deviation in the transcript:
 *
 *   EXACT (asserted equal, not "close"):
 *     gain        one IEEE multiply per lane, same operand order, both paths
 *     gain_ramp   scalar in every backend (per-lane ramps would split a
 *                 frame's channels — see src/platform/dsp_kernels.c)
 *     pan         shared gain computation, one multiply per lane
 *     balance     shared gain computation, one multiply per lane
 *     s16_to_f32  int->float widen and *2^-15 are both exact in f32
 *     mix         exact on scalar and SSE: the SSE shim is
 *                 _mm_add_ps(_mm_mul_ps, _mm_mul_ps) — the scalar order
 *     f32_to_s16  exact on EVERY backend: all four round to nearest, ties
 *                 to even (SSE _mm_cvtps_epi32, NEON FRINTN, MVE and the
 *                 scalar path the IEEE magic add/sub) and scale by the
 *                 same 32768
 *
 *   BOUNDED, by construction (not by sloppiness):
 *     mix         NEON/MVE use a FUSED multiply-add (vmlaq_f32/vfmaq_f32):
 *                 one rounding where the scalar path rounds twice. Measured
 *                 1.19e-07 on [-1,1] inputs; bound 1e-6. NOTE: the original
 *                 mix cases were all power-of-two gains, whose products are
 *                 exact in f32 — so the fused path looked identical and the
 *                 case was near-vacuous. Non-representable gains were added
 *                 for that reason.
 *
 * f32_to_s16 is held to ZERO tolerance (bit-equal), not "±1 LSB": the
 * encoder's float->int narrowing is round-to-nearest-even on all four
 * backends, so the bytes an encode produces must not depend on the
 * build's SIMD backend (repo determinism rule). It used to be "±1 LSB"
 * because SSE rounded to nearest while the scalar reference truncated —
 * that difference made the encoded WAV bytes backend-dependent.
 *
 * Every kernel reports its measured maximum deviation in the transcript, so
 * a regression shows up as a number that grew, not just a pass/fail.
 *
 * The renamed scalar copies are compiled by the "noc_ref_scalar" OBJECT
 * library in tests/CMakeLists.txt from the very same source file
 * (src/platform/scalar/dsp_backend.c) with each of the seven symbols
 * renamed via -D defines, so they coexist with the active backend's symbols.
 *
 * Every entry point is run on 128 frames (many full vector iterations) and
 * on 67 frames (3 vector iterations + a 3-frame scalar tail), so both the
 * vector paths and the tails are exercised.
 */

#include "noctilio/noctilio.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Scalar reference entry points (renamed copies, see above) ────────── */

extern void ref_noctilio__gain_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                               uint32_t frames, float gain);
extern void ref_noctilio__gain_ramp_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                                    uint32_t frames,
                                                    float gain_start,
                                                    float gain_end);
extern void ref_noctilio__pan_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                              uint32_t frames, float pan);
extern void ref_noctilio__balance_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                                  uint32_t frames, float balance);
extern void ref_noctilio__mix_stereo_f32_simd(noctilio_stereo_f32_t *dst,
                                              const noctilio_stereo_f32_t *a,
                                              float gain_a,
                                              const noctilio_stereo_f32_t *b,
                                              float gain_b, uint32_t frames);
extern void ref_noctilio__s16_to_f32_simd(noctilio_stereo_f32_t *dst,
                                          const noctilio_stereo_s16_t *src,
                                          uint32_t frames);
extern void ref_noctilio__f32_to_s16_simd(noctilio_stereo_s16_t *dst,
                                          const noctilio_stereo_f32_t *src,
                                          uint32_t frames);

/* ── Frame counts ─────────────────────────────────────────────────────── */

#define N_VEC 128u /* many full vector iterations (multiple of 4) */
#define N_TAIL 67u /* 3 vector iterations + 3-frame scalar tail */
#define MAX_N 128u

/* ── Deterministic pseudorandom input ─────────────────────────────────── */

static uint32_t g_rng = 0x9E3779B9u;

static uint32_t rng_next(void) {
    g_rng = g_rng * 1664525u + 1013904223u;
    return g_rng;
}

static float frand(float lo, float hi) {
    const float u = (float)(rng_next() >> 8) / 16777216.0f; /* [0, 1) */
    return lo + (hi - lo) * u;
}

/* Distinct L/R value ranges so a swapped-channel bug cannot hide. */
static void fill_f32(noctilio_stereo_f32_t *b, uint32_t n, float lo, float hi) {
    for (uint32_t i = 0; i < n; i++) {
        b[i].left  = frand(lo, hi);
        b[i].right = frand(lo * 0.75f, hi * 0.75f);
    }
}

static void fill_s16(noctilio_stereo_s16_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        b[i].left  = (int16_t)(rng_next() >> 16);
        b[i].right = (int16_t)(rng_next() >> 16);
    }
}

/* ── Comparison helpers ───────────────────────────────────────────────── */

static int g_mismatches = 0;

/* Report: measured worst deviation per kernel, printed at the end. */
typedef struct {
    const char *tag;
    double worst;
    const char *policy; /* "EXACT" or "bounded: ..." */
} kernel_report_t;

static kernel_report_t g_report[8];
static int g_report_n = 0;

static kernel_report_t *report_for(const char *tag, const char *policy) {
    for (int i = 0; i < g_report_n; i++) {
        if (strcmp(g_report[i].tag, tag) == 0)
            return &g_report[i];
    }
    kernel_report_t *r = &g_report[g_report_n++];
    r->tag = tag;
    r->worst = 0.0;
    r->policy = policy;
    return r;
}

static void note_worst(const char *tag, const char *policy, double dev) {
    kernel_report_t *r = report_for(tag, policy);
    if (dev > r->worst)
        r->worst = dev;
}

static void mismatch_f32(const char *tag, const char *policy, uint32_t n,
                         uint32_t i, float a_l, float a_r, float b_l,
                         float b_r, float eps) {
    printf("  MISMATCH [%s] frames=%u policy=%s (tolerance %.3g):\n"
           "    frame %u: L %.9g vs %.9g (diff %.3g) | R %.9g vs %.9g "
           "(diff %.3g)\n",
           tag, n, policy, (double)eps, i, (double)a_l, (double)b_l,
           (double)fabsf(a_l - b_l), (double)a_r, (double)b_r,
           (double)fabsf(a_r - b_r));
    g_mismatches++;
}

/* eps == 0.0f means EXACT: value equality, so ±0.0 passes and any real
 * deviation (however small) fails. */
static void cmp_f32(const noctilio_stereo_f32_t *a,
                    const noctilio_stereo_f32_t *b, uint32_t n,
                    const char *tag, const char *policy, float eps) {
    for (uint32_t i = 0; i < n; i++) {
        const float dl = fabsf(a[i].left - b[i].left);
        const float dr = fabsf(a[i].right - b[i].right);
        note_worst(tag, policy, (double)(dl > dr ? dl : dr));
        if ((eps == 0.0f && (a[i].left != b[i].left || a[i].right != b[i].right)) ||
            dl > eps || dr > eps) {
            mismatch_f32(tag, policy, n, i, a[i].left, a[i].right, b[i].left,
                         b[i].right, eps);
            return;
        }
    }
}

static void cmp_s16(const noctilio_stereo_s16_t *a,
                    const noctilio_stereo_s16_t *b, uint32_t n,
                    const char *tag, const char *policy, int max_lsb) {
    for (uint32_t i = 0; i < n; i++) {
        const int dl = abs((int)a[i].left - (int)b[i].left);
        const int dr = abs((int)a[i].right - (int)b[i].right);
        note_worst(tag, policy, (double)(dl > dr ? dl : dr));
        if (dl > max_lsb || dr > max_lsb) {
            printf("  MISMATCH [%s] frames=%u policy=%s (tolerance %+d LSB):\n"
                   "    frame %u: L %d vs %d (diff %d) | R %d vs %d (diff %d)\n",
                   tag, n, policy, max_lsb, i, (int)a[i].left, (int)b[i].left, dl,
                   (int)a[i].right, (int)b[i].right, dr);
            g_mismatches++;
            return;
        }
    }
}

/* ── The per-kernel policy ────────────────────────────────────────────── */

#define POLICY_EXACT "EXACT (bit-equal; same operation order in both paths)"

/* mix: the NEON/MVE shims use a FUSED multiply-add (vmlaq_f32 /
 * vfmaq_f32), one rounding instead of the scalar path's two. The SSE shim
 * is _mm_add_ps(_mm_mul_ps, _mm_mul_ps) — two roundings, exactly the scalar
 * order, so it is bit-equal. */
#if defined(NOCTILIO_SIMD_neon) || defined(NOCTILIO_SIMD_mve)
#define POLICY_MIX "bounded 1e-6 (fused multiply-add: one rounding, not two)"
#else
#define POLICY_MIX POLICY_EXACT
#endif

/* f32_to_s16: EVERY backend now rounds to nearest, TIES TO EVEN, with the
 * same scale (clamp to [-1, 32767/32768], then x32768), so the vector path,
 * the scalar tail and the reference are bit-equal on all four backends.
 * (Before the fix, SSE's _mm_cvtps_epi32 rounded while the scalar
 * reference TRUNCATED — the encoded WAV bytes differed by 1 LSB between
 * the SSE build and the scalar/NEON/MVE builds.) */
#define POLICY_F32_TO_S16 POLICY_EXACT

/* ── Per-function differential tests ──────────────────────────────────── */

static void run_gain_parity(void) {
    static const float gains[] = { 0.0f, 0.5f, 1.7f, -0.25f, 1.0f };
    noctilio_stereo_f32_t in[MAX_N], a[MAX_N], b[MAX_N];

    for (size_t t = 0; t < sizeof(gains) / sizeof(gains[0]); t++) {
        for (uint32_t nidx = 0; nidx < 2; nidx++) {
            const uint32_t n = (nidx == 0) ? N_VEC : N_TAIL;
            fill_f32(in, n, -1.0f, 1.0f);
            memcpy(a, in, n * sizeof(in[0]));
            memcpy(b, in, n * sizeof(in[0]));
            noctilio_gain_stereo_f32(a, n, gains[t]);
            ref_noctilio__gain_stereo_f32_simd(b, n, gains[t]);
            cmp_f32(a, b, n, "gain", POLICY_EXACT, 0.0f);
        }
    }
}

static void run_gain_ramp_parity(void) {
    static const struct {
        float start, end;
    } ramps[] = { { 0.0f, 1.0f }, { 1.0f, 0.0f }, { 0.5f, 0.5f }, { 1.0f, 0.25f } };
    noctilio_stereo_f32_t in[MAX_N], a[MAX_N], b[MAX_N];

    for (size_t t = 0; t < sizeof(ramps) / sizeof(ramps[0]); t++) {
        for (uint32_t nidx = 0; nidx < 2; nidx++) {
            const uint32_t n = (nidx == 0) ? N_VEC : N_TAIL;
            fill_f32(in, n, -1.0f, 1.0f);
            memcpy(a, in, n * sizeof(in[0]));
            memcpy(b, in, n * sizeof(in[0]));
            noctilio_gain_ramp_stereo_f32(a, n, ramps[t].start, ramps[t].end);
            ref_noctilio__gain_ramp_stereo_f32_simd(b, n, ramps[t].start,
                                                    ramps[t].end);
            cmp_f32(a, b, n, "gain_ramp", POLICY_EXACT, 0.0f);
        }
    }
}

static void run_pan_parity(void) {
    static const float pans[] = { -1.0f, -0.5f, 0.0f, 0.3f, 1.0f };
    noctilio_stereo_f32_t in[MAX_N], a[MAX_N], b[MAX_N];

    for (size_t t = 0; t < sizeof(pans) / sizeof(pans[0]); t++) {
        for (uint32_t nidx = 0; nidx < 2; nidx++) {
            const uint32_t n = (nidx == 0) ? N_VEC : N_TAIL;
            fill_f32(in, n, -1.0f, 1.0f);
            memcpy(a, in, n * sizeof(in[0]));
            memcpy(b, in, n * sizeof(in[0]));
            noctilio_pan_stereo_f32(a, n, pans[t]);
            ref_noctilio__pan_stereo_f32_simd(b, n, pans[t]);
            cmp_f32(a, b, n, "pan", POLICY_EXACT, 0.0f);
        }
    }
}

static void run_balance_parity(void) {
    /* Include out-of-range values: the [-1, 1] clamp must agree too. */
    static const float balances[] = { -1.0f, -0.5f, 0.0f, 0.5f, 1.0f, 2.0f, -2.0f };
    noctilio_stereo_f32_t in[MAX_N], a[MAX_N], b[MAX_N];

    for (size_t t = 0; t < sizeof(balances) / sizeof(balances[0]); t++) {
        for (uint32_t nidx = 0; nidx < 2; nidx++) {
            const uint32_t n = (nidx == 0) ? N_VEC : N_TAIL;
            fill_f32(in, n, -1.0f, 1.0f);
            memcpy(a, in, n * sizeof(in[0]));
            memcpy(b, in, n * sizeof(in[0]));
            noctilio_balance_stereo_f32(a, n, balances[t]);
            ref_noctilio__balance_stereo_f32_simd(b, n, balances[t]);
            cmp_f32(a, b, n, "balance", POLICY_EXACT, 0.0f);
        }
    }
}

static void run_mix_parity(void) {
    static const struct {
        float ga, gb;
    } gains[] = {
        /* Power-of-two gains are exact in f32, so they cannot tell a fused
         * multiply-add from two separate roundings — the first four cases
         * are the historical set and are almost vacuous for mix. The rest
         * carry non-representable products so the FMA difference (if the
         * backend has one) is actually exercised. */
        { 0.5f, -0.25f }, { 1.0f, 0.0f }, { 0.0f, 1.0f }, { -1.0f, 1.0f },
        { 0.3f, 0.7f }, { 1.234f, -0.9f }, { 0.1f, 0.9f }, { -0.37f, 0.61f } };
    noctilio_stereo_f32_t in1[MAX_N], in2[MAX_N], a[MAX_N], b[MAX_N];

    for (size_t t = 0; t < sizeof(gains) / sizeof(gains[0]); t++) {
        for (uint32_t nidx = 0; nidx < 2; nidx++) {
            const uint32_t n = (nidx == 0) ? N_VEC : N_TAIL;
            fill_f32(in1, n, -1.0f, 1.0f);
            fill_f32(in2, n, -1.0f, 1.0f);
            memset(a, 0, n * sizeof(a[0]));
            memset(b, 0, n * sizeof(b[0]));
            noctilio_mix_stereo_f32(a, in1, gains[t].ga, in2, gains[t].gb, n);
            ref_noctilio__mix_stereo_f32_simd(b, in1, gains[t].ga, in2,
                                              gains[t].gb, n);
            cmp_f32(a, b, n, "mix", POLICY_MIX,
                    strcmp(POLICY_MIX, POLICY_EXACT) == 0 ? 0.0f : 1e-6f);
        }
    }
}

static void run_s16_to_f32_parity(void) {
    noctilio_stereo_s16_t src[MAX_N];
    noctilio_stereo_f32_t a[MAX_N], b[MAX_N];

    for (uint32_t nidx = 0; nidx < 2; nidx++) {
        const uint32_t n = (nidx == 0) ? N_VEC : N_TAIL;
        fill_s16(src, n);
        noctilio_s16_to_f32(a, src, n);
        ref_noctilio__s16_to_f32_simd(b, src, n);
        cmp_f32(a, b, n, "s16_to_f32", POLICY_EXACT, 0.0f);
    }
}

static void run_f32_to_s16_parity(void) {
    /* Values outside [-1, 1] on purpose: the clamp path must agree. */
    noctilio_stereo_f32_t src[MAX_N];
    noctilio_stereo_s16_t a[MAX_N], b[MAX_N];

    for (uint32_t nidx = 0; nidx < 2; nidx++) {
        const uint32_t n = (nidx == 0) ? N_VEC : N_TAIL;
        fill_f32(src, n, -2.0f, 2.0f);
        noctilio_f32_to_s16(a, src, n);
        ref_noctilio__f32_to_s16_simd(b, src, n);
        cmp_s16(a, b, n, "f32_to_s16", POLICY_F32_TO_S16, 0);
    }
}

/* ── main ─────────────────────────────────────────────────────────────── */

int main(void) {
#if defined(NOCTILIO_SIMD_neon)
    const char *backend = "neon (arm64)";
#elif defined(NOCTILIO_SIMD_sse)
    const char *backend = "sse (x86_64)";
#elif defined(NOCTILIO_SIMD_mve)
    const char *backend = "mve (cross-compiled; not run on host)";
#else
    const char *backend = "scalar (reference, self-comparison)";
#endif
    printf("test_simd_parity — active backend: %s\n", backend);

    run_gain_parity();
    run_gain_ramp_parity();
    run_pan_parity();
    run_balance_parity();
    run_mix_parity();
    run_s16_to_f32_parity();
    run_f32_to_s16_parity();

    /* One line per kernel: the measured worst deviation and the policy it is
     * held to. A regression shows as a number that grew. */
    printf("  kernel         worst deviation   policy\n");
    for (int i = 0; i < g_report_n; i++) {
        printf("  %-14s %-17.6g %s\n", g_report[i].tag, g_report[i].worst,
               g_report[i].policy);
    }

    if (g_mismatches != 0) {
        printf("  FAILED: %d mismatch(es) between active backend (%s) and the "
               "scalar reference; see the policy on each line above — an "
               "EXACT kernel must be bit-equal, the bounded kernels carry "
               "their stated tolerance.\n",
               g_mismatches, backend);
        return 1;
    }
    printf("  All parity checks passed.\n");
    return 0;
}
