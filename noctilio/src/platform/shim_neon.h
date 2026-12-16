/**
 * @file shim_neon.h
 * @brief ARM NEON spelling of the dsp_kernels.c vocabulary.
 */

#ifndef NOCTILIO_SHIM_NEON_H
#define NOCTILIO_SHIM_NEON_H

#include <arm_neon.h>
#include <stdint.h>

typedef float32x4_t noc_vec_f32;
typedef int32x4_t noc_vec_s32;
typedef int16x8_t noc_vec_s16;

static inline noc_vec_f32 noc_broadcast_f32(float x) { return vdupq_n_f32(x); }
/* [L R L R]; period 2, so one vector serves the blocks at i and i + 2. */
static inline noc_vec_f32 noc_dup_lr_f32(float l, float r) {
    const float32_t g[4] = { l, r, l, r };
    return vld1q_f32(g);
}
static inline noc_vec_f32 noc_load_f32(const float *p) { return vld1q_f32(p); }
static inline void noc_store_f32(float *p, noc_vec_f32 v) { vst1q_f32(p, v); }
static inline noc_vec_f32 noc_mul_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return vmulq_f32(a, b);
}
/* Backend-native mix: vmulq pre-rounds a * ga, vmla fuses acc + b * gb. */
static inline noc_vec_f32 noc_mix_f32(noc_vec_f32 a, noc_vec_f32 ga,
                                      noc_vec_f32 b, noc_vec_f32 gb) {
    return vmlaq_f32(vmulq_f32(a, ga), b, gb);
}
/* NaN-suppressing min/max (the "nm" variants): ARM's plain VMIN/VMAX
 * PROPAGATE a NaN, which would make the encoder's clamp (and therefore
 * the encoded bytes) NaN-dependent and different from the scalar and SSE
 * backends, which clamp a NaN to -1.0. The NM variants return the
 * non-NaN operand, so every backend clamps a NaN to -1.0 and encodes the
 * same bytes. (VMINNM/VMAXNM are A64-only; a 32-bit ARM NEON build keeps
 * the plain variants, whose NaN behaviour is then the ARM32 one.) */
#if defined(__aarch64__)
static inline noc_vec_f32 noc_min_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return vminnmq_f32(a, b);
}
static inline noc_vec_f32 noc_max_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return vmaxnmq_f32(a, b);
}
#else
static inline noc_vec_f32 noc_min_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return vminq_f32(a, b);
}
static inline noc_vec_f32 noc_max_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return vmaxq_f32(a, b);
}
#endif
/* One 8-lane load = 8 int16 = FOUR frames (a 4-int16 load spans two). */
static inline noc_vec_s16 noc_load_s16x8(const int16_t *p) { return vld1q_s16(p); }
static inline noc_vec_f32 noc_widen_lo_f32(noc_vec_s16 s) {
    return vcvtq_f32_s32(vmovl_s16(vget_low_s16(s)));
}
static inline noc_vec_f32 noc_widen_hi_f32(noc_vec_s16 s) {
    return vcvtq_f32_s32(vmovl_s16(vget_high_s16(s)));
}
/* Round to nearest, TIES TO EVEN.
 *
 * ACLE exposes no vcvtrq_s32_f32, so the ties-to-even rounding is done
 * with FRINTN (vrndnq_f32: round to nearest, ties to even) followed by
 * the truncating convert — FRINTN already returns an integral value, so
 * the convert is exact. (vcvtq_s32_f32 alone TRUNCATES toward zero: the
 * old spelling here biased every sample by up to 1 LSB and made the
 * encoded WAV bytes differ from the SSE build's.)
 *
 * This is the same rule _mm_cvtps_epi32 (SSE) and the IEEE magic add/sub
 * (scalar, MVE) apply, so all four backends encode the same audio to the
 * same bytes. */
static inline noc_vec_s32 noc_cvt_f32_s32(noc_vec_f32 v) {
    return vcvtq_s32_f32(vrndnq_f32(v)); /* round-to-nearest-even */
}
/* Each vst1 writes TWO frames; both stores cover all four. Inputs within
 * [-32768, 32767]: saturation is a no-op (kept for safety). */
static inline void noc_narrow_store_s16(int16_t *p, noc_vec_s32 lo,
                                        noc_vec_s32 hi) {
    vst1_s16(p, vqmovn_s32(lo));
    vst1_s16(p + 4, vqmovn_s32(hi));
}

#endif /* NOCTILIO_SHIM_NEON_H */
