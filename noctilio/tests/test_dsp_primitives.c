/**
 * @file test_dsp_primitives.c
 * @brief Consolidated tests for the DSP backend entry points: gain,
 * gain-ramp, pan, balance, mix, and s16 <-> f32 format conversion.
 *
 * Consolidates the former test_gain.c, test_pan.c, test_format.c and
 * test_mix.c with zero assertions lost. Every case runs at 68 frames (many
 * full 4-float SIMD vector iterations) AND 67 frames (vector path plus a
 * 3-frame scalar tail), asserting real per-frame values — including the tail
 * frames — so the vector path and the scalar tail are both verified. (The
 * ADR lesson: a test that never enters the vector path cannot validate a
 * vector implementation.)
 *
 * Order: gain / gain-ramp, pan, balance, mix, s16 <-> f32 round trip.
 */

#include "noctilio/noctilio.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define PASS() printf("  PASS: %s\n", __func__)

#define N_VEC 68u  /* many full vector iterations (multiple of 4) */
#define N_TAIL 67u /* vector path + 3-frame scalar tail */
#define MAX_N 68u

static const uint32_t k_lengths[] = { N_VEC, N_TAIL };

/* ── Gain ─────────────────────────────────────────────────────────────── */

static void fill_ones_n(noctilio_stereo_f32_t *buf, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        buf[i].left = 1.0f;
        buf[i].right = 1.0f;
    }
}

static void test_gain_stereo_zero(void) {
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        fill_ones_n(buf, n);
        noctilio_gain_stereo_f32(buf, n, 0.0f);

        for (uint32_t i = 0; i < n; i++) {
            assert(fabsf(buf[i].left) < 1e-6f);
            assert(fabsf(buf[i].right) < 1e-6f);
        }
    }
    PASS();
}

static void test_gain_stereo_unity(void) {
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        noctilio_stereo_f32_t orig[MAX_N];

        for (uint32_t i = 0; i < n; i++) {
            buf[i].left = 0.1f * (float)(i + 1);
            buf[i].right = -0.05f * (float)(i + 1);
        }
        for (uint32_t i = 0; i < n; i++)
            orig[i] = buf[i];

        noctilio_gain_stereo_f32(buf, n, 1.0f);

        for (uint32_t i = 0; i < n; i++) {
            assert(fabsf(buf[i].left - orig[i].left) < 1e-6f);
            assert(fabsf(buf[i].right - orig[i].right) < 1e-6f);
        }
    }
    PASS();
}

static void test_gain_stereo_amplify(void) {
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        for (uint32_t i = 0; i < n; i++) {
            buf[i].left = 0.5f;
            buf[i].right = 0.25f;
        }
        noctilio_gain_stereo_f32(buf, n, 2.0f);

        for (uint32_t i = 0; i < n; i++) {
            assert(fabsf(buf[i].left - 1.0f) < 1e-6f);
            assert(fabsf(buf[i].right - 0.5f) < 1e-6f);
        }
    }
    PASS();
}

static void test_gain_ramp(void) {
    /* Ramp 0 -> 1 over n frames: gain(frame k) = k / (n - 1). */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        fill_ones_n(buf, n);
        noctilio_gain_ramp_stereo_f32(buf, n, 0.0f, 1.0f);

        assert(fabsf(buf[0].left) < 0.01f);
        assert(fabsf(buf[0].right) < 0.01f);
        assert(fabsf(buf[n / 2].left - 0.5f) < 0.03f);
        assert(fabsf(buf[n - 1].left - 1.0f) < 0.01f);
        for (uint32_t i = 1; i < n; i++) {
            assert(buf[i].left > buf[i - 1].left);
            assert(buf[i].right > buf[i - 1].right);
        }
    }
    PASS();
}

static void test_gain_ramp_down(void) {
    /* Ramp 1 -> 0; both channels of every frame must share the same gain. */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        fill_ones_n(buf, n);
        noctilio_gain_ramp_stereo_f32(buf, n, 1.0f, 0.0f);

        assert(fabsf(buf[0].left - 1.0f) < 0.01f);
        assert(fabsf(buf[n - 1].left) < 0.01f);
        for (uint32_t i = 0; i < n; i++) {
            /* Left and right of the SAME frame must receive the SAME gain —
             * a per-lane ramp applied to interleaved [L R L R] blocks would
             * split them by one step. */
            assert(fabsf(buf[i].left - buf[i].right) < 1e-6f);
        }
    }
    PASS();
}

