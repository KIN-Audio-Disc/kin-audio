/**
 * @file test_spectro_footprint.c
 * @brief Phase 9: SRAM budget gate + footprint query for the spectro engine.
 *
 *   - an over-budget config fails init with NOCTILIO_ERR_NOMEM and leaves
 *     the engine uninitialised (no silent success that dies on the panel);
 *   - the footprint breakdown is self-consistent (parts sum to the total,
 *     exactly) and matches an independent recomputation from the config
 *     (cache from the real slot struct, staging/windows/rings exact;
 *     plans within 1 KB — the 64-byte/level struct cover);
 *   - the device preset's config passes the shared RAM budget, inits,
 *     pushes audio and publishes tiles.
 *
 * The budget constant is NOT defined here: it lives once in
 * tests/noc_budget.cmake and reaches this file as the generated
 * "noc_budget.h". This test owns the seven-part EXPLANATION of the buffer
 * half; tests/test_size_budget.cmake owns the combined gate (static RAM +
 * these buffers) that neither half could see on its own.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"
#include "spectro/spectro_internal.h" /* sizeof(slot), peaks for recompute */

#include "noc_dev_preset.h" /* the DEV preset, shared with the RAM gate */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR NOC_DEV_PRESET_SR
#define DEVICE_BUDGET ((uint32_t)NOC_RAM_BUDGET_BYTES) /* 256 KiB, one definition */

/* The device preset under test is noc_dev_preset_cfg() (noc_dev_preset.h):
 * 2 tiers, finest fft 512, 5 slots = one full time-tile set — the same
 * config the combined RAM gate measures. */
static noctilio_spectro_config_t device_cfg(void) {
  return noc_dev_preset_cfg();
}

/* The smallest ADR device candidate: 3 tiers, finest fft 1024 (D1024). */
static noctilio_spectro_config_t d1024_cfg(void) {
  noctilio_spectro_config_t c;
  memset(&c, 0, sizeof(c));
  c.sample_rate = SR;
  c.base_fft_size = 256;
  c.base_hop = 1024;
  c.num_levels = 3;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 0u;
  c.max_history_s = 3u;
  c.sram_budget_bytes = DEVICE_BUDGET;
  return c;
}

static void test_footprint_self_consistent(void) {
  noctilio_spectro_config_t c = device_cfg();
  noctilio_spectro_footprint_t fp;

  assert(noctilio_spectro_footprint(&c, &fp) == NOCTILIO_OK);
  /* Parts sum to the total, exactly. */
  assert(fp.total_bytes == fp.cache_bytes + fp.staging_bytes +
                                 fp.window_bytes + fp.fftbuf_bytes +
                                 fp.ring_bytes + fp.peaks_bytes +
                                 fp.plan_bytes);
  assert(fp.max_tiles_resolved == 5u);
  assert(fp.total_bytes > 0u);
  assert(fp.total_bytes <= DEVICE_BUDGET);

  /* NULL / bad-config gates. */
  assert(noctilio_spectro_footprint(NULL, &fp) == NOCTILIO_ERR_PARAM);
  assert(noctilio_spectro_footprint(&c, NULL) == NOCTILIO_ERR_PARAM);
  {
    noctilio_spectro_config_t bad = c;
    bad.num_levels = 0;
    assert(noctilio_spectro_footprint(&bad, &fp) == NOCTILIO_ERR_PARAM);
  }
  printf("  PASS: %s (total %llu bytes)\n", __func__,
         (unsigned long long)fp.total_bytes);
}

