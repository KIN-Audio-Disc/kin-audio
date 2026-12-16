/**
 * @file test_spectro_cache.c
 * @brief Bounded tile cache: eviction, generation counters, seqlock integrity.
 *
 * Part 1 (single-threaded) verifies the bounded-ring contract:
 *   - oldest-first eviction under the bound (evicted tiles -> NOT_FOUND),
 *   - NOT_FOUND for not-yet-produced tiles,
 *   - monotonically increasing per-slot generation counters.
 *
 * Part 2 drives a producer thread and a consumer thread concurrently. The
 * consumer reads tiles on a pattern of SILENCE/SILENCE/TONE/TONE (period 4)
 * with a cache bound of 6 slots, so every slot overwrite flips the tile's
 * class. A torn seqlock read would surface as a class violation: a silence
 * tile that is not all zero, or a tone tile missing its ≥200 hot rows. The
 * consumer must see either a coherent tile of its own class or NOT_FOUND —
 * never a mix.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SR 48000u

/* ── Part 1: single-threaded eviction / generations ───────────────────── */

static noctilio_spectro_config_t cache_cfg(uint32_t max_tiles, uint32_t hop) {
  noctilio_spectro_config_t c;
  memset(&c, 0, sizeof(c));
  c.sample_rate = SR;
  c.base_fft_size = 256;
  c.base_hop = (uint16_t)hop;
  c.num_levels = 1;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = max_tiles;
  c.max_history_s = 0;
  return c;
}

