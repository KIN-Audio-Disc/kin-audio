/**
 * @file shim_scalar.h
 * @brief Scalar spelling of the dsp_kernels.c vocabulary (plain C11).
 *
 * The "vector" is a 4-float struct, so the shared kernels run their 4-frame
 * vector loop on the scalar path too — per-element semantics identical to
 * the old scalar loop. The narrow path rounds to NEAREST, TIES TO EVEN
 * (the IEEE magic add/sub below), which is the rule the hardware backends
 * use as well (_mm_cvtps_epi32 on SSE, FRINTN on NEON), so every backend
 * encodes the same audio to the same bytes — the repo's determinism rule.
 * The rule is also what the shared scalar tail in dsp_kernels.c applies,
 * so the vector path and the tail stay bit-identical.
 */

#ifndef NOCTILIO_SHIM_SCALAR_H
#define NOCTILIO_SHIM_SCALAR_H

#include <stdint.h>

typedef struct {
    float v[4];
} noc_vec_f32;
typedef struct {
    int32_t v[4];
} noc_vec_s32;
typedef struct {
    int16_t v[8];
} noc_vec_s16;

static inline noc_vec_f32 noc_broadcast_f32(float x) {
    return (noc_vec_f32){{ x, x, x, x }};
}
/* Interleaved channel gains [L R L R]; period 2, so one vector serves the
 * blocks at both i and i + 2. */
static inline noc_vec_f32 noc_dup_lr_f32(float l, float r) {
    return (noc_vec_f32){{ l, r, l, r }};
}
static inline noc_vec_f32 noc_load_f32(const float *p) {
    return (noc_vec_f32){{ p[0], p[1], p[2], p[3] }};
}
static inline void noc_store_f32(float *p, noc_vec_f32 v) {
    p[0] = v.v[0]; p[1] = v.v[1]; p[2] = v.v[2]; p[3] = v.v[3];
}
static inline noc_vec_f32 noc_mul_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return (noc_vec_f32){{ a.v[0] * b.v[0], a.v[1] * b.v[1], a.v[2] * b.v[2], a.v[3] * b.v[3] }};
}
/* Scalar mix: plain left-to-right a * ga + b * gb, as the old scalar loop. */
static inline noc_vec_f32 noc_mix_f32(noc_vec_f32 a, noc_vec_f32 ga,
                                      noc_vec_f32 b, noc_vec_f32 gb) {
    return (noc_vec_f32){{ a.v[0] * ga.v[0] + b.v[0] * gb.v[0], a.v[1] * ga.v[1] + b.v[1] * gb.v[1],
                           a.v[2] * ga.v[2] + b.v[2] * gb.v[2], a.v[3] * ga.v[3] + b.v[3] * gb.v[3] }};
}
static inline noc_vec_f32 noc_min_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return (noc_vec_f32){{ a.v[0] < b.v[0] ? a.v[0] : b.v[0], a.v[1] < b.v[1] ? a.v[1] : b.v[1],
                           a.v[2] < b.v[2] ? a.v[2] : b.v[2], a.v[3] < b.v[3] ? a.v[3] : b.v[3] }};
}
static inline noc_vec_f32 noc_max_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return (noc_vec_f32){{ a.v[0] > b.v[0] ? a.v[0] : b.v[0], a.v[1] > b.v[1] ? a.v[1] : b.v[1],
                           a.v[2] > b.v[2] ? a.v[2] : b.v[2], a.v[3] > b.v[3] ? a.v[3] : b.v[3] }};
}
static inline noc_vec_s16 noc_load_s16x8(const int16_t *p) {
    return (noc_vec_s16){{ p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7] }};
}
static inline noc_vec_f32 noc_widen_lo_f32(noc_vec_s16 s) {
    return (noc_vec_f32){{ (float)s.v[0], (float)s.v[1], (float)s.v[2], (float)s.v[3] }};
}
static inline noc_vec_f32 noc_widen_hi_f32(noc_vec_s16 s) {
    return (noc_vec_f32){{ (float)s.v[4], (float)s.v[5], (float)s.v[6], (float)s.v[7] }};
}
/* Round to nearest, TIES TO EVEN — the IEEE magic add/sub (2^23 + 2^22),
 * branch-free and exact for |x| < 2^22 (our range is +-32768): the single
 * rounding of the add resolves a .5 tie to even, exactly like the
 * hardware converts (_mm_cvtps_epi32 on SSE, FRINTN on NEON). The old C
 * cast TRUNCATED, which biased every sample by up to 1 LSB and made the
 * encoded bytes depend on the build's backend. */
static inline int32_t noc_scalar_round_half_even_s32(float x) {
    return (int32_t)((x + 12582912.0f) - 12582912.0f);
}
static inline noc_vec_s32 noc_cvt_f32_s32(noc_vec_f32 v) {
    return (noc_vec_s32){{ noc_scalar_round_half_even_s32(v.v[0]),
                           noc_scalar_round_half_even_s32(v.v[1]),
                           noc_scalar_round_half_even_s32(v.v[2]),
                           noc_scalar_round_half_even_s32(v.v[3]) }};
}
/* Inputs are within [-32768, 32767] post-clamp (the encoder clamps the
 * positive side to 32767/32768 before scaling by 32768), so the cast is
 * exact — no saturation needed. */
static inline void noc_narrow_store_s16(int16_t *p, noc_vec_s32 lo,
                                        noc_vec_s32 hi) {
    p[0] = (int16_t)lo.v[0]; p[1] = (int16_t)lo.v[1];
    p[2] = (int16_t)lo.v[2]; p[3] = (int16_t)lo.v[3];
    p[4] = (int16_t)hi.v[0]; p[5] = (int16_t)hi.v[1];
    p[6] = (int16_t)hi.v[2]; p[7] = (int16_t)hi.v[3];
}

#endif /* NOCTILIO_SHIM_SCALAR_H */
