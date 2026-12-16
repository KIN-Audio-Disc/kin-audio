/**
 * @file test_spectro_refine.c
 * @brief Sample-level tests for noctilio_spectro_refine().
 *
 * refine() re-FFTs an arbitrary [t0,t1) range through the registered PCM
 * source and streams tiles to a sink, in time order, honouring a false sink
 * return as an abort. Tiles produced here must never enter the pyramid
 * cache. Assertions are on actual tile bin energy, tile counts as a function
 * of hop, abort behaviour, and error paths — not API shape.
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

static noctilio_stereo_f32_t *g_pcm;
static uint32_t g_pcm_frames;

/* RAM-backed PCM source: 1 kHz tone at 0.1 amplitude for exactly 2 s. */
static uint32_t pcm_source(void *user, uint64_t start, uint32_t frames,
                           noctilio_stereo_f32_t *dst) {
  uint32_t i;
  (void)user;
  if (start >= g_pcm_frames)
    return 0u;
  if ((uint64_t)frames > (uint64_t)g_pcm_frames - start) {
    frames = (uint32_t)((uint64_t)g_pcm_frames - start);
  }
  for (i = 0; i < frames; i++)
    dst[i] = g_pcm[start + i];
  return frames;
}

static noctilio_spectro_config_t ref_cfg(void) {
  noctilio_spectro_config_t c;
  memset(&c, 0, sizeof(c));
  c.sample_rate = SR;
  c.base_fft_size = 256;
  c.base_hop = 1024;
  c.num_levels = 1;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 16;
  c.max_history_s = 0;
  return c;
}