static void test_eviction_and_generations(void) {
  /* fft 256 / hop 128: one TIME tile per 128*128 = 16384 frames, and each
   * time tile publishes tiles_y = 2 cache tiles (129 bins / 128). The
   * cache bound counts published tiles, so 8 slots = 4 time tiles. */
  noctilio_spectro_config_t c = cache_cfg(8u, 128u);
  noctilio_stereo_f32_t *sig;
  uint8_t v[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta;
  noctilio_spectro_stats_t st;
  uint32_t i;
  const uint32_t TILE = 16384u;

  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  assert(noctilio_spectro_tiles_y(0) == (129u + 127u) / 128u); /* 2 */

  /* 18 time tiles of silence = 36 publications > 8 slots: 28 evictions.
   * The buffer holds all 18 tiles so the second push reads within bounds. */
  sig = (noctilio_stereo_f32_t *)calloc(18u * TILE + 128u, sizeof(*sig));
  assert(sig);
  assert(noctilio_spectro_push(sig, 10u * TILE + 128u) == NOCTILIO_OK);
  assert(noctilio_spectro_tiles_x(0) == 10u);

  /* Evicted (oldest first): time tiles 0..5 are gone. */
  for (i = 0; i <= 5u; i++) {
    assert(noctilio_spectro_copy_tile(0, i, 0, v, &meta) ==
           NOCTILIO_ERR_NOT_FOUND);
  }

  /* Retained: time tiles 6..9. Silence -> all values exactly zero. */
  for (i = 6; i <= 9; i++) {
    uint32_t j;
    assert(noctilio_spectro_copy_tile(0, i, 0, v, &meta) == NOCTILIO_OK);
    assert(meta.tile_x == i);
    assert(meta.t0_frame == (uint64_t)i * TILE);
    assert(meta.hop == 128u);
    for (j = 0; j < NOCTILIO_TILE_VALUES; j++)
      assert(v[j] == 0u);
  }

  /* Not yet produced. */
  assert(noctilio_spectro_copy_tile(0, 10, 0, v, &meta) ==
         NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_spectro_copy_tile(0, 1000, 0, v, &meta) ==
         NOCTILIO_ERR_NOT_FOUND);
  /* y outside the level's frequency tiles. */
  assert(noctilio_spectro_copy_tile(0, 9, 2, v, &meta) ==
         NOCTILIO_ERR_NOT_FOUND);

  /* Generation = publications-into-this-slot: tile x's y0 publication is
   * pub 2x at slot (2x)%8, so tile 8/9 sit in slots 0/1 (generation 3)
   * and tile 6/7 in slots 4/5 (generation 2). */
  assert(noctilio_spectro_copy_tile(0, 6, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.generation == 2u);
  assert(noctilio_spectro_copy_tile(0, 7, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.generation == 2u);
  assert(noctilio_spectro_copy_tile(0, 8, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.generation == 3u);
  assert(noctilio_spectro_copy_tile(0, 9, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.generation == 3u);

  assert(noctilio_spectro_get_stats(&st) == NOCTILIO_OK);
  assert(st.tiles_produced == 20u);
  assert(st.tiles_evicted == 12u);
  assert(st.cache_capacity == 8u);
  assert(st.cache_used == 8u);

  /* Push 8 more time tiles: 18 time tiles = 36 publications, 28 evictions.
   * Present tiles are now 14..17; tile 14 (pub 28, slot 4) is the fourth
   * write of slot 4 -> generation 4. */
  assert(noctilio_spectro_push(sig + 10u * TILE, 8u * TILE) == NOCTILIO_OK);
  assert(noctilio_spectro_tiles_x(0) == 18u);
  assert(noctilio_spectro_copy_tile(0, 14, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.generation == 4u);
  assert(noctilio_spectro_copy_tile(0, 15, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.generation == 4u);
  assert(noctilio_spectro_copy_tile(0, 16, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.generation == 5u);
  assert(noctilio_spectro_copy_tile(0, 6, 0, v, &meta) ==
         NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_spectro_get_stats(&st) == NOCTILIO_OK);
  assert(st.tiles_produced == 36u);
  assert(st.tiles_evicted == 28u);
  assert(st.cache_used == 8u);

  /* Reset: everything is gone and the counters rewind. */
  noctilio_spectro_reset();
  assert(noctilio_spectro_tiles_x(0) == 0u);
  assert(noctilio_spectro_copy_tile(0, 9, 0, v, &meta) ==
         NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_spectro_get_stats(&st) == NOCTILIO_OK);
  assert(st.tiles_produced == 0u && st.tiles_evicted == 0u &&
         st.cache_used == 0u);
  free(sig);
  printf("  PASS: %s\n", __func__);
}

/* ── Part 2: producer/consumer seqlock stress ─────────────────────────── */

#define P2_HOP 32u     /* one tile per 4096 frames */
#define P2_SLOTS 6u    /* cache bound: 3 time-tiles of y=0..1 */
#define P2_PATTERN 4u  /* SILENCE, SILENCE, TONE, TONE */
#define P2_TILES 128u  /* signal length in tiles */
#define P2_TONE_BIN 5u /* 937.5 Hz at fft 256 */
#define P2_HOT_LO 4u   /* hot rows [4..6] must be >= 200 */
#define P2_HOT_HI 6u

static noctilio_stereo_f32_t *g_sig;
static volatile int g_stop;
static long g_reads_ok;
static long g_reads_asserted;
static long g_assert_violations;

/* SILENCE/SILENCE/TONE/TONE at 937.5 Hz, amp 0.5, one tile per 4096 frames. */
static void gen_pattern_signal(void) {
  const uint32_t tile_frames = 128u * P2_HOP;
  /* P2_TILES full tiles need P2_TILES*4096 + fft_size - hop - 1 frames;
   * the +224 tail guarantees the last tile's final column completes. */
  uint32_t total = P2_TILES * tile_frames + P2_HOP * 7u;
  uint32_t i;

  g_sig = (noctilio_stereo_f32_t *)malloc((size_t)total * sizeof(*g_sig));
  assert(g_sig);
  for (i = 0; i < total; i++) {
    uint32_t tile = i / tile_frames;
    float s = 0.0f;
    if ((tile % P2_PATTERN) >= 2u) {
      s = 0.5f * cosf(2.0f * (float)M_PI * 937.5f * (float)i / (float)SR);
    }
    g_sig[i].left = s;
    g_sig[i].right = s;
  }
}

static void *producer_thread(void *arg) {
  (void)arg;
  {
    uint32_t pushed = 0;
    uint32_t total = P2_TILES * 128u * P2_HOP + P2_HOP * 7u;
    const uint32_t chunk = 2048u;
    while (pushed < total) {
      uint32_t n = chunk;
      if (n > total - pushed)
        n = total - pushed;
      assert(noctilio_spectro_push(g_sig + pushed, n) == NOCTILIO_OK);
      pushed += n;
    }
  }
  g_stop = 1;
  return NULL;
}

/* Validate one freshly copied tile against its expected class. */
static void check_tile_class(uint32_t x, const uint8_t *v) {
  if ((x % P2_PATTERN) == 0u) {
    /* Silence tile: must be exactly all zero. */
    uint32_t i;
    uint32_t nz = 0, nz_row = 0, nz_max = 0;
    for (i = 0; i < NOCTILIO_TILE_VALUES; i++) {
      if (v[i] != 0u) {
        nz++;
        if (nz_max < v[i]) {
          nz_max = v[i];
          nz_row = i / NOCTILIO_TILE_FRAMES;
        }
      }
    }
    if (nz != 0u) {
      g_assert_violations++;
      fprintf(stderr, "  VIOLATION silence x=%u nz=%u max=%u at row %u\n", x,
              nz, nz_max, nz_row);
      return;
    }
    return;
  }
  if ((x % P2_PATTERN) == 2u) {
    /* Tone tile: rows 4..6 must all hold >= 200 (measured 225/240/225
     * for amp 0.5 at bin 5); a torn mix with a silence tile zeroes some
     * of those rows and is caught here. */
    uint32_t r, c;
    for (r = P2_HOT_LO; r <= P2_HOT_HI; r++) {
      for (c = 0; c < NOCTILIO_TILE_FRAMES; c++) {
        if (v[r * NOCTILIO_TILE_FRAMES + c] < 200u) {
          g_assert_violations++;
          fprintf(stderr, "  VIOLATION tone x=%u cell(r=%u,c=%u)=%u\n", x, r, c,
                  v[r * NOCTILIO_TILE_FRAMES + c]);
          return;
        }
      }
    }
    return;
  }
  /* Boundary tiles (class 1 and 3) are NOT asserted: their windows bleed
   * into the neighbouring segment by design. */
}

static void *consumer_thread(void *arg) {
  (void)arg;
  while (!g_stop) {
    uint32_t current = noctilio_spectro_tiles_x(0);
    uint32_t x;
    if (current < 1u)
      continue;
    for (x = (current > P2_SLOTS / 2u) ? current - P2_SLOTS / 2u : 0u;
         x < current; x++) {
      uint8_t v[NOCTILIO_TILE_VALUES];
      noctilio_tile_view_t meta;
      long rc = noctilio_spectro_copy_tile(0, x, 0, v, &meta);
      if (rc == NOCTILIO_ERR_NOT_FOUND)
        continue; /* evicted mid-run: ok */
      assert(rc == NOCTILIO_OK);
      g_reads_ok++;
      if ((x % P2_PATTERN) == 0u || (x % P2_PATTERN) == 2u) {
        g_reads_asserted++;
        check_tile_class(x, v);
      }
    }
  }
  return NULL;
}

static void test_concurrent_seqlock(void) {
  noctilio_spectro_config_t c = cache_cfg(P2_SLOTS, P2_HOP);
  pthread_t prod, cons;

  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  gen_pattern_signal();

  g_stop = 0;
  g_reads_ok = 0;
  g_reads_asserted = 0;
  g_assert_violations = 0;

  assert(pthread_create(&prod, NULL, producer_thread, NULL) == 0);
  assert(pthread_create(&cons, NULL, consumer_thread, NULL) == 0);
  assert(pthread_join(prod, NULL) == 0);
  assert(pthread_join(cons, NULL) == 0);

  /* Many coherent reads must have happened and the cache must have wrapped
   * (evictions > 0), i.e. overwrites actually occurred while reads ran. */
  assert(g_reads_ok > 5000);
  assert(g_reads_asserted > 500);
  assert(g_assert_violations == 0); /* THE seqlock contract */
  {
    noctilio_spectro_stats_t st;
    assert(noctilio_spectro_get_stats(&st) == NOCTILIO_OK);
    assert(st.tiles_produced == (uint32_t)P2_TILES * 2u); /* ny=2 */
    assert(st.tiles_evicted > 0u);
  }
  free(g_sig);
  printf("  PASS: %s (reads=%ld asserted=%ld violations=%ld)\n", __func__,
         g_reads_ok, g_reads_asserted, g_assert_violations);
}

int main(void) {
  printf("test_spectro_cache:\n");
  test_eviction_and_generations();
  test_concurrent_seqlock();
  printf("  All passed.\n");
  return 0;
}
