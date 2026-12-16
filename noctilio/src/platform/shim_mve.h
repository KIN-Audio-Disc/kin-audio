/**
 * @file shim_mve.h
 * @brief ARM Helium/MVE spelling of the dsp_kernels.c vocabulary.
 *
 * NEON divergences: no vmlaq_f32 (vfmaq_f32 is the Helium FMA), no
 * vminq/vmaxq floats (vminnmq/vmaxnmq clamp finite inputs identically), no
 * lane permute at all (MVE has no VZIP/VUZP), and the 16<->32-bit lane
 * movement uses the halfword load/store, not VMOVL/VQMOVN (see the S16<->F32
 * section below).
 */

#ifndef NOCTILIO_SHIM_MVE_H
#define NOCTILIO_SHIM_MVE_H

#include <arm_mve.h>
#include <stdint.h>

typedef float32x4_t noc_vec_f32;
typedef int32x4_t noc_vec_s32;
/* 8 int16 = FOUR frames, WIDENED AT THE LOAD (see noc_load_s16x8): MVE
 * widens a halfword at a time, so the two 4-lane halves are produced by the
 * load itself rather than by a VMOVL-style move. */
typedef struct {
    int32x4_t lo; /* halfwords 0..3 of the 8, sign-extended */
    int32x4_t hi; /* halfwords 4..7 of the 8, sign-extended */
} noc_vec_s16;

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
/* Backend-native mix: vmulq pre-rounds a * ga, vfmaq fuses acc + b * gb. */
static inline noc_vec_f32 noc_mix_f32(noc_vec_f32 a, noc_vec_f32 ga,
                                      noc_vec_f32 b, noc_vec_f32 gb) {
    return vfmaq_f32(vmulq_f32(a, ga), b, gb);
}
static inline noc_vec_f32 noc_min_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return vminnmq_f32(a, b);
}
static inline noc_vec_f32 noc_max_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return vmaxnmq_f32(a, b);
}
/* ── S16 <-> F32 lane movement ────────────────────────────────────────────
 *
 * MVE's widening/narrowing moves are NOT the NEON instructions with a
 * different spelling. They operate on the bottom/top half of each ELEMENT
 * PAIR, not on the bottom/top half of the VECTOR:
 *
 *   VMOVLB.S16 q0, q0   -> int32 lanes = halfwords 0, 2, 4, 6
 *   VMOVLT.S16 q0, q0   -> int32 lanes = halfwords 1, 3, 5, 7
 *   VQMOVNB.S32 qd, qm  -> writes halfword 2k   of each 32-bit lane
 *   VQMOVNT.S32 qd, qm  -> writes halfword 2k+1 of each 32-bit lane
 *
 * On the interleaved [L0 R0 L1 R1 ...] layout that is a DEINTERLEAVE: the
 * 8-halfword input 100 200 300 400 500 600 700 800 widened through
 * VMOVLB/VMOVLT comes out as 100 300 500 700 | 200 400 600 800 (measured on
 * qemu-system-arm -M mps3-an547, cortex-m55), and the VQMOVNB/VQMOVNT pair
 * packs as [lo0 hi0 lo1 hi1 ...]. NEON's VMOVL/VQMOVN take the bottom/top
 * half of the VECTOR, which is what ../dsp_kernels.c expects — assuming the
 * NEON semantics here scrambled L/R PCM on device (a 0.5 s stereo file came
 * out of the decoder with its channels split into blocks).
 *
 * MVE has no lane permute to undo a deinterleave, so the conversions use the
 * instructions MVE provides for exactly this job: the strided halfword
 * access, which is order-preserving by construction.
 *
 *   VLDRH.S32 -> four CONTIGUOUS halfwords, each sign-extended to a 32-bit lane
 *   VSTRH.S32 -> four 32-bit lanes, the LOW halfword of each, stored
 *                CONTIGUOUSLY (truncating: the value is already integral and
 *                clamped to the int16 range, see noc_narrow_store_s16)
 *
 * Cost is one instruction per half instead of one load plus two widens, so
 * this is not slower than the broken sequence. */
static inline noc_vec_s16 noc_load_s16x8(const int16_t *p) {
    noc_vec_s16 r;
    r.lo = vldrhq_s32(p);     /* p[0..3], sign-extended, in order */
    r.hi = vldrhq_s32(p + 4); /* p[4..7], sign-extended, in order */
    return r;
}
static inline noc_vec_f32 noc_widen_lo_f32(noc_vec_s16 s) {
    return vcvtq_f32_s32(s.lo);
}
static inline noc_vec_f32 noc_widen_hi_f32(noc_vec_s16 s) {
    return vcvtq_f32_s32(s.hi);
}
/* Round to nearest, TIES TO EVEN.
 *
 * MVE/ACLE exposes NO ties-to-even float->int convert (there is no
 * vcvtrq_s32_f32 in arm_mve.h — only the truncating vcvtq_s32_f32), so
 * this backend uses the SAME IEEE magic add/sub (2^23 + 2^22) as the
 * scalar path: for |x| < 2^22 (our range is +-32768) the sum is
 * representable and its single rounding resolves a .5 tie to even. The
 * result is therefore bit-identical to _mm_cvtps_epi32 (SSE) and FRINTN
 * (NEON), so the encoded WAV bytes do not depend on the backend. */
static inline noc_vec_s32 noc_cvt_f32_s32(noc_vec_f32 v) {
    const float32x4_t magic = vdupq_n_f32(12582912.0f);
    const float32x4_t r = vsubq_f32(vaddq_f32(v, magic), magic);
    return vcvtq_s32_f32(r); /* the value is already integral */
}
/* Two VSTRH.S32 stores write all four frames: each stores the low halfword of
 * four 32-bit lanes CONTIGUOUSLY, so p[0..3] = lo lanes and p[4..7] = hi lanes
 * (in order — the VQMOVNB/VQMOVNT pair wrote [lo0 hi0 lo1 hi1 ...] instead).
 * VSTRH truncates rather than saturates (vqmovn saturated), so the lanes are
 * clamped to the int16 range first: after the encoder's f32 clamp and
 * round-to-nearest-even the values are already inside [-32768, 32767] and the
 * clamp is a no-op, exactly like the other backends' "saturation is a no-op"
 * packs — kept so an out-of-range lane can never silently wrap. */
static inline void noc_narrow_store_s16(int16_t *p, noc_vec_s32 lo,
                                        noc_vec_s32 hi) {
    const int32x4_t vmax = vdupq_n_s32(32767);
    const int32x4_t vmin = vdupq_n_s32(-32768);
    vstrhq_s32(p, vminq_s32(vmaxq_s32(lo, vmin), vmax));
    vstrhq_s32(p + 4, vminq_s32(vmaxq_s32(hi, vmin), vmax));
}

#endif /* NOCTILIO_SHIM_MVE_H */