/* ── Pan (equal-power law, mono sources) ──────────────────────────────── */

#define PAN_TOL 0.01f

static void check_all_n(noctilio_stereo_f32_t *buf, uint32_t n, float l, float r) {
    for (uint32_t i = 0; i < n; i++) {
        assert(fabsf(buf[i].left - l) < PAN_TOL);
        assert(fabsf(buf[i].right - r) < PAN_TOL);
    }
}

static void test_pan_center(void) {
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        fill_ones_n(buf, n);
        noctilio_pan_stereo_f32(buf, n, 0.0f);

        /* Center: both channels at ~0.707 (-3 dB, equal power) */
        check_all_n(buf, n, 0.707f, 0.707f);
    }
    PASS();
}

static void test_pan_full_left(void) {
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        fill_ones_n(buf, n);
        noctilio_pan_stereo_f32(buf, n, -1.0f);

        /* Full left: left=1.0, right≈0 */
        check_all_n(buf, n, 1.0f, 0.0f);
    }
    PASS();
}

static void test_pan_full_right(void) {
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        fill_ones_n(buf, n);
        noctilio_pan_stereo_f32(buf, n, 1.0f);

        /* Full right: left≈0, right=1.0 */
        check_all_n(buf, n, 0.0f, 1.0f);
    }
    PASS();
}

static void test_pan_constant_power(void) {
    /* Verify equal-power: left^2 + right^2 ≈ 1.0 for all pan values, on
     * every frame (vector path + tail together) */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];

        for (float pan = -1.0f; pan <= 1.0f; pan += 0.1f) {
            fill_ones_n(buf, n);
            noctilio_pan_stereo_f32(buf, n, pan);

            for (uint32_t i = 0; i < n; i++) {
                float power = buf[i].left * buf[i].left + buf[i].right * buf[i].right;
                assert(fabsf(power - 1.0f) < 0.02f);
            }
        }
    }
    PASS();
}

static void test_pan_lane_accuracy(void) {
    /* Distinct L and R values per frame plus an off-centre pan: the two
     * per-channel gains MUST land on the correct interleaved lanes. A
     * planar (time-block) implementation applies left_gain to BOTH channels
     * of frames i, i+1 and right_gain to frames i+2, i+3 — failing here. */
    const float pan = 0.3f;
    const float angle = (pan + 1.0f) * 3.14159265f / 4.0f;
    const float left_gain = cosf(angle);
    const float right_gain = sinf(angle);

    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        noctilio_stereo_f32_t expected[MAX_N];

        for (uint32_t i = 0; i < n; i++) {
            buf[i].left = 0.05f * (float)(i + 1);
            buf[i].right = -0.03f * (float)(i + 1);
            expected[i].left = buf[i].left * left_gain;
            expected[i].right = buf[i].right * right_gain;
        }

        noctilio_pan_stereo_f32(buf, n, pan);

        for (uint32_t i = 0; i < n; i++) {
            assert(fabsf(buf[i].left - expected[i].left) < 1e-5f);
            assert(fabsf(buf[i].right - expected[i].right) < 1e-5f);
        }
    }
    PASS();
}

/* ── Balance (attenuate-only law, stereo material; ADR decision 11) ─────
 * Neither test_gain/test_pan/test_format/test_mix exercised the balance
 * entry point at vector width (only test_gain_staging's narrow buffers and
 * the simd_parity differential did). The same interleaved-layout bug class
 * that broke pan applies here, so balance gets the same lane-accuracy
 * treatment: distinct L/R values on every frame at 68 AND 67 frames. */

static void test_balance_unity_at_centre(void) {
    /* Balance 0 must be a bit-exact passthrough (gain exactly 1.0) — the
     * -6.02 dB regression shape, now at vector width incl. the tail. */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        noctilio_stereo_f32_t orig[MAX_N];
        for (uint32_t i = 0; i < n; i++) {
            buf[i].left = (float)(i % 7) * 0.1f - 0.3f;
            buf[i].right = (float)(i % 11) * 0.05f - 0.25f;
        }
        for (uint32_t i = 0; i < n; i++)
            orig[i] = buf[i];

        noctilio_balance_stereo_f32(buf, n, 0.0f);

        for (uint32_t i = 0; i < n; i++) {
            assert(buf[i].left == orig[i].left);
            assert(buf[i].right == orig[i].right);
        }
    }
    PASS();
}

