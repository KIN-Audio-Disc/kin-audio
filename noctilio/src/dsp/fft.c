/**
 * @file fft.c
 * @brief Noctilio FFT — radix-2 DIT Cooley-Tukey, from scratch.
 *
 * In-place, interleaved complex [re, im, re, im, ...].
 * Supports sizes 32 .. 8192 (power of 2).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <stdlib.h>
#include <math.h>

/**
 * Internal FFT context — embeds the plan as its first member so we can
 * cast between noctilio_fft_plan_t* and noctilio_fft_ctx_t*.
 */
struct noctilio_fft_ctx {
    noctilio_fft_plan_t plan;  /* must be first — allows opaque pointer cast */
    float   *twiddles;
};

noctilio_fft_plan_t *noctilio_fft_plan_create(uint16_t n) {
    if (n < 2 || n > 8192 || (n & (n - 1)) != 0) return NULL;

    struct noctilio_fft_ctx *ctx = (struct noctilio_fft_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

    ctx->plan.n = n;
    ctx->plan.log2_n = 0;
    uint16_t tmp = n;
    while (tmp > 1) { ctx->plan.log2_n++; tmp >>= 1; }

    /* Pre-compute twiddle factors */
    ctx->twiddles = (float *)malloc(n * 2 * sizeof(float));
    if (!ctx->twiddles) { free(ctx); return NULL; }

    for (uint16_t k = 0; k < n; k++) {
        float angle = -2.0f * (float)M_PI * (float)k / (float)n;
        ctx->twiddles[k * 2]     = cosf(angle);
        ctx->twiddles[k * 2 + 1] = sinf(angle);
    }

    return &ctx->plan;
}

void noctilio_fft_plan_destroy(noctilio_fft_plan_t *plan) {
    if (!plan) return;
    struct noctilio_fft_ctx *ctx = (struct noctilio_fft_ctx *)plan;
    if (ctx->twiddles) free(ctx->twiddles);
    free(ctx);
}

/**
 * Radix-2 DIT FFT — reference scalar implementation.
 * Input/output: interleaved [re0, im0, re1, im1, ...]
 */
void noctilio_fft_forward(noctilio_fft_plan_t *plan, float *data) {
    if (!plan || !data) return;

    struct noctilio_fft_ctx *ctx = (struct noctilio_fft_ctx *)plan;
    uint16_t n = plan->n;
    uint8_t log2_n = plan->log2_n;

    /* Bit-reversal permutation */
    for (uint16_t i = 0; i < n; i++) {
        uint16_t rev = 0;
        uint16_t x = i;
        for (uint8_t j = 0; j < log2_n; j++) {
            rev = (rev << 1) | (x & 1);
            x >>= 1;
        }
        if (i < rev) {
            float tmp_r = data[i * 2];
            float tmp_i = data[i * 2 + 1];
            data[i * 2]     = data[rev * 2];
            data[i * 2 + 1] = data[rev * 2 + 1];
            data[rev * 2]     = tmp_r;
            data[rev * 2 + 1] = tmp_i;
        }
    }

    /* Butterfly stages — using pre-computed twiddle factors */
    for (uint8_t stage = 1; stage <= log2_n; stage++) {
        uint16_t m = 1 << stage;
        uint16_t half_m = m >> 1;
        uint16_t twiddle_stride = n / m;

        for (uint16_t k = 0; k < n; k += m) {
            for (uint16_t j = 0; j < half_m; j++) {
                uint16_t tw_idx = j * twiddle_stride;
                float w_r = ctx->twiddles[tw_idx * 2];
                float w_i = ctx->twiddles[tw_idx * 2 + 1];

                uint16_t idx1 = (k + j) * 2;
                uint16_t idx2 = (k + j + half_m) * 2;

                float t_r = w_r * data[idx2]     - w_i * data[idx2 + 1];
                float t_i = w_r * data[idx2 + 1] + w_i * data[idx2];

                data[idx2]     = data[idx1]     - t_r;
                data[idx2 + 1] = data[idx1 + 1] - t_i;
                data[idx1]     = data[idx1]     + t_r;
                data[idx1 + 1] = data[idx1 + 1] + t_i;
            }
        }
    }
}

void noctilio_fft_inverse(noctilio_fft_plan_t *plan, float *data) {
    if (!plan || !data) return;
    uint16_t n = plan->n;

    /* Conjugate input */
    for (uint16_t i = 0; i < n; i++) {
        data[i * 2 + 1] = -data[i * 2 + 1];
    }

    noctilio_fft_forward(plan, data);

    /* Conjugate + scale by 1/N */
    float scale = 1.0f / (float)n;
    for (uint16_t i = 0; i < n; i++) {
        data[i * 2]     *= scale;
        data[i * 2 + 1] = -data[i * 2 + 1] * scale;
    }
}

/* ── Packed real FFT (audit P1) ───────────────────────────────────────────
 *
 * A real length-N signal's complex spectrum is conjugate-symmetric, so
 * only bins 0..N/2 are unique. The standard packing: interpret the input
 * as N/2 complex values c[m] = x[2m] + j*x[2m+1], run the existing complex
 * kernel at size M = N/2 to get C[k] = A[k] + j*B[k] (A, B the DFTs of the
 * even/odd subsequences), then split:
 *
 *   A[k] = (C[k] + conj(C[M-k])) / 2
 *   B[k] = (C[k] - conj(C[M-k])) / (2j)
 *   X[k] = A[k] + W_N^k * B[k],  W_N^k = exp(-j*2*pi*k/N)
 *
 * for k = 0..M (indices mod M). Bins 0 and M come out purely real.
 */

struct noctilio_rfft_ctx {
    noctilio_rfft_plan_t plan;  /* must be first — allows opaque pointer cast */
    noctilio_fft_plan_t *half;  /* owned complex plan for M = N/2 */
    float *split_tw;            /* 2*(M+1) floats: W_N^k re/im for k = 0..M */
};

noctilio_rfft_plan_t *noctilio_rfft_plan_create(uint16_t n) {
    if (n < 32 || n > 8192 || (n & (n - 1)) != 0) return NULL;

    struct noctilio_rfft_ctx *ctx = (struct noctilio_rfft_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

    uint16_t m = (uint16_t)(n >> 1);

    ctx->half = noctilio_fft_plan_create(m);
    if (!ctx->half) { free(ctx); return NULL; }

    /* Split twiddles W_N^k = cos(2*pi*k/N) - j*sin(2*pi*k/N), k = 0..M.
     * Precomputed once here so the render path does no trigonometry. */
    ctx->split_tw = (float *)malloc((size_t)(m + 1u) * 2u * sizeof(float));
    if (!ctx->split_tw) {
        noctilio_fft_plan_destroy(ctx->half);
        free(ctx);
        return NULL;
    }
    for (uint16_t k = 0; k <= m; k++) {
        float angle = 2.0f * (float)M_PI * (float)k / (float)n;
        ctx->split_tw[k * 2]     = cosf(angle);
        ctx->split_tw[k * 2 + 1] = -sinf(angle);
    }

    ctx->plan.n = n;
    ctx->plan.log2_n = 0;
    uint16_t tmp = n;
    while (tmp > 1) { ctx->plan.log2_n++; tmp >>= 1; }
    ctx->plan.pad = 0;

    return &ctx->plan;
}

void noctilio_rfft_plan_destroy(noctilio_rfft_plan_t *plan) {
    if (!plan) return;
    struct noctilio_rfft_ctx *ctx = (struct noctilio_rfft_ctx *)plan;
    if (ctx->half) noctilio_fft_plan_destroy(ctx->half);
    free(ctx->split_tw);
    free(ctx);
}

noctilio_fft_plan_t *noctilio_rfft_half_plan(noctilio_rfft_plan_t *plan) {
    if (!plan) return NULL;
    return ((struct noctilio_rfft_ctx *)plan)->half;
}

void noctilio_rfft_split(noctilio_rfft_plan_t *plan, const float *a, float *out) {
    if (!plan || !a || !out) return;

    struct noctilio_rfft_ctx *ctx = (struct noctilio_rfft_ctx *)plan;
    uint16_t m = (uint16_t)(plan->n >> 1);
    const float *tw = ctx->split_tw;
    uint16_t k;

    for (k = 0; k <= m; k++) {
        /* C[k] and conj(C[M-k]), indices mod M (k = 0 and k = M both read
         * C[0], which is why @p a and @p out must not alias). */
        uint16_t i1 = (k == m) ? 0u : k;
        uint16_t i2 = (k == 0u || k == m) ? 0u : (uint16_t)(m - k);
        float cr1 = a[i1 * 2];
        float ci1 = a[i1 * 2 + 1];
        float cr2 = a[i2 * 2];
        float ci2 = a[i2 * 2 + 1];
        /* Even part A = (C[k] + conj(C[M-k])) / 2. */
        float ar = 0.5f * (cr1 + cr2);
        float ai = 0.5f * (ci1 - ci2);
        /* Odd part B = (C[k] - conj(C[M-k])) / (2j) = Di - j*Dr. */
        float br = 0.5f * (ci1 + ci2);
        float bi = -0.5f * (cr1 - cr2);
        /* X[k] = A[k] + W_N^k * B[k]. */
        float wr = tw[k * 2];
        float wi = tw[k * 2 + 1];
        float xr = ar + wr * br - wi * bi;
        float xi = ai + wr * bi + wi * br;
        if (k == 0u || k == m) {
            /* DC and Nyquist are exactly real; the computed xi is only
             * float dust (e.g. -sin(pi)*Br), so pin it rather than leak
             * ~1e-8 of imaginary energy into a bin the complex path
             * reports as (near-)exactly real. */
            xi = 0.0f;
        }
        out[k * 2]     = xr;
        out[k * 2 + 1] = xi;
    }
}

void noctilio_rfft_forward(noctilio_rfft_plan_t *plan, const float *in,
                           float *work, float *out) {
    if (!plan || !in || !work || !out) return;

    struct noctilio_rfft_ctx *ctx = (struct noctilio_rfft_ctx *)plan;
    uint16_t m = (uint16_t)(plan->n >> 1);

    /* Pack: c[mm] = x[2*mm] + j*x[2*mm+1]. */
    for (uint16_t mm = 0; mm < m; mm++) {
        work[mm * 2]     = in[mm * 2];
        work[mm * 2 + 1] = in[mm * 2 + 1];
    }
    noctilio_fft_forward(ctx->half, work);
    noctilio_rfft_split(plan, work, out);
}
