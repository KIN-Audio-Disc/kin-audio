/**
 * @file test_spectro_peaks.c
 * @brief Waveform peak envelope (audit P2): min/max/RMS over the tile grid.
 *
 * A constant 0.5 DC, a ramp, and a full-scale sine produce the expected
 * envelope values at the expected tile_x alignment; the open (incomplete)
 * tile and never-pushed levels report NOCTILIO_ERR_NOT_FOUND, never
 * silence; overwritten history reports NOT_FOUND too.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Two levels, tiny hops so tiles complete fast:
 *   L0: fft 64  / hop 64 -> tile = 128*64  = 8192 frames
 *   L1: fft 128 / hop 32 -> tile = 128*32  = 4096 frames */
#define PK_L0_TILE 8192u
#define PK_L1_TILE 4096u

static noctilio_spectro_config_t pk_cfg(uint32_t max_tiles) {
  noctilio_spectro_config_t c;
  memset(&c, 0, sizeof(c));
  c.sample_rate = 48000;
  c.base_fft_size = 64;
  c.base_hop = 64;
  c.num_levels = 2;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = max_tiles;
  c.max_history_s = 0;
  return c;
}

static void push_const(float v, uint32_t n) {
  /* Uneven chunks: the envelope must not depend on push boundaries. */
  static const uint32_t chunks[] = {1u, 7u, 100u, 3000u, 513u};
  uint32_t done = 0, ci = 0;
  while (done < n) {
    uint32_t m = chunks[ci++ % 5u];
    noctilio_stereo_f32_t *b;
    uint32_t i;
    if (m > n - done)
      m = n - done;
    b = (noctilio_stereo_f32_t *)malloc((size_t)m * sizeof(*b));
    assert(b);
    for (i = 0; i < m; i++) {
      b[i].left = v;
      b[i].right = v;
    }
    assert(noctilio_spectro_push(b, m) == NOCTILIO_OK);
    free(b);
    done += m;
  }
}

/* DC 0.5: every completed tile reads exactly {0.5, 0.5, 0.5}. */
static void test_dc_peaks(void) {
  noctilio_spectro_config_t c = pk_cfg(64);
  noctilio_peaks_t p;
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);

  /* Nothing completed yet: NOT_FOUND, never silence. */
  assert(noctilio_spectro_peaks(0, 0, &p) == NOCTILIO_ERR_NOT_FOUND);

  push_const(0.5f, PK_L0_TILE); /* one L0 tile, two L1 tiles */

  assert(noctilio_spectro_peaks(0, 0, &p) == NOCTILIO_OK);
  assert(fabsf(p.min - 0.5f) < 1e-6f);
  assert(fabsf(p.max - 0.5f) < 1e-6f);
  assert(fabsf(p.rms - 0.5f) < 1e-6f);
  /* L0 tile 1 is still open: NOT_FOUND. */
  assert(noctilio_spectro_peaks(0, 1, &p) == NOCTILIO_ERR_NOT_FOUND);
  /* L1 completed two tiles over the same frames. */
  assert(noctilio_spectro_peaks(1, 0, &p) == NOCTILIO_OK);
  assert(fabsf(p.rms - 0.5f) < 1e-6f);
  assert(noctilio_spectro_peaks(1, 1, &p) == NOCTILIO_OK);
  assert(fabsf(p.min - 0.5f) < 1e-6f && fabsf(p.max - 0.5f) < 1e-6f);
  assert(noctilio_spectro_peaks(1, 2, &p) == NOCTILIO_ERR_NOT_FOUND);

  noctilio_spectro_shutdown();
  printf("  PASS: %s\n", __func__);
}

/* Ramp 0..1 over exactly one L0 tile: min 0, max 1, rms ~= 1/sqrt(3). */
static void test_ramp_peaks(void) {
  noctilio_spectro_config_t c = pk_cfg(64);
  noctilio_stereo_f32_t *b;
  noctilio_peaks_t p;
  double sumsq = 0.0;
  uint32_t i;
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  b = (noctilio_stereo_f32_t *)malloc((size_t)PK_L0_TILE * sizeof(*b));
  assert(b);
  for (i = 0; i < PK_L0_TILE; i++) {
    float v = (float)i / (float)(PK_L0_TILE - 1u);
    b[i].left = v;
    b[i].right = v;
    sumsq += (double)v * (double)v;
  }
  assert(noctilio_spectro_push(b, PK_L0_TILE) == NOCTILIO_OK);
  free(b);
  assert(noctilio_spectro_peaks(0, 0, &p) == NOCTILIO_OK);
  assert(fabsf(p.min - 0.0f) < 1e-6f);
  assert(fabsf(p.max - 1.0f) < 1e-6f);
  assert(fabsf(p.rms - (float)sqrt(sumsq / (double)PK_L0_TILE)) < 1e-5f);
  noctilio_spectro_shutdown();
  printf("  PASS: %s (rms %g, expect ~%g)\n", __func__, (double)p.rms,
         sqrt(sumsq / (double)PK_L0_TILE));
}