static void test_balance_lane_accuracy(void) {
    /* +0.5 must halve ONLY the left lane on every frame (vector + tail);
     * -0.5 vice versa. A planar time-block bug would leak the attenuation
     * onto the wrong channel in the vector iterations. */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        noctilio_stereo_f32_t orig[MAX_N];
        for (uint32_t i = 0; i < n; i++) {
            buf[i].left = 0.05f * (float)(i + 1);
            buf[i].right = -0.03f * (float)(i + 1);
        }
        for (uint32_t i = 0; i < n; i++)
            orig[i] = buf[i];

        noctilio_balance_stereo_f32(buf, n, 0.5f);
        for (uint32_t i = 0; i < n; i++) {
            assert(fabsf(buf[i].left - 0.5f * orig[i].left) < 1e-6f);
            assert(buf[i].right == orig[i].right);
        }

        for (uint32_t i = 0; i < n; i++)
            buf[i] = orig[i];
        noctilio_balance_stereo_f32(buf, n, -0.5f);
        for (uint32_t i = 0; i < n; i++) {
            assert(buf[i].left == orig[i].left);
            assert(fabsf(buf[i].right - 0.5f * orig[i].right) < 1e-6f);
        }
    }
    PASS();
}

static void test_balance_extremes_and_clamp(void) {
    /* ±1 mute exactly one channel; out-of-range values clamp to the
     * nearest extreme. Checked on every frame at both lengths. */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t buf[MAX_N];
        noctilio_stereo_f32_t orig[MAX_N];
        for (uint32_t i = 0; i < n; i++) {
            buf[i].left = 0.9f - 0.01f * (float)i;
            buf[i].right = -0.7f + 0.008f * (float)i;
        }
        for (uint32_t i = 0; i < n; i++)
            orig[i] = buf[i];

        /* +1: left muted, right unchanged. */
        noctilio_balance_stereo_f32(buf, n, 1.0f);
        for (uint32_t i = 0; i < n; i++) {
            assert(buf[i].left == 0.0f);
            assert(buf[i].right == orig[i].right);
        }

        /* -1: right muted, left unchanged. */
        for (uint32_t i = 0; i < n; i++)
            buf[i] = orig[i];
        noctilio_balance_stereo_f32(buf, n, -1.0f);
        for (uint32_t i = 0; i < n; i++) {
            assert(buf[i].left == orig[i].left);
            assert(buf[i].right == 0.0f);
        }

        /* Clamp: out-of-range balances behave as the nearest extreme. */
        for (uint32_t i = 0; i < n; i++)
            buf[i] = orig[i];
        noctilio_balance_stereo_f32(buf, n, 2.0f);
        for (uint32_t i = 0; i < n; i++) {
            assert(buf[i].left == 0.0f);
            assert(buf[i].right == orig[i].right);
        }
        for (uint32_t i = 0; i < n; i++)
            buf[i] = orig[i];
        noctilio_balance_stereo_f32(buf, n, -2.0f);
        for (uint32_t i = 0; i < n; i++) {
            assert(buf[i].left == orig[i].left);
            assert(buf[i].right == 0.0f);
        }
    }
    PASS();
}

static void test_balance_attenuate_only(void) {
    /* For every balance in [-1, 1] neither gain may exceed 1.0, and the
     * output must match the analytic law on every frame at both lengths. */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        for (float b = -1.0f; b <= 1.0f; b += 0.05f) {
            noctilio_stereo_f32_t buf[MAX_N];
            for (uint32_t i = 0; i < n; i++) {
                buf[i].left = 0.8f - 0.005f * (float)i;
                buf[i].right = -0.6f + 0.004f * (float)i;
            }
            noctilio_balance_stereo_f32(buf, n, b);

            float lg = (b > 0.0f) ? (1.0f - b) : 1.0f;
            float rg = (b < 0.0f) ? (1.0f + b) : 1.0f;
            assert(lg <= 1.0f && rg <= 1.0f);
            for (uint32_t i = 0; i < n; i++) {
                float in_l = 0.8f - 0.005f * (float)i;
                float in_r = -0.6f + 0.004f * (float)i;
                assert(fabsf(buf[i].left) <= fabsf(in_l) + 1e-6f);
                assert(fabsf(buf[i].right) <= fabsf(in_r) + 1e-6f);
                assert(fabsf(buf[i].left - in_l * lg) < 1e-6f);
                assert(fabsf(buf[i].right - in_r * rg) < 1e-6f);
            }
        }
    }
    PASS();
}

/* ── Mix ────────────────────────────────────────────────────────────────
 * (Verbatim from the former test_mix.c: already at 68 + 67 frames with
 * per-frame scalar-reference checks including the tail.) */

