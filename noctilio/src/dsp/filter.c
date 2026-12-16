/**
 * @file filter.c
 * @brief Noctilio biquad filter — from scratch.
 *
 * Coefficient design follows Audio EQ Cookbook (Robert Bristow-Johnson).
 * All computation is F32. Processes interleaved stereo in-place.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <math.h>

void noctilio_biquad_reset(noctilio_biquad_t *f) {
    f->z1 = 0.0f;
    f->z2 = 0.0f;
    f->z1_r = 0.0f;
    f->z2_r = 0.0f;
}

/**
 * Design biquad coefficients.
 *
 * Type:
 *   0 = lowpass
 *   1 = highpass
 *   2 = bandpass (constant skirt gain, peak gain = Q)
 *   3 = notch
 *   4 = peaking EQ
 *   5 = low shelf
 *   6 = high shelf
 *
 * Reference: https://www.w3.org/2011/audio/audio-eq-cookbook.html
 */
void noctilio_biquad_design(noctilio_biquad_t *f, uint8_t type, float freq, float q, float gain_db,
                            float sr) {
    if (freq < 1.0f)
        freq = 1.0f;
    if (freq > sr * 0.499f)
        freq = sr * 0.499f;
    if (q < 0.01f)
        q = 0.01f;

    float A = __builtin_powf(10.0f, gain_db / 40.0f); /* sqrt(10^(dB/20)) */
    float w0 = 2.0f * (float)M_PI * freq / sr;
    float alpha = __builtin_sinf(w0) / (2.0f * q);

    float cosw0 = __builtin_cosf(w0);
    float a0, b0, b1, b2, a1, a2;

    switch (type) {
    case 0: /* lowpass */
        b0 = (1.0f - cosw0) / 2.0f;
        b1 = 1.0f - cosw0;
        b2 = (1.0f - cosw0) / 2.0f;
        a0 = 1.0f + alpha;
        a1 = -2.0f * cosw0;
        a2 = 1.0f - alpha;
        break;

    case 1: /* highpass */
        b0 = (1.0f + cosw0) / 2.0f;
        b1 = -(1.0f + cosw0);
        b2 = (1.0f + cosw0) / 2.0f;
        a0 = 1.0f + alpha;
        a1 = -2.0f * cosw0;
        a2 = 1.0f - alpha;
        break;

    case 2: /* bandpass */
        b0 = alpha;
        b1 = 0.0f;
        b2 = -alpha;
        a0 = 1.0f + alpha;
        a1 = -2.0f * cosw0;
        a2 = 1.0f - alpha;
        break;

    case 3: /* notch */
        b0 = 1.0f;
        b1 = -2.0f * cosw0;
        b2 = 1.0f;
        a0 = 1.0f + alpha;
        a1 = -2.0f * cosw0;
        a2 = 1.0f - alpha;
        break;

    case 4: /* peaking EQ */
        b0 = 1.0f + alpha * A;
        b1 = -2.0f * cosw0;
        b2 = 1.0f - alpha * A;
        a0 = 1.0f + alpha / A;
        a1 = -2.0f * cosw0;
        a2 = 1.0f - alpha / A;
        break;

    case 5: /* low shelf */
        b0 = A * ((A + 1.0f) - (A - 1.0f) * cosw0 + 2.0f * __builtin_sqrtf(A) * alpha);
        b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cosw0);
        b2 = A * ((A + 1.0f) - (A - 1.0f) * cosw0 - 2.0f * __builtin_sqrtf(A) * alpha);
        a0 = (A + 1.0f) + (A - 1.0f) * cosw0 + 2.0f * __builtin_sqrtf(A) * alpha;
        a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cosw0);
        a2 = (A + 1.0f) + (A - 1.0f) * cosw0 - 2.0f * __builtin_sqrtf(A) * alpha;
        break;

    case 6: /* high shelf */
        b0 = A * ((A + 1.0f) + (A - 1.0f) * cosw0 + 2.0f * __builtin_sqrtf(A) * alpha);
        b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cosw0);
        b2 = A * ((A + 1.0f) + (A - 1.0f) * cosw0 - 2.0f * __builtin_sqrtf(A) * alpha);
        a0 = (A + 1.0f) - (A - 1.0f) * cosw0 + 2.0f * __builtin_sqrtf(A) * alpha;
        a1 = 2.0f * ((A - 1.0f) - (A + 1.0f) * cosw0);
        a2 = (A + 1.0f) - (A - 1.0f) * cosw0 - 2.0f * __builtin_sqrtf(A) * alpha;
        break;

    default:
        /* identity — pass-through */
        b0 = 1.0f;
        b1 = 0.0f;
        b2 = 0.0f;
        a0 = 1.0f;
        a1 = 0.0f;
        a2 = 0.0f;
        break;
    }

    /* Normalize by a0 */
    float a0_inv = 1.0f / a0;
    f->b0 = b0 * a0_inv;
    f->b1 = b1 * a0_inv;
    f->b2 = b2 * a0_inv;
    f->a1 = a1 * a0_inv;
    f->a2 = a2 * a0_inv;
}