static void test_footprint_matches_allocation(void) {
  /* Independent recomputation from the config, using the REAL slot and
   * peaks structs: cache/staging/window/fftbuf/ring/peaks must match the
   * query exactly; plans within 1 KB (twiddle tables exact, plan structs
   * covered by a 64-byte/level allowance). */
  noctilio_spectro_config_t c = device_cfg();
  noctilio_spectro_footprint_t fp;
  uint64_t cache = 0, staging = 0, window = 0, fftbuf = 0, ring = 0;
  uint64_t peaks = 0, plans = 0;
  uint8_t L;

  assert(noctilio_spectro_footprint(&c, &fp) == NOCTILIO_OK);
  cache = (uint64_t)5 * sizeof(noctilio_tile_slot_t);
  for (L = 0; L < c.num_levels; L++) {
    uint32_t fft = (uint32_t)c.base_fft_size << L;
    uint32_t hop = (uint32_t)c.base_hop >> L;
    uint32_t bins = fft / 2u + 1u;
    uint32_t ny = (bins + NOCTILIO_TILE_BINS - 1u) / NOCTILIO_TILE_BINS;
    uint32_t m = fft >> 1;
    staging += (uint64_t)ny * NOCTILIO_TILE_VALUES;
    window += (uint64_t)fft * sizeof(float);
    fftbuf += (uint64_t)(fft * 2u + 2u) * sizeof(float);
    ring += (uint64_t)(fft + hop) * sizeof(float);
    peaks += (uint64_t)3 * sizeof(noctilio_peaks_t); /* cap 3 (5 slots/2 lv) */
    plans += (uint64_t)m * 2u * sizeof(float) + /* half twiddles */
             (uint64_t)(m + 1u) * 2u * sizeof(float); /* split twiddles */
  }
  assert(fp.cache_bytes == cache);
  assert(fp.staging_bytes == staging);
  assert(fp.window_bytes == window);
  assert(fp.fftbuf_bytes == fftbuf);
  assert(fp.ring_bytes == ring);
  assert(fp.peaks_bytes == peaks);
  /* Plans: query adds a 64-byte/level struct cover on top of the exact
   * twiddle bytes recomputed here. */
  assert(fp.plan_bytes >= plans);
  assert(fp.plan_bytes - plans == (uint64_t)c.num_levels * 64u);
  printf("  PASS: %s\n", __func__);
}

static void test_budget_gate(void) {
  noctilio_spectro_config_t c = d1024_cfg();
  noctilio_spectro_footprint_t fp;

  /* D1024 (the smallest ADR candidate) over the 256 KiB budget: the query
   * says OVER, and init must refuse with NOMEM — no silent success. */
  assert(noctilio_spectro_footprint(&c, &fp) == NOCTILIO_OK);
  assert(fp.total_bytes > DEVICE_BUDGET);
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_NOMEM);
  assert(!noctilio_spectro_is_initialised());

  /* A tiny budget fails the same way on the device preset shape. */
  {
    noctilio_spectro_config_t d = device_cfg();
    d.sram_budget_bytes = 1024u;
    assert(noctilio_spectro_init(&d) == NOCTILIO_ERR_NOMEM);
    assert(!noctilio_spectro_is_initialised());
  }

  /* Exact-fit budget passes: the gate is > , not >=. */
  {
    noctilio_spectro_config_t d = device_cfg();
    noctilio_spectro_footprint_t f2;
    assert(noctilio_spectro_footprint(&d, &f2) == NOCTILIO_OK);
    assert(f2.total_bytes <= DEVICE_BUDGET);
    d.sram_budget_bytes = (uint32_t)f2.total_bytes;
    assert(noctilio_spectro_init(&d) == NOCTILIO_OK);
    assert(noctilio_spectro_is_initialised());
    noctilio_spectro_shutdown();
  }

  /* Zero budget disables the gate (desktop behaviour unchanged). */
  {
    noctilio_spectro_config_t d = d1024_cfg();
    d.sram_budget_bytes = 0u;
    assert(noctilio_spectro_init(&d) == NOCTILIO_OK);
    noctilio_spectro_shutdown();
  }
  printf("  PASS: %s (D1024 needs %llu bytes, budget %u)\n", __func__,
         (unsigned long long)fp.total_bytes, DEVICE_BUDGET);
}

