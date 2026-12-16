/**
 * @file test_rfft.c
 * @brief Packed real FFT (audit P1): differential vs the full complex path.
 *
 * For sizes {256, 1024, 4096} x signals {impulse, DC, exact-bin tone,
 * deterministic LCG noise}, every unique bin 0..N/2 from
 * noctilio_rfft_forward must match the full 2N complex transform of the
 * same real input within a tight float tolerance. If the paths disagree
 * beyond tolerance the PACKED path is wrong — the tolerance is never
 * widened to hide it.
 *
 * Plus adjacency/DC/tone sanity: the peak lands in the expected bin, and
 * the DC/Nyquist imaginaries are exactly +0.0f per the output contract.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Tolerance: absolute |packed - complex| per re/im component. Chosen from
 * the measured max diff (printed below) with ~10x headroom — float FFT
 * rounding at N=4096 is ~1e-4 absolute on unit-scale signals, so anything
 * above this is a real algorithmic divergence, not rounding. */
#define RFFT_TOL 1e-3f

static float g_max_diff;
static const char *g_max_where;

static void note_diff(float d, const char *where) {
  if (d > g_max_diff) {
    g_max_diff = d;
    g_max_where = where;
  }
}

/* Deterministic LCG noise in [-0.5, 0.5). */
static void gen_noise(float *x, uint32_t n, uint32_t seed) {
  uint32_t s = seed;
  uint32_t i;
  for (i = 0; i < n; i++) {
    s = s * 1664525u + 1013904223u;
    x[i] = (float)((s >> 8) & 0xFFFFu) / 65535.0f - 0.5f;
  }
}

static void check_one(uint16_t n, const float *x, const char *signame) {
  uint16_t m = (uint16_t)(n >> 1);
  uint16_t k;
  float *cplx = (float *)malloc((size_t)n * 2u * sizeof(float));
  float *work = (float *)malloc((size_t)n * sizeof(float));
  float *out = (float *)malloc((size_t)(n + 2u) * sizeof(float));
  noctilio_fft_plan_t *cp;
  noctilio_rfft_plan_t *rp;
  assert(cplx && work && out);

  cp = noctilio_fft_plan_create(n);
  rp = noctilio_rfft_plan_create(n);
  assert(cp && rp);
  assert(rp->n == n);
  /* Borrowed half plan is the M-point complex plan, owned by the rplan. */
  assert(noctilio_rfft_half_plan(rp) != NULL);
  assert(noctilio_rfft_half_plan(rp)->n == m);
  assert(noctilio_rfft_half_plan(NULL) == NULL);

  for (k = 0; k < n; k++) {
    cplx[k * 2] = x[k];
    cplx[k * 2 + 1] = 0.0f;
  }
  noctilio_fft_forward(cp, cplx);
  noctilio_rfft_forward(rp, x, work, out);

  for (k = 0; k <= m; k++) {
    float dr = fabsf(out[k * 2] - cplx[k * 2]);
    float di = fabsf(out[k * 2 + 1] - cplx[k * 2 + 1]);
    note_diff(dr, signame);
    note_diff(di, signame);
    if (dr > RFFT_TOL || di > RFFT_TOL) {
      printf("  DIVERGENCE N=%u sig=%s bin=%u: packed=(%g,%g) complex=(%g,%g)\n",
             n, signame, k, out[k * 2], out[k * 2 + 1], cplx[k * 2],
             cplx[k * 2 + 1]);
      assert(0 && "packed rFFT diverges from the complex path");
    }
  }

  noctilio_fft_plan_destroy(cp);
  noctilio_rfft_plan_destroy(rp);
  free(cplx);
  free(work);
  free(out);
  printf("  PASS: N=%-5u sig=%-7s bins 0..%u match (tol %g)\n", n, signame, m,
         (double)RFFT_TOL);
}

static void test_differential(void) {
  static const uint16_t sizes[] = {256, 1024, 4096};
  size_t si, i;
  for (si = 0; si < 3; si++) {
    uint16_t n = sizes[si];
    float *x = (float *)malloc((size_t)n * sizeof(float));
    assert(x);
    /* Impulse. */
    memset(x, 0, (size_t)n * sizeof(float));
    x[0] = 1.0f;
    check_one(n, x, "impulse");
    /* DC. */
    for (i = 0; i < n; i++)
      x[i] = 1.0f;
    check_one(n, x, "dc");
    /* Exact-bin tone, bin 7, amplitude 0.7. */
    for (i = 0; i < n; i++)
      x[i] = 0.7f * cosf(2.0f * (float)M_PI * 7.0f * (float)i / (float)n);
    check_one(n, x, "tone7");
    /* Noise. */
    gen_noise(x, n, 0x51EDu + n);
    check_one(n, x, "noise");
    free(x);
  }
  printf("  max |packed-complex| observed: %g (%s)\n", (double)g_max_diff,
         g_max_where ? g_max_where : "?");
}

