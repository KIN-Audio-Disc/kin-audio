/**
 * @file test_bus_meter.c
 * @brief Stereo correlation + RMS-dBFS / sample-peak metering (audit P3/P4).
 *
 * Fully correlated (+1), anti-correlated (-1), uncorrelated (~0), and a
 * known-amplitude RMS/peak readout — all through the real
 * noctilio_bus_process path (flat bus: 0 dB gain, centred balance, signals
 * below the limiter threshold so the bus passes them through).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PASS() printf("  PASS: %s\n", __func__)
#define N 480u /* 10 ms at 48 kHz; 100 Hz tones complete exactly 1 cycle */

/* Flat bus, signals pass through untouched. Amplitudes stay below the
 * -0.3 dBFS limiter threshold so the limiter never engages. */
static void bus_init(void) {
  noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_bus_set_volume(0.0f) == NOCTILIO_OK);
  assert(noctilio_bus_set_balance(0.0f) == NOCTILIO_OK);
}

static void test_no_data(void) {
  float c, rl, rr, pl, pr;
  bus_init();
  /* Fresh init resets the meter: unknown, never silence. */
  assert(noctilio_bus_correlation(&c) == NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_bus_levels(&rl, &rr, &pl, &pr) == NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_bus_correlation(NULL) == NOCTILIO_ERR_PARAM);
  assert(noctilio_bus_levels(&rl, &rr, &pl, NULL) == NOCTILIO_ERR_PARAM);
  noctilio_shutdown();
  PASS();
}

static void test_correlated(void) {
  noctilio_stereo_f32_t buf[N];
  float c;
  uint32_t i;
  bus_init();
  for (i = 0; i < N; i++) {
    buf[i].left = 0.5f;
    buf[i].right = 0.5f;
  }
  noctilio_bus_process(buf, N);
  assert(noctilio_bus_correlation(&c) == NOCTILIO_OK);
  printf("  correlated L=R: %g\n", (double)c);
  assert(fabsf(c - 1.0f) < 1e-6f);
  noctilio_shutdown();
  PASS();
}

static void test_anticorrelated(void) {
  noctilio_stereo_f32_t buf[N];
  float c;
  uint32_t i;
  bus_init();
  for (i = 0; i < N; i++) {
    buf[i].left = 0.5f;
    buf[i].right = -0.5f;
  }
  noctilio_bus_process(buf, N);
  assert(noctilio_bus_correlation(&c) == NOCTILIO_OK);
  printf("  anti-correlated L=-R: %g\n", (double)c);
  assert(fabsf(c + 1.0f) < 1e-6f);
  noctilio_shutdown();
  PASS();
}

static void test_uncorrelated(void) {
  /* Quadrature 100 Hz tones over exactly 1 cycle: orthogonal, corr ~ 0. */
  noctilio_stereo_f32_t buf[N];
  float c;
  uint32_t i;
  bus_init();
  for (i = 0; i < N; i++) {
    float t = (float)i / 48000.0f;
    buf[i].left = 0.5f * sinf(2.0f * (float)M_PI * 100.0f * t);
    buf[i].right = 0.5f * cosf(2.0f * (float)M_PI * 100.0f * t);
  }
  noctilio_bus_process(buf, N);
  assert(noctilio_bus_correlation(&c) == NOCTILIO_OK);
  printf("  quadrature tones: %g\n", (double)c);
  assert(fabsf(c) < 1e-3f);
  noctilio_shutdown();
  PASS();
}

static void test_levels_known_amplitude(void) {
  /* DC 0.5: RMS = 0.5 -> 20*log10(0.5) = -6.0206 dBFS, peak 0.5. */
  noctilio_stereo_f32_t buf[N];
  float rl, rr, pl, pr;
  uint32_t i;
  bus_init();
  for (i = 0; i < N; i++) {
    buf[i].left = 0.5f;
    buf[i].right = 0.25f;
  }
  noctilio_bus_process(buf, N);
  assert(noctilio_bus_levels(&rl, &rr, &pl, &pr) == NOCTILIO_OK);
  printf("  levels: L %g dBFS peak %g | R %g dBFS peak %g\n", (double)rl,
         (double)pl, (double)rr, (double)pr);
  assert(fabsf(rl - -6.0206f) < 1e-3f);
  assert(fabsf(rr - -12.0412f) < 1e-3f);
  assert(fabsf(pl - 0.5f) < 1e-6f);
  assert(fabsf(pr - 0.25f) < 1e-6f);
  noctilio_shutdown();
  PASS();
}

static void test_silence(void) {
  /* Digital silence: RMS reads -INFINITY, peaks 0, correlation 0 (0/0). */
  noctilio_stereo_f32_t buf[N];
  float c, rl, rr, pl, pr;
  uint32_t i;
  bus_init();
  for (i = 0; i < N; i++) {
    buf[i].left = 0.0f;
    buf[i].right = 0.0f;
  }
  noctilio_bus_process(buf, N);
  assert(noctilio_bus_correlation(&c) == NOCTILIO_OK);
  assert(c == 0.0f);
  assert(noctilio_bus_levels(&rl, &rr, &pl, &pr) == NOCTILIO_OK);
  assert(isinf(rl) && rl < 0.0f);
  assert(isinf(rr) && rr < 0.0f);
  assert(pl == 0.0f && pr == 0.0f);
  noctilio_shutdown();
  PASS();
}

static void test_accumulates_across_calls(void) {
  /* Two half-calls meter identically to one whole call. */
  noctilio_stereo_f32_t buf[N];
  float c1, c2;
  uint32_t i;
  bus_init();
  for (i = 0; i < N; i++) {
    float t = (float)i / 48000.0f;
    buf[i].left = 0.4f * sinf(2.0f * (float)M_PI * 100.0f * t);
    buf[i].right = 0.4f * sinf(2.0f * (float)M_PI * 100.0f * t);
  }
  noctilio_bus_process(buf, N);
  assert(noctilio_bus_correlation(&c1) == NOCTILIO_OK);

  noctilio_bus_meter_reset();
  noctilio_bus_process(buf, N / 2);
  noctilio_bus_process(buf + N / 2, N - N / 2);
  assert(noctilio_bus_correlation(&c2) == NOCTILIO_OK);
  assert(fabsf(c1 - c2) < 1e-6f);
  assert(fabsf(c2 - 1.0f) < 1e-6f);

  /* Reset returns to unknown. */
  noctilio_bus_meter_reset();
  assert(noctilio_bus_correlation(&c2) == NOCTILIO_ERR_NOT_FOUND);
  noctilio_shutdown();
  PASS();
}

int main(void) {
  printf("test_bus_meter:\n");
  test_no_data();
  test_correlated();
  test_anticorrelated();
  test_uncorrelated();
  test_levels_known_amplitude();
  test_silence();
  test_accumulates_across_calls();
  printf("  All passed.\n");
  return 0;
}