/* Full-scale sine, 8 integer cycles per L0 tile: min -1, max +1,
 * rms sqrt(1/2). Integer cycles make the expectations exact. */
static void test_sine_peaks(void) {
  noctilio_spectro_config_t c = pk_cfg(64);
  noctilio_stereo_f32_t *b;
  noctilio_peaks_t p;
  uint32_t i;
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  b = (noctilio_stereo_f32_t *)malloc((size_t)PK_L0_TILE * sizeof(*b));
  assert(b);
  for (i = 0; i < PK_L0_TILE; i++) {
    float v = sinf(2.0f * (float)M_PI * 8.0f * (float)i / (float)PK_L0_TILE);
    b[i].left = v;
    b[i].right = v;
  }
  assert(noctilio_spectro_push(b, PK_L0_TILE) == NOCTILIO_OK);
  free(b);
  assert(noctilio_spectro_peaks(0, 0, &p) == NOCTILIO_OK);
  assert(fabsf(p.min - -1.0f) < 1e-4f);
  assert(fabsf(p.max - 1.0f) < 1e-4f);
  assert(fabsf(p.rms - 0.70710678f) < 1e-4f);
  noctilio_spectro_shutdown();
  printf("  PASS: %s (min %g max %g rms %g)\n", __func__, (double)p.min,
         (double)p.max, (double)p.rms);
}

/* Alignment: peaks tile t covers [t*128*hop, (t+1)*128*hop) — put a lone
 * spike in tile 2 and nowhere else, then only tile 2 may see it. */
static void test_alignment(void) {
  noctilio_spectro_config_t c = pk_cfg(64);
  noctilio_stereo_f32_t *b;
  noctilio_peaks_t p;
  const uint32_t n = 3u * PK_L0_TILE;
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  b = (noctilio_stereo_f32_t *)calloc(n, sizeof(*b));
  assert(b);
  /* Single spike at the first frame of L0 tile 2. */
  b[2u * PK_L0_TILE].left = 0.9f;
  b[2u * PK_L0_TILE].right = 0.9f;
  assert(noctilio_spectro_push(b, n) == NOCTILIO_OK);
  free(b);
  assert(noctilio_spectro_peaks(0, 0, &p) == NOCTILIO_OK);
  assert(p.max == 0.0f && p.min == 0.0f);
  assert(noctilio_spectro_peaks(0, 1, &p) == NOCTILIO_OK);
  assert(p.max == 0.0f && p.min == 0.0f);
  assert(noctilio_spectro_peaks(0, 2, &p) == NOCTILIO_OK);
  assert(fabsf(p.max - 0.9f) < 1e-6f);
  assert(p.min == 0.0f);
  assert(noctilio_spectro_peaks(0, 3, &p) == NOCTILIO_ERR_NOT_FOUND);
  noctilio_spectro_shutdown();
  printf("  PASS: %s\n", __func__);
}

/* Bounded history: with a tiny cache share, old tiles fall out and read
 * NOT_FOUND instead of stale data. */
static void test_eviction(void) {
  noctilio_spectro_config_t c = pk_cfg(8); /* cap 4 per level */
  noctilio_peaks_t p;
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  push_const(0.25f, 6u * PK_L0_TILE); /* L0 tiles 0..5 complete */
  assert(noctilio_spectro_peaks(0, 5, &p) == NOCTILIO_OK);
  assert(fabsf(p.rms - 0.25f) < 1e-6f);
  assert(noctilio_spectro_peaks(0, 3, &p) == NOCTILIO_OK);
  assert(noctilio_spectro_peaks(0, 2, &p) == NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_spectro_peaks(0, 1, &p) == NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_spectro_peaks(0, 0, &p) == NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_spectro_peaks(0, 6, &p) == NOCTILIO_ERR_NOT_FOUND);
  noctilio_spectro_shutdown();
  printf("  PASS: %s\n", __func__);
}

/* Error surface: bad level, NULL out, uninitialised engine. */
static void test_errors(void) {
  noctilio_spectro_config_t c = pk_cfg(64);
  noctilio_peaks_t p;
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  assert(noctilio_spectro_peaks(2, 0, &p) == NOCTILIO_ERR_PARAM);
  assert(noctilio_spectro_peaks(0, 0, NULL) == NOCTILIO_ERR_PARAM);
  noctilio_spectro_shutdown();
  assert(noctilio_spectro_peaks(0, 0, &p) == NOCTILIO_ERR_STATE);
  printf("  PASS: %s\n", __func__);
}

int main(void) {
  printf("test_spectro_peaks:\n");
  test_dc_peaks();
  test_ramp_peaks();
  test_sine_peaks();
  test_alignment();
  test_eviction();
  test_errors();
  printf("  All passed.\n");
  return 0;
}