/**
 * Transposed Direct Form II biquad — stereo interleaved, in-place.
 * y[n] = b0*x[n] + w1[n];  w1[n] = b1*x[n] - a1*y[n] + w2[n];
 * w2[n] = b2*x[n] - a2*y[n]
 *
 * TDF2 keeps the complete filter state in exactly two delays per channel,
 * which fits the public noctilio_biquad_t (z1/z2, z1_r/z2_r) and — unlike
 * the previous DF1 variant that dropped the output history at every call —
 * stays sample-continuous across DMA-sized buffers. That continuity is
 * required by the master-bus EQ cascade (src/core/bus.c).
 */
void noctilio_biquad_process_stereo(noctilio_biquad_t *f, noctilio_stereo_f32_t *buf,
                                    uint32_t frames) {
    float b0 = f->b0, b1 = f->b1, b2 = f->b2;
    float a1 = f->a1, a2 = f->a2;

    float w1_l = f->z1, w2_l = f->z2;
    float w1_r = f->z1_r, w2_r = f->z2_r;

    for (uint32_t i = 0; i < frames; i++) {
        /* Left channel */
        float x_l = buf[i].left;
        float y_l = b0 * x_l + w1_l;
        w1_l = b1 * x_l - a1 * y_l + w2_l;
        w2_l = b2 * x_l - a2 * y_l;
        buf[i].left = y_l;

        /* Right channel */
        float x_r = buf[i].right;
        float y_r = b0 * x_r + w1_r;
        w1_r = b1 * x_r - a1 * y_r + w2_r;
        w2_r = b2 * x_r - a2 * y_r;
        buf[i].right = y_r;
    }

    /* Denormal defence (audit I11): a decaying tail (high-Q notch, steep
     * highpass) can crawl into denormal range (< ~1.18e-38) and stall the
     * FPU on SSE/M55. Saturate state writes to zero below an explicit
     * epsilon — this is deliberate per-write flushing, NOT a global
     * -ffast-math flag (which must stay off: it would change NaN/Inf and
     * rounding semantics library-wide). -600 dBFS is inaudible, so the
     * 1e-30 threshold can never colour audible audio. */
    if (w1_l > -1e-30f && w1_l < 1e-30f)
        w1_l = 0.0f;
    if (w2_l > -1e-30f && w2_l < 1e-30f)
        w2_l = 0.0f;
    if (w1_r > -1e-30f && w1_r < 1e-30f)
        w1_r = 0.0f;
    if (w2_r > -1e-30f && w2_r < 1e-30f)
        w2_r = 0.0f;

    /* Persist the filter state across buffer boundaries */
    f->z1 = w1_l;
    f->z2 = w2_l;
    f->z1_r = w1_r;
    f->z2_r = w2_r;
}