/* Sink that counts calls and optionally aborts after a limit. */
typedef struct {
  long calls;
  long abort_after; /* -1 = never abort */
  uint8_t stored[8][NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta[8];
} sink_ctx_t;

static bool tile_sink(void *user, const uint8_t *values,
                      const noctilio_tile_view_t *meta) {
  sink_ctx_t *s = (sink_ctx_t *)user;
  if (s->calls < 8) {
    memcpy(s->stored[s->calls], values, NOCTILIO_TILE_VALUES);
    s->meta[s->calls] = *meta;
  }
  s->calls++;
  return (s->abort_after < 0) || (s->calls < s->abort_after);
}

static void setup(void) {
  noctilio_spectro_config_t c = ref_cfg();
  uint32_t i;

  g_pcm_frames = 2u * SR; /* 2 seconds */
  g_pcm =
      (noctilio_stereo_f32_t *)malloc((size_t)g_pcm_frames * sizeof(*g_pcm));
  assert(g_pcm);
  for (i = 0; i < g_pcm_frames; i++) {
    float s = 0.1f * cosf(2.0f * (float)M_PI * 1000.0f * (float)i / (float)SR);
    g_pcm[i].left = s;
    g_pcm[i].right = s;
  }
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  noctilio_spectro_set_pcm_source(pcm_source, NULL);
}

static void test_refine_bin_energy(void) {
  /* fft 1024 / hop 256 over [0, 96000): (96000-1024)/256+1 = 371 columns
   * -> two full 128-column time tiles, each emitted as 5 frequency tiles
   * (fft 1024 -> 513 bins). Emission is time-major: calls 0..4 are time
   * tile 0 (y=0..4), calls 5..9 are time tile 1. Bin of 1 kHz =
   * round(1024*1000/48000) = 21, value ~202. */
  sink_ctx_t sink;
  uint32_t row = 0;
  uint8_t mx;
  uint32_t i, j;

  memset(&sink, 0, sizeof(sink));
  sink.abort_after = -1;
  assert(noctilio_spectro_refine(0, 96000u, 1024u, 256u, tile_sink, &sink) ==
         NOCTILIO_OK);
  assert(sink.calls == 10);

  /* Call 0 = time tile 0, frequency tile 0 (bins 0..127) -> tone at row 21. */
  assert(sink.meta[0].bins_used == 128u);
  assert(sink.meta[0].tile_x == 0u && sink.meta[0].tile_y == 0u);
  assert(sink.meta[0].t0_frame == 0u);
  assert(sink.meta[0].hop == 256u);
  mx = 0;
  for (i = 0; i < NOCTILIO_TILE_VALUES; i++) {
    if (sink.stored[0][i] > mx) {
      mx = sink.stored[0][i];
      row = i / NOCTILIO_TILE_FRAMES;
    }
  }
  assert(row == 21u);
  assert(mx >= 198u && mx <= 206u);

  /* Every column of time tile 0 carries the tone (constant signal). */
  for (j = 0; j < NOCTILIO_TILE_FRAMES; j++) {
    assert(sink.stored[0][21u * NOCTILIO_TILE_FRAMES + j] == mx);
  }

  /* Call 5 = time tile 1, y=0: starts 128*256 frames in. */
  assert(sink.meta[5].tile_x == 1u);
  assert(sink.meta[5].tile_y == 0u);
  assert(sink.meta[5].t0_frame == 128u * 256u);
  assert(sink.meta[5].bins_used == 128u);

  /* Frequency tail tile: fft 1024 -> 513 bins -> y=4 has 1 valid row. */
  {
    sink_ctx_t s2;
    memset(&s2, 0, sizeof(s2));
    s2.abort_after = -1;
    assert(noctilio_spectro_refine(0, 96000u, 1024u, 256u, tile_sink, &s2) ==
           NOCTILIO_OK);
    assert(s2.calls == 10); /* 2 time tiles x 5 frequency tiles */
    assert(s2.meta[4].bins_used == 1u);
    assert(s2.meta[5].bins_used == 128u);
    assert(s2.meta[4].tile_y == 4u);
    /* Rows beyond bins_used are zero. */
    for (i = 1u * NOCTILIO_TILE_FRAMES; i < NOCTILIO_TILE_VALUES; i++) {
      assert(s2.stored[4][i] == 0u);
    }
  }
  printf("  PASS: %s\n", __func__);
}

static void test_refine_hop_proportional(void) {
  /* Same range, hop 128 vs hop 512: 742 vs 186 columns -> 5 vs 1 tiles. */
  sink_ctx_t s_fine, s_coarse;

  memset(&s_fine, 0, sizeof(s_fine));
  s_fine.abort_after = -1;
  memset(&s_coarse, 0, sizeof(s_coarse));
  s_coarse.abort_after = -1;

  assert(noctilio_spectro_refine(0, 96000u, 1024u, 128u, tile_sink, &s_fine) ==
         NOCTILIO_OK);
  assert(noctilio_spectro_refine(0, 96000u, 1024u, 512u, tile_sink,
                                 &s_coarse) == NOCTILIO_OK);

  assert(s_fine.calls == 5u * 5u);   /* 742 cols / 128 = 5 time tiles */
  assert(s_coarse.calls == 1u * 5u); /* 186 cols / 128 = 1 time tile */
  printf("  PASS: %s (5 tiles at hop 128 vs 1 at hop 512)\n", __func__);
}

static void test_refine_abort(void) {
  /* The sink returns false on the second call: refinement must stop and
   * return OK with exactly two tiles streamed (and nothing more). */
  sink_ctx_t sink;

  memset(&sink, 0, sizeof(sink));
  sink.abort_after = 2;
  assert(noctilio_spectro_refine(0, 96000u, 1024u, 256u, tile_sink, &sink) ==
         NOCTILIO_OK);
  assert(sink.calls == 2);
  printf("  PASS: %s\n", __func__);
}

static void test_refine_errors(void) {
  /* No PCM source registered -> clear error, never silence. */
  noctilio_spectro_set_pcm_source(NULL, NULL);
  assert(noctilio_spectro_refine(0, 96000u, 1024u, 256u, tile_sink, NULL) ==
         NOCTILIO_ERR_PARAM);
  noctilio_spectro_set_pcm_source(pcm_source, NULL);

  /* Parameter validation. */
  {
    sink_ctx_t s;
    memset(&s, 0, sizeof(s));
    s.abort_after = -1;
    assert(noctilio_spectro_refine(100, 50, 1024u, 256u, tile_sink, &s) ==
           NOCTILIO_ERR_PARAM);
    assert(noctilio_spectro_refine(0, 96000u, 1023u, 256u, tile_sink, &s) ==
           NOCTILIO_ERR_PARAM);
    assert(noctilio_spectro_refine(0, 96000u, 8193u, 256u, tile_sink, &s) ==
           NOCTILIO_ERR_PARAM);
    assert(noctilio_spectro_refine(0, 96000u, 1024u, 0, tile_sink, &s) ==
           NOCTILIO_ERR_PARAM);
    assert(noctilio_spectro_refine(0, 96000u, 1024u, 256u, NULL, &s) ==
           NOCTILIO_ERR_PARAM);
    assert(noctilio_spectro_refine(0, 96000u, 1024u, 256u, tile_sink, &s) ==
           NOCTILIO_OK);
  }

  /* Range beyond the source's data: produces everything available (the
   * source is 2 s, the request 4.2 s) and stops cleanly. */
  {
    sink_ctx_t s;
    uint32_t i;
    memset(&s, 0, sizeof(s));
    s.abort_after = -1;
    assert(noctilio_spectro_refine(0, 200000u, 512u, 256u, tile_sink, &s) ==
           NOCTILIO_OK);
    /* 374 full columns available -> 2 time tiles x 3 frequency tiles. */
    assert(s.calls == 2u * 3u);
    for (i = 0; i < (uint32_t)s.calls; i++)
      assert(s.meta[i].tile_y == i % 3u);
  }

  /* Source with no data at all in the requested range -> I/O error. */
  assert(noctilio_spectro_refine(96000u, 200000u, 512u, 256u, tile_sink,
                                 NULL) == NOCTILIO_ERR_IO);

  printf("  PASS: %s\n", __func__);
}

static void test_refine_keeps_cache_clean(void) {
  uint8_t v[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta;
  noctilio_spectro_stats_t st;

  /* Refinement must never touch the pyramid cache or the stats. */
  assert(noctilio_spectro_tiles_x(0) == 0u);
  assert(noctilio_spectro_copy_tile(0, 0, 0, v, &meta) ==
         NOCTILIO_ERR_NOT_FOUND);
  assert(noctilio_spectro_get_stats(&st) == NOCTILIO_OK);
  assert(st.tiles_produced == 0u);
  assert(st.frames_consumed == 0u);
  printf("  PASS: %s\n", __func__);
}

int main(void) {
  printf("test_spectro_refine:\n");
  setup();
  test_refine_bin_energy();
  test_refine_hop_proportional();
  test_refine_abort();
  test_refine_errors();
  test_refine_keeps_cache_clean();
  free(g_pcm);
  noctilio_spectro_shutdown();
  printf("  All passed.\n");
  return 0;
}
