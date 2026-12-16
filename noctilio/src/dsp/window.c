/**
 * @file window.c
 * @brief Noctilio window functions — from scratch.
 *
 * Standard window functions for FFT processing.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <math.h>

/**
 * Modified Bessel function of the first kind, order 0: I0(x).
 * Convergent power series I0(x) = sum_k (x^2/4)^k / (k!)^2, iterated to a
 * 1e-7 relative term so both the Kaiser numerator and denominator below
 * are evaluated by the SAME routine at their TRUE arguments (the old code
 * summed the truncated series at unrelated points for the denominator).
 * Deterministic, allocation-free.
 */
static float kaiser_i0(float x) {
    float x2_4 = (x * x) / 4.0f;
    float term = 1.0f;
    float sum = 1.0f;
    for (int k = 1; k <= 25; k++) {
        term *= x2_4 / ((float)k * (float)k);
        sum += term;
        if (term < 1e-7f * sum)
            break;
    }
    return sum;
}

void noctilio_window_generate(noctilio_window_type_t type, float *buf, uint16_t n) {
    if (!buf || n == 0) return;

    for (uint16_t i = 0; i < n; i++) {
        float x = (float)i / (float)(n - 1); /* 0.0 .. 1.0 */

        switch (type) {
        case NOCTILIO_WINDOW_RECTANGULAR:
            buf[i] = 1.0f;
            break;

        case NOCTILIO_WINDOW_HANN:
            buf[i] = 0.5f * (1.0f - __builtin_cosf(2.0f * (float)M_PI * x));
            break;

        case NOCTILIO_WINDOW_HAMMING:
            buf[i] = 0.54f - 0.46f * __builtin_cosf(2.0f * (float)M_PI * x);
            break;

        case NOCTILIO_WINDOW_BLACKMAN:
            buf[i] = 0.42f - 0.50f * __builtin_cosf(2.0f * (float)M_PI * x)
                           + 0.08f * __builtin_cosf(4.0f * (float)M_PI * x);
            break;

        case NOCTILIO_WINDOW_BLACKMAN_HARRIS:
            buf[i] = 0.35875f
                   - 0.48829f * __builtin_cosf(2.0f * (float)M_PI * x)
                   + 0.14128f * __builtin_cosf(4.0f * (float)M_PI * x)
                   - 0.01168f * __builtin_cosf(6.0f * (float)M_PI * x);
            break;

        case NOCTILIO_WINDOW_KAISER:
            /* Kaiser window with beta = 6.0 (good general-purpose choice):
             * w[n] = I0(beta*sqrt(1-((2n/(N-1))-1)^2)) / I0(beta). */
            {
                float beta = 6.0f;
                float denom = kaiser_i0(beta);
                float alpha = (float)(n - 1) / 2.0f;
                float r = (alpha != 0.0f) ? ((float)i - alpha) / alpha : 0.0f;
                float t = 1.0f - r * r;
                if (t < 0.0f)
                    t = 0.0f; /* guard float rounding at the endpoints */
                buf[i] = kaiser_i0(beta * __builtin_sqrtf(t)) / denom;
            }
            break;

        default:
            buf[i] = 1.0f;
            break;
        }
    }
}

/**
 * Periodic window variants for overlap-add processing (phase vocoder).
 *
 * Deliberately a SEPARATE loop from noctilio_window_generate above, not a
 * shared denominator parameter: the symmetric path feeds the spectro tile
 * engine and its golden tile pins its exact output, so the symmetric code
 * is not touched at all. A phase vocoder needs PERIODIC windows (x = i/n):
 * with a symmetric window (x = i/(n-1)) the overlap-add of consecutive
 * frames does not sum flat, which amplitude-modulates the output at the
 * frame rate. With a periodic Hann and hop = n/4 the analysis windows
 * sum to exactly 2.0 at every sample and the squared (WOLA) windows sum
 * to exactly 1.5, so normalising by the precomputed per-position sum is
 * exact for stationary signals.
 */
void noctilio_window_generate_periodic(noctilio_window_type_t type, float *buf, uint16_t n) {
    if (!buf || n == 0) return;

    for (uint16_t i = 0; i < n; i++) {
        float x = (float)i / (float)n; /* 0.0 .. (n-1)/n: endpoint implied */

        switch (type) {
        case NOCTILIO_WINDOW_RECTANGULAR:
            buf[i] = 1.0f;
            break;

        case NOCTILIO_WINDOW_HANN:
            buf[i] = 0.5f * (1.0f - __builtin_cosf(2.0f * (float)M_PI * x));
            break;

        case NOCTILIO_WINDOW_HAMMING:
            buf[i] = 0.54f - 0.46f * __builtin_cosf(2.0f * (float)M_PI * x);
            break;

        case NOCTILIO_WINDOW_BLACKMAN:
            buf[i] = 0.42f - 0.50f * __builtin_cosf(2.0f * (float)M_PI * x)
                           + 0.08f * __builtin_cosf(4.0f * (float)M_PI * x);
            break;

        case NOCTILIO_WINDOW_BLACKMAN_HARRIS:
            buf[i] = 0.35875f
                   - 0.48829f * __builtin_cosf(2.0f * (float)M_PI * x)
                   + 0.14128f * __builtin_cosf(4.0f * (float)M_PI * x)
                   - 0.01168f * __builtin_cosf(6.0f * (float)M_PI * x);
            break;

        case NOCTILIO_WINDOW_KAISER:
            /* Periodic Kaiser: same I0 ratio with the period-n radius. */
            {
                float beta = 6.0f;
                float denom = kaiser_i0(beta);
                float alpha = (float)n / 2.0f;
                float r = (alpha != 0.0f) ? ((float)i - alpha) / alpha : 0.0f;
                float t = 1.0f - r * r;
                if (t < 0.0f)
                    t = 0.0f;
                buf[i] = kaiser_i0(beta * __builtin_sqrtf(t)) / denom;
            }
            break;

        default:
            buf[i] = 1.0f;
            break;
        }
    }
}
