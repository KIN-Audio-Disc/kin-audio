/**
 * @file shim_sse.h
 * @brief SSE4.1 spelling of the dsp_kernels.c vocabulary.
 *
 * Requires SSE4.1: _mm_cvtepi16_epi32 is the SIGN-extending 4x16 -> 4x32
 * widen (the older _mm_unpacklo_epi16 zero-extends, turning every negative
 * sample positive).
 */

#ifndef NOCTILIO_SHIM_SSE_H
#define NOCTILIO_SHIM_SSE_H

#include <smmintrin.h> /* SSE4.1 */
#include <stdint.h>

typedef __m128 noc_vec_f32;
typedef __m128i noc_vec_s32;
typedef __m128i noc_vec_s16;

static inline noc_vec_f32 noc_broadcast_f32(float x) { return _mm_set1_ps(x); }
/* [L R L R]; _mm_set_ps takes lanes reversed (lane0 = last arg). Period 2:
 * valid for the blocks at both i and i + 2. */
static inline noc_vec_f32 noc_dup_lr_f32(float l, float r) {
    return _mm_set_ps(r, l, r, l);
}
static inline noc_vec_f32 noc_load_f32(const float *p) { return _mm_loadu_ps(p); }
static inline void noc_store_f32(float *p, noc_vec_f32 v) { _mm_storeu_ps(p, v); }
static inline noc_vec_f32 noc_mul_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return _mm_mul_ps(a, b);
}
/* Backend-native mix: separate muls + add (two roundings), as before. */
static inline noc_vec_f32 noc_mix_f32(noc_vec_f32 a, noc_vec_f32 ga,
                                      noc_vec_f32 b, noc_vec_f32 gb) {
    return _mm_add_ps(_mm_mul_ps(a, ga), _mm_mul_ps(b, gb));
}
static inline noc_vec_f32 noc_min_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return _mm_min_ps(a, b);
}
static inline noc_vec_f32 noc_max_f32(noc_vec_f32 a, noc_vec_f32 b) {
    return _mm_max_ps(a, b);
}
/* One 16-byte load = 8 int16 = FOUR interleaved frames. */
static inline noc_vec_s16 noc_load_s16x8(const int16_t *p) {
    return _mm_loadu_si128((const __m128i *)p);
}
static inline noc_vec_f32 noc_widen_lo_f32(noc_vec_s16 s) {
    return _mm_cvtepi32_ps(_mm_cvtepi16_epi32(s));
}
static inline noc_vec_f32 noc_widen_hi_f32(noc_vec_s16 s) {
    return _mm_cvtepi32_ps(_mm_cvtepi16_epi32(_mm_srli_si128(s, 8)));
}
/* _mm_cvtps_epi32 is round-to-nearest-EVEN (the default MXCSR rounding
 * mode): the same rule the scalar path gets from the IEEE magic add/sub
 * and NEON from FRINTN. That is what makes the encoded WAV bytes
 * identical on every backend — the old truncation in the scalar/NEON/MVE
 * paths made them differ by 1 LSB. */
static inline noc_vec_s32 noc_cvt_f32_s32(noc_vec_f32 v) {
    return _mm_cvtps_epi32(v); /* round-to-nearest-even */
}
/* Each storel writes the low 4 int16 (TWO frames); both halves stored, so
 * frames i..i+3 are all written. Inputs within [-32768, 32767]: the
 * saturation is a no-op. */
static inline void noc_narrow_store_s16(int16_t *p, noc_vec_s32 lo,
                                        noc_vec_s32 hi) {
    _mm_storel_epi64((__m128i *)p, _mm_packs_epi32(lo, _mm_setzero_si128()));
    _mm_storel_epi64((__m128i *)(p + 4), _mm_packs_epi32(hi, _mm_setzero_si128()));
}

#endif /* NOCTILIO_SHIM_SSE_H */
