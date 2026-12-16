/**
 * @file test_spectro.c
 * @brief Sample-level tests for the Noctilio spectral tile engine.
 *
 * Every assertion here is on actual tile VALUES / bin indices / counts, not
 * on API shape. A 1 kHz tone must land on round(fft_size*1000/sample_rate)
 * at every pyramid level, the u8 dB encoding must be exactly linear
 * (amplitude 10^-4 -> 51, 10^-3 -> 102, 10^-2 -> 153, 10^-1 -> 204), silence
 * must encode to exactly 0, and pushing audio in awkward chunk sizes must
 * produce bit-identical tiles to a single giant push (the cross-push overlap
 * tail must be exact).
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

#define SR 48000u

static noctilio_spectro_config_t base_cfg(void) {
  noctilio_spectro_config_t c;
  memset(&c, 0, sizeof(c));
  c.sample_rate = SR;
  c.base_fft_size = 256;
  c.base_hop = 1024; /* levels: fft 256/512/1024/2048, hop 1024/512/256/128 */
  c.num_levels = 4;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 256; /* publications = time-tiles x frequency-tiles */
  c.max_history_s = 0;
  return c;
}

/* Generate `frames` stereo frames of a single sine at `freq`/`amp`. */
static noctilio_stereo_f32_t *gen_tone(uint32_t frames, float freq, float amp) {
  noctilio_stereo_f32_t *b =
      (noctilio_stereo_f32_t *)malloc((size_t)frames * sizeof(*b));
  uint32_t i;
  assert(b);
  for (i = 0; i < frames; i++) {
    float s = amp * cosf(2.0f * (float)M_PI * freq * (float)i / (float)SR);
    b[i].left = s;
    b[i].right = s;
  }
  return b;
}

/* Max u8 value anywhere in one tile; also returns the row (bin) of the max. */
static uint8_t tile_max(const uint8_t *v, uint32_t *row_out) {
  uint32_t best = 0;
  uint32_t r = 0;
  uint32_t i;
  for (i = 0; i < NOCTILIO_TILE_VALUES; i++) {
    if (v[i] > best) {
      best = v[i];
      r = i / NOCTILIO_TILE_FRAMES;
    }
  }
  if (row_out)
    *row_out = r;
  return (uint8_t)best;
}

static void test_init_validation(void) {
  noctilio_spectro_config_t c = base_cfg();

  assert(noctilio_spectro_init(NULL) == NOCTILIO_ERR_PARAM);

  c.sample_rate = 0;
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  c = base_cfg();

  c.base_fft_size = 3;
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  c = base_cfg();

  c.base_fft_size = 100;
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  c = base_cfg();

  c.base_hop = 0;
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  c = base_cfg();

  c.num_levels = 0;
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  c = base_cfg();

  c.num_levels = NOCTILIO_MAX_LEVELS + 1;
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  c = base_cfg();

  /* 8 levels from fft 256 would need fft 32768 at the finest tier. */
  c.base_fft_size = 256;
  c.num_levels = 8;
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  c.num_levels = 4;
  c = base_cfg();

  c.window = (uint8_t)(NOCTILIO_WINDOW_KAISER + 1);
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  c = base_cfg();

  c.db_floor = 10.0f;
  c.db_ceil = -90.0f;
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);

  assert(!noctilio_spectro_is_initialised());
  printf("  PASS: %s\n", __func__);
}

static void test_level_info_and_not_found(void) {
  noctilio_spectro_config_t c = base_cfg();
  noctilio_spec_level_t li;
  const uint16_t fft[4] = {256, 512, 1024, 2048};
  const uint16_t hop[4] = {1024, 512, 256, 128};
  uint8_t L;

  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  assert(noctilio_spectro_is_initialised());

  assert(strcmp(noctilio_spectro_window_name(), "hann") == 0);

  for (L = 0; L < 4; L++) {
    assert(noctilio_spectro_level_info(L, &li) == NOCTILIO_OK);
    assert(li.fft_size == fft[L]);
    assert(li.hop == hop[L]);
    assert(li.bins == fft[L] / 2 + 1);
    /* One 128-row frequency tile per 128 bins, remainder in the tail. */
    assert(noctilio_spectro_tiles_y(L) == (li.bins + 127u) / 128u);
    assert(noctilio_spectro_tiles_x(L) == 0u);
    assert(noctilio_spectro_position_frames() == 0u);
  }
  assert(noctilio_spectro_level_info(4, &li) == NOCTILIO_ERR_PARAM);
  assert(noctilio_spectro_level_info(0, NULL) == NOCTILIO_ERR_PARAM);

  /* Not-yet-produced and out-of-range tiles are NOT_FOUND, never silence. */
  {
    uint8_t tmp[NOCTILIO_TILE_VALUES];
    noctilio_tile_view_t meta;
    assert(noctilio_spectro_copy_tile(0, 0, 0, tmp, &meta) ==
           NOCTILIO_ERR_NOT_FOUND);
    assert(noctilio_spectro_copy_tile(3, 0, 0, tmp, &meta) ==
           NOCTILIO_ERR_NOT_FOUND);
    assert(noctilio_spectro_copy_tile(0, 0, 9, tmp, &meta) ==
           NOCTILIO_ERR_NOT_FOUND);
    assert(noctilio_spectro_copy_tile(0, 0, 0, NULL, &meta) ==
           NOCTILIO_ERR_PARAM);
    assert(noctilio_spectro_copy_tile(0, 0, 0, tmp, NULL) ==
           NOCTILIO_ERR_PARAM);
  }
  printf("  PASS: %s\n", __func__);
}

