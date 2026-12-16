/**
 * @file gain.c
 * @brief Noctilio gain, volume, pan, balance, and mix — all from scratch.
 *
 * SIMD backend dispatches are in platform/{scalar,sse,neon,mve}/dsp_backend.c.
 * This file contains the portable reference implementations and the public API.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include <math.h>

/* ── SIMD backend interface (implemented per-platform) ────────────────── */

/* These are defined in the platform-specific dsp_backend.c files */
extern void noctilio__gain_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                           uint32_t frames, float gain);
extern void noctilio__gain_ramp_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                                uint32_t frames,
                                                float gain_start,
                                                float gain_end);
extern void noctilio__pan_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                          uint32_t frames, float pan);
extern void noctilio__balance_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                              uint32_t frames, float balance);
extern void noctilio__mix_stereo_f32_simd(noctilio_stereo_f32_t *dst,
                                          const noctilio_stereo_f32_t *a,
                                          float gain_a,
                                          const noctilio_stereo_f32_t *b,
                                          float gain_b,
                                          uint32_t frames);
extern void noctilio__s16_to_f32_simd(noctilio_stereo_f32_t *dst,
                                      const noctilio_stereo_s16_t *src,
                                      uint32_t frames);
extern void noctilio__f32_to_s16_simd(noctilio_stereo_s16_t *dst,
                                      const noctilio_stereo_f32_t *src,
                                      uint32_t frames);

/* ── Public API (dispatch to SIMD backend) ────────────────────────────── */

void noctilio_gain_stereo_f32(noctilio_stereo_f32_t *buf, uint32_t frames,
                              float gain_linear) {
    noctilio__gain_stereo_f32_simd(buf, frames, gain_linear);
}

void noctilio_gain_ramp_stereo_f32(noctilio_stereo_f32_t *buf, uint32_t frames,
                                   float gain_start, float gain_end) {
    noctilio__gain_ramp_stereo_f32_simd(buf, frames, gain_start, gain_end);
}

void noctilio_pan_stereo_f32(noctilio_stereo_f32_t *buf, uint32_t frames,
                             float pan) {
    noctilio__pan_stereo_f32_simd(buf, frames, pan);
}

void noctilio_balance_stereo_f32(noctilio_stereo_f32_t *buf, uint32_t frames,
                                 float balance) {
    noctilio__balance_stereo_f32_simd(buf, frames, balance);
}

void noctilio_mix_stereo_f32(noctilio_stereo_f32_t *dst,
                             const noctilio_stereo_f32_t *a, float gain_a,
                             const noctilio_stereo_f32_t *b, float gain_b,
                             uint32_t frames) {
    noctilio__mix_stereo_f32_simd(dst, a, gain_a, b, gain_b, frames);
}

void noctilio_s16_to_f32(noctilio_stereo_f32_t *dst,
                         const noctilio_stereo_s16_t *src,
                         uint32_t frames) {
    noctilio__s16_to_f32_simd(dst, src, frames);
}

void noctilio_f32_to_s16(noctilio_stereo_s16_t *dst,
                         const noctilio_stereo_f32_t *src,
                         uint32_t frames) {
    noctilio__f32_to_s16_simd(dst, src, frames);
}
