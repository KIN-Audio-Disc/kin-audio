/**
 * @file dsp_kernels.c
 * @brief Noctilio DSP kernels, written ONCE against the shim vocabulary.
 *
 * #Included (never compiled directly) by each backend's
 * src/platform/<backend>/dsp_backend.c after its shim header, which
 * provides: noc_vec_f32 / noc_vec_s32 / noc_vec_s16, noc_broadcast_f32,
 * noc_dup_lr_f32, noc_load/store_f32, noc_mul/mix/min/max_f32,
 * noc_load_s16x8, noc_widen_lo/hi_f32, noc_cvt_f32_s32,
 * noc_narrow_store_s16.
 *
 * GEOMETRY (do not "simplify"): noctilio_stereo_f32_t is {left; right}, so
 * buffers are INTERLEAVED (L0 R0 L1 R1 ...). A 4-float load at &buf[i] holds
 * TWO frames; the load at &buf[i + 2] holds frames i+2/i+3. Every kernel
 * keeps the `i + 4 <= frames` guard plus a scalar tail. Per-lane ramps or
 * per-block channel gains apply channel gains to TIME blocks — the
 * documented 17/21 failure. Hence gain_ramp is scalar in ALL backends (a
 * per-lane ramp would split one frame's channels), and pan/balance share
 * one loop modulo the [L R L R] gain vector. The gain family is a broadcast
 * scalar, so block-vs-channel is indistinguishable — one kernel serves all.
 *
 * The pan angle uses the single shared (float)M_PI/4 (M_PI lives in
 * noctilio_internal.h), so parity compares like with like by construction.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"

#include <math.h>
#include <stdint.h>

/* ── Gain ─────────────────────────────────────────────────────────────── */

void noctilio__gain_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                    uint32_t frames, float gain) {
    noc_vec_f32 vgain = noc_broadcast_f32(gain);
    uint32_t i = 0;
    for (; i + 4 <= frames; i += 4) { /* 4 frames: blocks at i, i + 2 */
        noc_store_f32(&buf[i].left, noc_mul_f32(noc_load_f32(&buf[i].left), vgain));
        noc_store_f32(&buf[i + 2].left, noc_mul_f32(noc_load_f32(&buf[i + 2].left), vgain));
    }
    for (; i < frames; i++) {
        buf[i].left  *= gain;
        buf[i].right *= gain;
    }
}

void noctilio__gain_ramp_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                         uint32_t frames,
                                         float gain_start, float gain_end) {
    /* Scalar only, by design (see header). */
    if (frames < 2) {
        if (frames == 1) {
            buf[0].left  *= gain_start;
            buf[0].right *= gain_start;
        }
        return;
    }
    float step = (gain_end - gain_start) / (float)(frames - 1);
    float gain = gain_start;
    for (uint32_t i = 0; i < frames; i++) {
        buf[i].left  *= gain;
        buf[i].right *= gain;
        gain += step;
    }
}

/* Shared pan/balance applicator: the two differ ONLY in gain computation
 * (equal-power law vs attenuate-only), the interleaved loop is identical. */
static void noc_apply_channel_gains(noctilio_stereo_f32_t *buf,
                                    uint32_t frames,
                                    float left_gain, float right_gain) {
    noc_vec_f32 vg = noc_dup_lr_f32(left_gain, right_gain);
    uint32_t i = 0;
    for (; i + 4 <= frames; i += 4) {
        noc_store_f32(&buf[i].left, noc_mul_f32(noc_load_f32(&buf[i].left), vg));
        noc_store_f32(&buf[i + 2].left, noc_mul_f32(noc_load_f32(&buf[i + 2].left), vg));
    }
    for (; i < frames; i++) {
        buf[i].left  *= left_gain;
        buf[i].right *= right_gain;
    }
}

void noctilio__pan_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                   uint32_t frames, float pan) {
    /* Equal-power law: left^2 + right^2 == 1 for all pan. */
    float angle = (pan + 1.0f) * (float)M_PI / 4.0f;
    noc_apply_channel_gains(buf, frames, cosf(angle), sinf(angle));
}

void noctilio__balance_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                       uint32_t frames, float balance) {
    /* Attenuate-only: unity at centre, never boosts, clamped to [-1, 1]. */
    balance = noc_clampf(balance, -1.0f, 1.0f);
    noc_apply_channel_gains(buf, frames,
                            (balance > 0.0f) ? (1.0f - balance) : 1.0f,
                            (balance < 0.0f) ? (1.0f + balance) : 1.0f);
}

void noctilio__mix_stereo_f32_simd(noctilio_stereo_f32_t *dst,
                                   const noctilio_stereo_f32_t *a,
                                   float gain_a,
                                   const noctilio_stereo_f32_t *b,
                                   float gain_b,
                                   uint32_t frames) {
    /* Broadcast gains (like gain): correct for the interleaved layout. */
    noc_vec_f32 va = noc_broadcast_f32(gain_a);
    noc_vec_f32 vb = noc_broadcast_f32(gain_b);
    uint32_t i = 0;
    for (; i + 4 <= frames; i += 4) {
        noc_store_f32(&dst[i].left, noc_mix_f32(noc_load_f32(&a[i].left), va, noc_load_f32(&b[i].left), vb));
        noc_store_f32(&dst[i + 2].left, noc_mix_f32(noc_load_f32(&a[i + 2].left), va, noc_load_f32(&b[i + 2].left), vb));
    }
    for (; i < frames; i++) {
        dst[i].left  = a[i].left  * gain_a + b[i].left  * gain_b;
        dst[i].right = a[i].right * gain_a + b[i].right * gain_b;
    }
}

/* ── Format conversion ────────────────────────────────────────────────── */