static void test_device_preset_runs(void) {
  /* The device preset's config passes its own budget, inits, consumes
   * audio and publishes coherent tiles at both tiers. */
  noctilio_spectro_config_t c = device_cfg();
  noctilio_spectro_stats_t st;
  uint8_t v[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta;
  uint32_t i, n;

  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);

  /* 196352 frames of a 937.5 Hz tone in awkward chunks (exercises the
   * overlap tail exactly like the desktop suite does). The length is
   * exact: L0 (fft 256/hop 512) time tile 2 completes its last column
   * (383) at fed = 383*512+256 = 196352, while L1's tile 5 (needing
   * column 767 = 196864 fed) is still open — so the last 5 publications
   * are L1 tile 4 (3 pubs) + L0 tile 2 (2 pubs): both latest time tiles
   * are resident in the 5-slot cache by construction. */
  n = 196352u;
  {
    noctilio_stereo_f32_t *sig =
        (noctilio_stereo_f32_t *)malloc((size_t)n * sizeof(*sig));
    uint32_t pushed = 0;
    assert(sig);
    for (i = 0; i < n; i++) {
      float s =
          0.3f * cosf(2.0f * 3.14159265358979323846f * 937.5f * (float)i /
                      (float)SR);
      sig[i].left = s;
      sig[i].right = s;
    }
    while (pushed < n) {
      uint32_t k = (pushed % 8192u) + 1u;
      if (k > n - pushed)
        k = n - pushed;
      assert(noctilio_spectro_push(sig + pushed, k) == NOCTILIO_OK);
      pushed += k;
    }
    free(sig);
  }

  assert(noctilio_spectro_get_stats(&st) == NOCTILIO_OK);
  assert(st.cache_capacity == 5u);
  /* 3 L0 time tiles x 2 freq tiles + 5 L1 time tiles x 3 freq tiles. */
  assert(st.tiles_produced == 21u);
  assert(st.tiles_evicted == 16u);
  assert(st.cache_used == 5u);
  assert(noctilio_spectro_tiles_x(0) == 3u);
  assert(noctilio_spectro_tiles_x(1) == 5u);
  /* Latest L1 tile (x=4, fft 512): 937.5 Hz sits on bin 10, hot (> 200),
   * same analytic expectation as test_spectro. */
  assert(noctilio_spectro_copy_tile(1, 4, 0, v, &meta) == NOCTILIO_OK);
  assert(meta.bins_used == NOCTILIO_TILE_BINS);
  assert(v[10u * NOCTILIO_TILE_FRAMES] > 200u);
  /* Latest L0 tile (x=2, fft 256): the tone sits on bin 5. */
  assert(noctilio_spectro_copy_tile(0, 2, 0, v, &meta) == NOCTILIO_OK);
  assert(v[5u * NOCTILIO_TILE_FRAMES] > 200u);
  /* The first tiles have been evicted from the 5-slot cache: NOT_FOUND,
   * never silence. */
  assert(noctilio_spectro_copy_tile(1, 0, 0, v, &meta) ==
         NOCTILIO_ERR_NOT_FOUND);

  noctilio_spectro_shutdown();
  assert(!noctilio_spectro_is_initialised());
  printf("  PASS: %s\n", __func__);
}

/* One line a human can diff across commits: the buffer half of the budget,
 * with the same field names test_size_budget.cmake prints for the combined
 * number (NOCTILIO_RAM_GATE). */
static void print_budget_summary(void) {
  noctilio_spectro_config_t c = device_cfg();
  noctilio_spectro_footprint_t fp;
  assert(noctilio_spectro_footprint(&c, &fp) == NOCTILIO_OK);
  assert(fp.total_bytes <= DEVICE_BUDGET);
  printf("NOCTILIO_BUFFERS_GATE preset=DEV buffers=%llu budget=%u "
         "headroom=%llu parts=cache:%llu,staging:%llu,window:%llu,fftbuf:%llu,"
         "ring:%llu,peaks:%llu,plan:%llu status=OK\n",
         (unsigned long long)fp.total_bytes, DEVICE_BUDGET,
         (unsigned long long)(DEVICE_BUDGET - fp.total_bytes),
         (unsigned long long)fp.cache_bytes,
         (unsigned long long)fp.staging_bytes,
         (unsigned long long)fp.window_bytes,
         (unsigned long long)fp.fftbuf_bytes,
         (unsigned long long)fp.ring_bytes,
         (unsigned long long)fp.peaks_bytes,
         (unsigned long long)fp.plan_bytes);
}

int main(void) {
  printf("test_spectro_footprint:\n");
  test_footprint_self_consistent();
  test_footprint_matches_allocation();
  test_budget_gate();
  test_device_preset_runs();
  print_budget_summary();
  printf("  All passed.\n");
  return 0;
}