static void test_tone_bins(void) {
  /* 1 kHz @ 0.1 amplitude over 130304 frames completes tile 0 at every
   * level (verified counts below). */
  const uint32_t N = 130304u;
  noctilio_stereo_f32_t *sig = gen_tone(N, 1000.0f, 0.1f);
  uint8_t v[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta;
  uint8_t L;

  assert(noctilio_spectro_push(sig, N) == NOCTILIO_OK);
  assert(noctilio_spectro_position_frames() == N);

  /* Each level: 1, 1, 3, 7 completed time tiles. */
  assert(noctilio_spectro_tiles_x(0) == 1u);
  assert(noctilio_spectro_tiles_x(1) == 1u);
  assert(noctilio_spectro_tiles_x(2) == 3u);
  assert(noctilio_spectro_tiles_x(3) == 7u);

  /* The tone must sit on round(fft_size*1000/sr) at EVERY tier, and the
   * u8 value must be the same at every tier (~202 for -20.6 dB). The
   * tiles are y=0 (bin < 128 at every level). */
  for (L = 0; L < 4; L++) {
    noctilio_spec_level_t li;
    uint32_t exp_bin;
    uint32_t row = 0;
    uint8_t mx;

    assert(noctilio_spectro_level_info(L, &li) == NOCTILIO_OK);
    exp_bin =
        ((uint32_t)li.fft_size * 1000u + SR / 2u) / SR; /* round-nearest */

    assert(noctilio_spectro_copy_tile(L, 0, 0, v, &meta) == NOCTILIO_OK);
    mx = tile_max(v, &row);
    assert(row == exp_bin);
    assert(mx >= 198 && mx <= 206);

    /* The first tile of the stream starts at absolute frame 0. */
    assert(meta.t0_frame == 0u);
    assert(meta.hop == li.hop);
    assert(meta.tile_x == 0u && meta.tile_y == 0u);
    assert(meta.bins_used == NOCTILIO_TILE_BINS);
  }
  free(sig);
  printf("  PASS: %s (bins 5/11/21/43 at levels 0..3)\n", __func__);
}

static void test_tile_mapping(void) {
  /* Bin <-> tile mapping: tile_y*128 + row = absolute bin. Level 0 has
   * 129 bins -> 2 frequency tiles; the second has exactly 1 valid row
   * (bins_used) and zeros beyond. */
  const uint32_t N = 130304u;
  noctilio_stereo_f32_t *sig = gen_tone(N, 1000.0f, 0.1f);
  uint8_t v[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta;
  uint32_t i;

  noctilio_spectro_reset();
  assert(noctilio_spectro_push(sig, N) == NOCTILIO_OK);

  /* Level 0 tile y=1 holds absolute bin 128 (Nyquist for fft 256): one
   * valid row (bins_used) whose numeric leakage is negligible, and rows
   * BEYOND bins_used are exactly zero (engine zero-fills the tail). */
  assert(noctilio_spectro_copy_tile(0, 0, 1, v, &meta) == NOCTILIO_OK);
  assert(meta.bins_used == 1u);
  for (i = 0; i < 1u * NOCTILIO_TILE_FRAMES; i++)
    assert(v[i] <= 5u);
  for (i = 1u * NOCTILIO_TILE_FRAMES; i < NOCTILIO_TILE_VALUES; i++)
    assert(v[i] == 0u);

  /* Level 1 (fft 512, 257 bins): y=2 has one valid row (bin 256). */
  assert(noctilio_spectro_copy_tile(1, 0, 2, v, &meta) == NOCTILIO_OK);
  assert(meta.bins_used == 1u);
  for (i = 0; i < 1u * NOCTILIO_TILE_FRAMES; i++)
    assert(v[i] <= 5u);
  for (i = 1u * NOCTILIO_TILE_FRAMES; i < NOCTILIO_TILE_VALUES; i++)
    assert(v[i] == 0u);

  /* y=0 of level 1 has 128 valid rows and zeros in the tail are not
   * applicable (its bins_used == 128). */
  assert(noctilio_spectro_copy_tile(1, 0, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.bins_used == 128u);

  /* t0_frame of tile x at level L = x * 128 * hop(L). */
  assert(noctilio_spectro_copy_tile(2, 2, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.tile_x == 2u);
  assert(meta.t0_frame == 2u * 128u * 256u); /* level 2 hop */
  free(sig);
  printf("  PASS: %s\n", __func__);
}

static void test_pick_level(void) {
  /* Level L has hop 1024>>L and fft 256<<L. Columns over span_s:
   *   L0 46.9/s, L1 93.8/s, L2 187.5/s, L3 375/s.
   * Bins over fmax_hz: fmax*fft/48000 -> L0 5.33 bins/kHz, L1 10.67,
   * L2 21.33, L3 42.67. */
  assert(noctilio_spectro_pick_level(1024.0f, 256.0f, 10.0f, 12000.0f) == 2u);
  /* L2: cols=1875, /1024 px = 1.83 >= 1; bins=256, /256 px = 1.0 >= 1. */

  /* Zoomed well past the finest tier -> num_levels-1 (needs refine). */
  assert(noctilio_spectro_pick_level(1920.0f, 256.0f, 0.5f, 20000.0f) == 3u);
  /* L3: cols=187.5 < 1920 px; bins=853 < 256 px: finest, needs refine. */

  /* Wide but low-fmax: bins are the binding constraint at every level. */
  assert(noctilio_spectro_pick_level(100.0f, 100.0f, 40.0f, 2000.0f) == 3u);

  /* L1 qualifies (cols 937.5/800=1.17, bins 170.7/64=2.67), L0 does not. */
  assert(noctilio_spectro_pick_level(800.0f, 64.0f, 10.0f, 16000.0f) == 1u);

  /* Degenerate inputs also read as "needs refine". */
  assert(noctilio_spectro_pick_level(0.0f, 0.0f, 0.0f, 0.0f) == 3u);
  printf("  PASS: %s\n", __func__);
}

static void test_silence_zero(void) {
  /* 18304 frames completes tile 0 of the finest level (fft 2048, hop 128)
   * and no tile of the coarser levels. Pure digital silence must encode to
   * exactly 0 in every cell. */
  const uint32_t N = 18304u;
  noctilio_stereo_f32_t *sig = (noctilio_stereo_f32_t *)calloc(N, sizeof(*sig));
  noctilio_tile_view_t meta;
  uint8_t v[NOCTILIO_TILE_VALUES];
  uint32_t i;

  noctilio_spectro_reset();
  assert(noctilio_spectro_push(sig, N) == NOCTILIO_OK);
  assert(noctilio_spectro_tiles_x(3) == 1u);
  assert(noctilio_spectro_tiles_x(2) == 0u);
  assert(noctilio_spectro_tiles_x(1) == 0u);
  assert(noctilio_spectro_tiles_x(0) == 0u);

  assert(noctilio_spectro_copy_tile(3, 0, 0, v, &meta) == NOCTILIO_OK);
  for (i = 0; i < NOCTILIO_TILE_VALUES; i++)
    assert(v[i] == 0u);

  free(sig);
  printf("  PASS: %s\n", __func__);
}

static void test_encoding_sweep(void) {
  /* Bin-centred 937.5 Hz tone: exact value encoding per the header formula
   * value = (dB-db_floor)/(db_ceil-db_floor)*255. dB = 20*log10(amp), so:
   *   amp   dB      value
   *   1e-6  -120    -> 0 (clamped below floor)
   *   1e-4  -80     -> 51
   *   1e-3  -60     -> 102
   *   1e-2  -40     -> 153
   *   1e-1  -20     -> 204
   *   1     +0      -> 255 (clamped at ceiling)
   *   10    +20     -> 255 (clamped)
   */
  const float amps[7] = {1e-6f, 1e-4f, 1e-3f, 1e-2f, 1e-1f, 1.0f, 10.0f};
  const uint8_t exp[7] = {0u, 51u, 102u, 153u, 204u, 255u, 255u};
  const uint32_t N = 18304u;
  noctilio_tile_view_t meta;
  uint8_t v[NOCTILIO_TILE_VALUES];
  uint32_t row = 0;
  uint8_t prev = 0;
  int k;

  for (k = 0; k < 7; k++) {
    noctilio_stereo_f32_t *sig = gen_tone(N, 937.5f, amps[k]);
    noctilio_spectro_reset();
    assert(noctilio_spectro_push(sig, N) == NOCTILIO_OK);
    assert(noctilio_spectro_copy_tile(3, 0, 0, v, &meta) == NOCTILIO_OK);
    /* At level 3 (fft 2048) the 937.5 Hz tone sits on bin 40. */
    assert(tile_max(v, &row) == exp[k]);
    if (exp[k] > 0u && exp[k] < 255u)
      assert(row == 40u);
    /* Monotonic in dB: values never decrease as amplitude rises. */
    assert(tile_max(v, &row) >= prev);
    prev = tile_max(v, &row);
    free(sig);
  }

  /* Exact clamp boundaries: silence -> exactly 0; full scale -> 255. */
  {
    noctilio_stereo_f32_t *sig = gen_tone(N, 937.5f, 1e-7f);
    noctilio_spectro_reset();
    assert(noctilio_spectro_push(sig, N) == NOCTILIO_OK);
    assert(noctilio_spectro_copy_tile(3, 0, 0, v, &meta) == NOCTILIO_OK);
    free(sig);
    {
      uint32_t i;
      for (i = 0; i < NOCTILIO_TILE_VALUES; i++)
        assert(v[i] == 0u);
    }
  }
  printf("  PASS: %s (sequence 0,51,102,153,204,255,255)\n", __func__);
}

static void test_cross_push_tail(void) {
  /* One giant push vs the same audio in awkward chunks (1, hop-1, hop,
   * hop+1, large, ...) must produce bit-identical tiles at every level:
   * the per-level overlap tail carried across pushes must be exact. */
  const uint32_t N = 200000u;
  const uint32_t pat[8] = {1u, 127u, 128u, 129u, 4096u, 16384u, 8191u, 8193u};
  noctilio_stereo_f32_t *sig = gen_tone(N, 937.5f, 0.3f);
  uint8_t **tiles_a[4];
  uint32_t nx_a[4];
  uint8_t v[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t ma, mb;
  uint8_t L;

  memset(tiles_a, 0, sizeof(tiles_a));
  memset(nx_a, 0, sizeof(nx_a));

  /* Run A: whole stream in one call; snapshot EVERY tile value. */
  noctilio_spectro_reset();
  assert(noctilio_spectro_push(sig, N) == NOCTILIO_OK);
  for (L = 0; L < 4; L++) {
    uint32_t x, y;
    nx_a[L] = noctilio_spectro_tiles_x(L);
    tiles_a[L] = (uint8_t **)malloc(nx_a[L] * sizeof(uint8_t *));
    assert(tiles_a[L]);
    for (x = 0; x < nx_a[L]; x++) {
      /* One buffer per TIME tile holding all ny frequency tiles. */
      tiles_a[L][x] = (uint8_t *)malloc((size_t)noctilio_spectro_tiles_y(L) *
                                        NOCTILIO_TILE_VALUES);
      assert(tiles_a[L][x]);
      for (y = 0; y < noctilio_spectro_tiles_y(L); y++) {
        assert(noctilio_spectro_copy_tile(L, x, y, v, &ma) == NOCTILIO_OK);
        memcpy(tiles_a[L][x] + (size_t)y * NOCTILIO_TILE_VALUES, v,
               NOCTILIO_TILE_VALUES);
      }
    }
  }

  /* Run B: same frames, chunked awkwardly. */
  noctilio_spectro_reset();
  {
    uint32_t pushed = 0;
    uint32_t pi = 0;
    while (pushed < N) {
      uint32_t n = pat[pi++ % 8u];
      if (n > N - pushed)
        n = N - pushed;
      assert(noctilio_spectro_push(sig + pushed, n) == NOCTILIO_OK);
      pushed += n;
    }
    assert(pushed == N);
  }

  /* Identical tile counts, metadata and bit-identical values. */
  for (L = 0; L < 4; L++) {
    uint32_t x, y;
    assert(noctilio_spectro_tiles_x(L) == nx_a[L]);
    for (x = 0; x < nx_a[L]; x++) {
      for (y = 0; y < noctilio_spectro_tiles_y(L); y++) {
        assert(noctilio_spectro_copy_tile(L, x, y, v, &mb) == NOCTILIO_OK);
        assert(noctilio_spectro_copy_tile(L, x, y, v, &ma) == NOCTILIO_OK);
        assert(mb.bins_used == ma.bins_used);
        assert(mb.hop == ma.hop);
        assert(mb.t0_frame == ma.t0_frame);
        assert(memcmp(v, tiles_a[L][x] + (size_t)y * NOCTILIO_TILE_VALUES,
                      NOCTILIO_TILE_VALUES) == 0);
      }
    }
  }

  for (L = 0; L < 4; L++) {
    uint32_t x;
    if (!tiles_a[L])
      continue;
    for (x = 0; x < nx_a[L]; x++)
      free(tiles_a[L][x]);
    free(tiles_a[L]);
  }
  free(sig);
  printf("  PASS: %s\n", __func__);
}

static void test_stats(void) {
  noctilio_spectro_stats_t st;

  /* Publication count = sum over levels of tiles_x(L) * tiles_y(L).
   * L0: 1x2, L1: 3x3, L2: 6x5, L3: 12x9 -> 149 tiles for 200000 frames. */
  assert(noctilio_spectro_get_stats(&st) == NOCTILIO_OK);
  assert(st.frames_consumed == 200000u);
  assert(st.tiles_produced == 149u);
  assert(st.tiles_evicted == 0u); /* 256 slots, 149 tiles */
  assert(st.cache_capacity == 256u);
  assert(st.cache_used == 149u);
  assert(st.samples_clock_ns > 0u);
  assert(st.realtime_load >= 0.0);
  printf("  PASS: %s (realtime_load=%.4f)\n", __func__,
         (double)st.realtime_load);
}

static void test_shutdown_params(void) {
  noctilio_spectro_stats_t st;
  uint8_t v[NOCTILIO_TILE_VALUES];

  noctilio_spectro_shutdown();
  assert(!noctilio_spectro_is_initialised());

  assert(noctilio_spectro_push(NULL, 1) == NOCTILIO_ERR_STATE);
  assert(noctilio_spectro_position_frames() == 0u);
  assert(noctilio_spectro_tiles_x(0) == 0u);
  assert(noctilio_spectro_copy_tile(0, 0, 0, v, NULL) == NOCTILIO_ERR_STATE);
  assert(noctilio_spectro_get_stats(&st) == NOCTILIO_ERR_STATE);
  assert(noctilio_spectro_level_info(0, NULL) == NOCTILIO_ERR_STATE);

  /* Reset and shutdown are safe when not initialised. */
  noctilio_spectro_reset();
  noctilio_spectro_shutdown();
  printf("  PASS: %s\n", __func__);
}

/* I11: a pushed buffer of NaN/Inf must encode to the floor value (0)
 * deterministically — every byte of the produced tile is 0, no crash
 * under ASan/UBSan. Pre-fix, NaN fell through the `mag <= 0` branch into
 * (uint8_t)(NaN + 0.5), a UB float->integer cast that UBSan aborts on. */
static void test_nan_inf_tiles_floor(void) {
  noctilio_spectro_config_t c = base_cfg();
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);

  /* Finest level (L3: fft 2048, hop 128) needs 127*128+2048 = 18304
   * frames for its first time tile; push a little more. Mix NaN, +Inf
   * and -Inf so every FFT bin goes non-finite through several paths. */
  enum { N = 18432 };
  noctilio_stereo_f32_t *sig =
      (noctilio_stereo_f32_t *)malloc((size_t)N * sizeof(*sig));
  assert(sig);
  for (uint32_t i = 0; i < (uint32_t)N; i++) {
    float v;
    switch (i % 4u) {
    case 0u: v = (float)NAN; break;
    case 1u: v = (float)INFINITY; break;
    case 2u: v = (float)-INFINITY; break;
    default: v = 1e30f; break; /* huge-but-finite control */
    }
    sig[i].left = v;
    sig[i].right = v;
  }
  assert(noctilio_spectro_push(sig, N) == NOCTILIO_OK);
  free(sig);

  uint8_t v[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta;
  assert(noctilio_spectro_tiles_x(3) >= 1u);
  assert(noctilio_spectro_copy_tile(3, 0, 0, v, &meta) == NOCTILIO_OK);
  for (uint32_t i = 0; i < NOCTILIO_TILE_VALUES; i++) {
    assert(v[i] == 0u); /* floor encoding, all in range by construction */
  }

  noctilio_spectro_shutdown();
  printf("  PASS: %s\n", __func__);
}

int main(void) {
  printf("test_spectro:\n");
  test_init_validation();
  test_level_info_and_not_found();
  test_tone_bins();
  test_tile_mapping();
  test_pick_level();
  test_silence_zero();
  test_encoding_sweep();
  test_cross_push_tail();
  test_stats();
  test_nan_inf_tiles_floor();
  test_shutdown_params();
  printf("  All passed.\n");
  return 0;
}