/* The encoder's ONE conversion rule (f32 -> s16), shared by the vector
 * path and the scalar tail, and IDENTICAL on every backend:
 *
 *   1. clamp to [-1.0, +32767/32768]
 *   2. multiply by 32768
 *   3. round to nearest, ties to even
 *
 * The scale is symmetric with the decoder: the decoder divides by 32768
 * (codec.c's mono path and dsp_kernels.c's s16_to_f32), so the encoder
 * multiplies by 32768 — 0.5 encodes to 16384 and decodes back to exactly
 * 0.5. The positive ceiling is 32767/32768 = 0.999969482421875 (exact in
 * f32) because +1.0 * 32768 = 32768 does NOT fit in int16; the negative
 * side stays at -1.0, so -1.0 * 32768 = -32768 lands on the int16 minimum
 * (the old *32767 + truncate lost the negative full scale).
 *
 * The rounding is round-to-nearest-EVEN on every backend, because the
 * bytes an encode produces must not depend on which SIMD backend the
 * build selected (repo determinism rule): the scalar path and the MVE
 * path use the IEEE magic add/sub below, SSE uses _mm_cvtps_epi32
 * (round-to-nearest-even) and NEON uses FRINTN (vrndnq_f32) — the same
 * rule, so all four produce byte-identical WAVs. */

/* The positive full scale that still fits in int16 after the *32768. */
#define NOC_S16_POS_FULL (32767.0f / 32768.0f)
/* The scale that mirrors the decoder's 1/32768. */
#define NOC_S16_SCALE 32768.0f

/* Round to nearest, ties to even, branch-free: the IEEE magic add/sub
 * (2^23 + 2^22). For |x| < 2^22 (our range is +-32768) the sum is
 * representable and its single rounding resolves a .5 tie to even —
 * exactly the rule _mm_cvtps_epi32 (SSE) and FRINTN (NEON) apply, so the
 * scalar path stays bit-identical to the hardware backends. */
static inline float noc_round_half_even_f32(float x) {
    return (x + 12582912.0f) - 12582912.0f;
}

/* The encoder's clamp, spelled exactly like the vector path's ladder
 * (max with -1, then min with the positive ceiling). A NaN lands on -1.0
 * here and on -1.0 in the shims' min/max (the ARM NEON shim uses the
 * NaN-suppressing VMINNM/VMAXNM for exactly this reason), so the tail
 * and the vector path agree on EVERY input, NaN and infinity included. */
static inline float noc_clamp_encode_f32(float v) {
    const float m = (v > -1.0f) ? v : -1.0f;
    return (m < NOC_S16_POS_FULL) ? m : NOC_S16_POS_FULL;
}

void noctilio__s16_to_f32_simd(noctilio_stereo_f32_t *dst,
                               const noctilio_stereo_s16_t *src,
                               uint32_t frames) {
    noc_vec_f32 scale = noc_broadcast_f32(1.0f / 32768.0f);
    uint32_t i = 0;
    for (; i + 4 <= frames; i += 4) {
        /* 8 int16 = FOUR frames; widen each half, store two 4-float blocks
         * so all four frames are written. */
        noc_vec_s16 s = noc_load_s16x8((const int16_t *)&src[i]);
        noc_store_f32(&dst[i].left, noc_mul_f32(noc_widen_lo_f32(s), scale));
        noc_store_f32(&dst[i + 2].left, noc_mul_f32(noc_widen_hi_f32(s), scale));
    }
    const float sc = 1.0f / 32768.0f;
    for (; i < frames; i++) {
        dst[i].left  = (float)src[i].left  * sc;
        dst[i].right = (float)src[i].right * sc;
    }
}

void noctilio__f32_to_s16_simd(noctilio_stereo_s16_t *dst,
                               const noctilio_stereo_f32_t *src,
                               uint32_t frames) {
    /* Clamp to [-1, +32767/32768] FIRST, then scale by 32768 and round
     * to nearest-even — exactly the tail. Clamping against +-32767 then
     * scaling again overflows ~1e9; storing only one half drops frames
     * i+2/i+3. Both were shipped bugs here. */
    noc_vec_f32 mone  = noc_broadcast_f32(-1.0f);
    noc_vec_f32 hi    = noc_broadcast_f32(NOC_S16_POS_FULL);
    noc_vec_f32 scale = noc_broadcast_f32(NOC_S16_SCALE);
    uint32_t i = 0;
    for (; i + 4 <= frames; i += 4) {
        noc_vec_f32 l = noc_min_f32(
            noc_max_f32(noc_load_f32(&src[i].left), mone), hi);
        noc_vec_f32 r = noc_min_f32(
            noc_max_f32(noc_load_f32(&src[i + 2].left), mone), hi);
        /* One store writes all FOUR frames (8 int16) of the iteration.
         * The narrowing convert is round-to-nearest-even on EVERY
         * backend (see the shims), so the encoded bytes are identical
         * whatever the build's SIMD backend is. */
        noc_narrow_store_s16((int16_t *)&dst[i],
                             noc_cvt_f32_s32(noc_mul_f32(l, scale)),
                             noc_cvt_f32_s32(noc_mul_f32(r, scale)));
    }
    for (; i < frames; i++) {
        /* Same clamp, scale and rounding as the vector path — the two
         * must stay bit-identical (test_simd_parity compares them). */
        float l = noc_clamp_encode_f32(src[i].left);
        float r = noc_clamp_encode_f32(src[i].right);
        dst[i].left  = (int16_t)noc_round_half_even_f32(l * NOC_S16_SCALE);
        dst[i].right = (int16_t)noc_round_half_even_f32(r * NOC_S16_SCALE);
    }
}