/* DC: bin 0 == N exactly-ish, everything else ~0, imags of 0/Nyquist +0. */
static void test_dc_sanity(void) {
  const uint16_t n = 1024;
  float *x = (float *)malloc((size_t)n * sizeof(float));
  float *work = (float *)malloc((size_t)n * sizeof(float));
  float *out = (float *)malloc((size_t)(n + 2u) * sizeof(float));
  noctilio_rfft_plan_t *rp = noctilio_rfft_plan_create(n);
  uint16_t m = n >> 1, k;
  assert(x && work && out && rp);
  memset(x, 0, (size_t)n * sizeof(float));
  for (k = 0; k < n; k++)
    x[k] = 1.0f;
  noctilio_rfft_forward(rp, x, work, out);
  assert(fabsf(out[0] - (float)n) < 1e-2f);
  assert(out[1] == 0.0f);
  assert(out[m * 2 + 1] == 0.0f);
  for (k = 1; k <= m; k++) {
    float mag = sqrtf(out[k * 2] * out[k * 2] + out[k * 2 + 1] * out[k * 2 + 1]);
    assert(mag < 1e-2f);
  }
  noctilio_rfft_plan_destroy(rp);
  free(x);
  free(work);
  free(out);
  printf("  PASS: %s\n", __func__);
}

/* Tone at bin k: argmax of |X| is exactly k; neighbours are far below. */
static void test_tone_peak_bin(void) {
  const uint16_t n = 1024;
  const uint16_t want = 96;
  float *x = (float *)malloc((size_t)n * sizeof(float));
  float *work = (float *)malloc((size_t)n * sizeof(float));
  float *out = (float *)malloc((size_t)(n + 2u) * sizeof(float));
  noctilio_rfft_plan_t *rp = noctilio_rfft_plan_create(n);
  uint16_t m = n >> 1, k, argmax = 0;
  float best = -1.0f;
  assert(x && work && out && rp);
  for (k = 0; k < n; k++)
    x[k] = cosf(2.0f * (float)M_PI * (float)want * (float)k / (float)n);
  noctilio_rfft_forward(rp, x, work, out);
  for (k = 0; k <= m; k++) {
    float mag = sqrtf(out[k * 2] * out[k * 2] + out[k * 2 + 1] * out[k * 2 + 1]);
    if (mag > best) {
      best = mag;
      argmax = k;
    }
  }
  printf("  tone peak: want bin %u, got bin %u (mag %g)\n", want, argmax,
         (double)best);
  assert(argmax == want);
  /* Exact-bin rectangular tone: neighbours are float dust, not leakage. */
  assert(fabsf(out[(want - 1u) * 2]) < 1e-2f);
  assert(fabsf(out[(want + 1u) * 2]) < 1e-2f);
  /* Magnitude is N/2 for a full-scale cosine. */
  assert(fabsf(best - (float)n / 2.0f) < 1.0f);
  noctilio_rfft_plan_destroy(rp);
  free(x);
  free(work);
  free(out);
  printf("  PASS: %s\n", __func__);
}

/* Impulse: every bin magnitude is exactly 1 (flat spectrum). */
static void test_impulse_flat(void) {
  const uint16_t n = 256;
  float *x = (float *)calloc(n, sizeof(float));
  float *work = (float *)malloc((size_t)n * sizeof(float));
  float *out = (float *)malloc((size_t)(n + 2u) * sizeof(float));
  noctilio_rfft_plan_t *rp = noctilio_rfft_plan_create(n);
  uint16_t m = n >> 1, k;
  assert(x && work && out && rp);
  x[0] = 1.0f;
  noctilio_rfft_forward(rp, x, work, out);
  for (k = 0; k <= m; k++) {
    float mag = sqrtf(out[k * 2] * out[k * 2] + out[k * 2 + 1] * out[k * 2 + 1]);
    assert(fabsf(mag - 1.0f) < 1e-4f);
  }
  noctilio_rfft_plan_destroy(rp);
  free(x);
  free(work);
  free(out);
  printf("  PASS: %s\n", __func__);
}

static void test_plan_validation(void) {
  assert(noctilio_rfft_plan_create(0) == NULL);
  assert(noctilio_rfft_plan_create(16) == NULL); /* below minimum */
  assert(noctilio_rfft_plan_create(24) == NULL); /* not power of two */
  assert(noctilio_rfft_plan_create(100) == NULL);
  assert(noctilio_rfft_plan_create(16384) == NULL); /* above maximum */
  /* Two plans that must exist: create, assert, and DESTROY them. The destroy
   * calls used to be missing, which leaked ~65 KB. Nothing caught it locally
   * because macOS ships LeakSanitizer off by default; the Linux CI runs it
   * under ASan and has been red since the test was written. A test that leaks
   * is a test that cannot gate a library whose whole claim is "no heap in the
   * hot path" — destroy is part of the assertion, not tidying up. */
  {
    noctilio_rfft_plan_t *p32 = noctilio_rfft_plan_create(32);
    noctilio_rfft_plan_t *p8k = noctilio_rfft_plan_create(8192);
    assert(p32 != NULL);
    assert(p8k != NULL);
    noctilio_rfft_plan_destroy(p32);
    noctilio_rfft_plan_destroy(p8k);
  }
  noctilio_rfft_plan_destroy(NULL); /* safe */
  {
    noctilio_rfft_plan_t *rp = noctilio_rfft_plan_create(64);
    assert(rp && rp->n == 64);
    noctilio_rfft_plan_destroy(rp);
  }
  /* NULL guards: no crash. */
  noctilio_rfft_forward(NULL, NULL, NULL, NULL);
  noctilio_rfft_split(NULL, NULL, NULL);
  printf("  PASS: %s\n", __func__);
}

int main(void) {
  printf("test_rfft:\n");
  test_plan_validation();
  test_differential();
  test_dc_sanity();
  test_tone_peak_bin();
  test_impulse_flat();
  printf("  All passed.\n");
  return 0;
}