/* Deterministic fill: non-trivial values on both channels. */
static void fill_pat(noctilio_stereo_f32_t *b, uint32_t n, float p, float q) {
    uint32_t i;
    for (i = 0; i < n; i++) {
        b[i].left = p * (float)i - q;
        b[i].right = q * (float)i + p;
    }
}

/* dst[i] = a[i]*ga + b[i]*gb for n frames; checks every frame incl. tail. */
static void check_mix(uint32_t n, float ga, float gb) {
    static noctilio_stereo_f32_t a[68], b[68], dst[68];
    uint32_t i;
    assert(n <= 68u);
    fill_pat(a, n, 0.013f, 0.29f);
    fill_pat(b, n, -0.007f, 0.11f);
    for (i = 0; i < n; i++) {
        dst[i].left = 99.0f;
        dst[i].right = -99.0f;
    }

    noctilio_mix_stereo_f32(dst, a, ga, b, gb, n);

    for (i = 0; i < n; i++) {
        float el = a[i].left * ga + b[i].left * gb;
        float er = a[i].right * ga + b[i].right * gb;
        assert(fabsf(dst[i].left - el) < 1e-5f);
        assert(fabsf(dst[i].right - er) < 1e-5f);
    }
}

static void test_mix_unity(void) {
    /* Unity gains: dst must equal a+b exactly, vector path and tail. */
    check_mix(68u, 1.0f, 1.0f); /* 17 vector iterations, no tail */
    check_mix(67u, 1.0f, 1.0f); /* 16 vector iterations + 3-frame tail */
    PASS();
}

static void test_mix_weighted(void) {
    /* Fractional + negative gains: exercises sign and scaling on both paths. */
    check_mix(68u, 0.5f, -1.25f);
    check_mix(67u, 0.5f, -1.25f);
    PASS();
}

static void test_mix_silence(void) {
    /* Zeroing one side: dst must equal the surviving input on every frame. */
    check_mix(68u, 1.0f, 0.0f);
    check_mix(67u, 0.0f, 1.0f);
    PASS();
}

/* ── s16 <-> f32 format conversion ──────────────────────────────────────
 * Merges test_gain.c's round-trip with test_format.c's batch / clamp /
 * precision / round-trip. Stimulus ramps are rescaled so they fit int16
 * across 68 frames (the old 13-frame steps overflowed int16 at 68 frames);
 * the assertions themselves are unchanged, plus the full-scale extremes
 * (±32767/-32768) from the gain variant are pinned in the merged test. */

#define S16_TOL 0 /* the s16 round trip is now EXACT: 0 LSB */

/* The encoder's rule, restated here independently of the implementation
 * (src/platform/dsp_kernels.c): clamp to [-1, +32767/32768], scale by
 * 32768 — the decoder divides by 32768 — and round to nearest with ties
 * to even (the IEEE magic add/sub, exact for |x| < 2^22). */
static int16_t ref_f32_to_s16(float v) {
    const float pos_full = 32767.0f / 32768.0f;
    float c = (v > -1.0f) ? v : -1.0f;  /* max with -1 (NaN -> -1) */
    c = (c < pos_full) ? c : pos_full; /* min with the positive ceiling */
    const float s = c * 32768.0f;
    return (int16_t)((s + 12582912.0f) - 12582912.0f);
}

static void test_s16_to_f32_batch(void) {
    /* Full-scale extremes on frame 0, a ramp afterwards — every s16 bucket
     * from -32768 .. 32767-ish is visited somewhere. */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_s16_t s16[MAX_N];
        noctilio_stereo_f32_t f32[MAX_N];

        for (uint32_t i = 0; i < n; i++) {
            s16[i].left = (int16_t)(30000 - (int32_t)i * 900);
            s16[i].right = (int16_t)(-30000 + (int32_t)i * 850);
        }
        s16[0].left = 32767;
        s16[0].right = -32768;

        noctilio_s16_to_f32(f32, s16, n);

        for (uint32_t i = 0; i < n; i++) {
            const float el = (float)s16[i].left / 32768.0f;
            const float er = (float)s16[i].right / 32768.0f;
            assert(f32[i].left >= -1.0f && f32[i].left <= 1.0f);
            assert(f32[i].right >= -1.0f && f32[i].right <= 1.0f);
            assert(fabsf(f32[i].left - el) < 1e-5f);
            assert(fabsf(f32[i].right - er) < 1e-5f);
        }
    }
    PASS();
}

static void test_f32_to_s16_clamp(void) {
    /* Out-of-range values must clamp to [-1, +32767/32768] BEFORE the
     * ×32768 scaling: +2.0 lands on 32767 (int16 max, since 32768 does
     * not fit) and -2.0 on -32768 (int16 min). */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t f32[MAX_N];
        noctilio_stereo_s16_t s16[MAX_N];

        for (uint32_t i = 0; i < n; i++) {
            f32[i].left = (i % 2 == 0) ? 2.0f : -2.0f;
            f32[i].right = (i % 3 == 0) ? 3.0f : -3.0f;
        }

        noctilio_f32_to_s16(s16, f32, n);

        for (uint32_t i = 0; i < n; i++) {
            const int16_t exp_l = (i % 2 == 0) ? 32767 : -32768;
            const int16_t exp_r = (i % 3 == 0) ? 32767 : -32768;
            assert(s16[i].left == exp_l);
            assert(s16[i].right == exp_r);
        }
    }
    PASS();
}

static void test_f32_to_s16_precision(void) {
    /* In-range values: vector path and scalar tail must agree with the
     * reference rule (clamp, scale by 32768, round to nearest-even) —
     * EXACTLY, not within a LSB: the encoder's narrowing is
     * round-to-nearest-even on every backend, so the bytes are
     * backend-independent. */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_f32_t f32[MAX_N];
        noctilio_stereo_s16_t s16[MAX_N];

        for (uint32_t i = 0; i < n; i++) {
            f32[i].left = 0.5f - 0.009f * (float)i;
            f32[i].right = -0.25f + 0.006f * (float)i;
        }

        noctilio_f32_to_s16(s16, f32, n);

        for (uint32_t i = 0; i < n; i++) {
            const int16_t el = ref_f32_to_s16(f32[i].left);
            const int16_t er = ref_f32_to_s16(f32[i].right);
            assert(s16[i].left == el);
            assert(s16[i].right == er);
        }
    }
    PASS();
}

static void test_s16_f32_roundtrip(void) {
    /* s16 -> f32 -> s16 must round-trip EXACTLY on every frame (the
     * f32 step divides by 32768 and the encoder multiplies by 32768, so
     * the value comes back bit-identical), and the intermediate f32 must
     * match the 1/32768 scale exactly (merges the gain-variant's scale
     * check with the format-variant's round-trip check).
     * Frame 0 pins the full-scale extremes +32767/-32768. */
    for (size_t li = 0; li < 2; li++) {
        uint32_t n = k_lengths[li];
        noctilio_stereo_s16_t s16[MAX_N];
        noctilio_stereo_f32_t f32[MAX_N];
        noctilio_stereo_s16_t back[MAX_N];

        for (uint32_t i = 0; i < n; i++) {
            s16[i].left = (int16_t)((int32_t)i * 900 - 30000);
            s16[i].right = (int16_t)(30000 - (int32_t)i * 850);
        }
        s16[0].left = 32767;
        s16[0].right = -32768;

        noctilio_s16_to_f32(f32, s16, n);

        for (uint32_t i = 0; i < n; i++) {
            assert(fabsf(f32[i].left - (float)s16[i].left / 32768.0f) < 1e-4f);
            assert(fabsf(f32[i].right - (float)s16[i].right / 32768.0f) < 1e-4f);
        }

        noctilio_f32_to_s16(back, f32, n);

        /* The round trip is exact: 0 LSB of slack. */
        for (uint32_t i = 0; i < n; i++) {
            assert(abs((int)back[i].left - (int)s16[i].left) <= S16_TOL);
            assert(abs((int)back[i].right - (int)s16[i].right) <= S16_TOL);
        }
    }
    PASS();
}

int main(void) {
    printf("test_dsp_primitives:\n");
    test_gain_stereo_zero();
    test_gain_stereo_unity();
    test_gain_stereo_amplify();
    test_gain_ramp();
    test_gain_ramp_down();
    test_pan_center();
    test_pan_full_left();
    test_pan_full_right();
    test_pan_constant_power();
    test_pan_lane_accuracy();
    test_balance_unity_at_centre();
    test_balance_lane_accuracy();
    test_balance_extremes_and_clamp();
    test_balance_attenuate_only();
    test_mix_unity();
    test_mix_weighted();
    test_mix_silence();
    test_s16_to_f32_batch();
    test_f32_to_s16_clamp();
    test_f32_to_s16_precision();
    test_s16_f32_roundtrip();
    printf("  All passed.\n");
    return 0;
}
