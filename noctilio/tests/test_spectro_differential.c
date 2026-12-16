/**
 * @file test_spectro_differential.c
 * @brief Refine-vs-pyramid differential: the ADR headline invariant.
 *
 * A refined tile and a pyramid tile at the SAME fft_size/hop must contain
 * BYTE-IDENTICAL u8 values. This was audit finding D2: the push path
 * (run_level_push) and the refine path (noc_refine_run) each carried their
 * own copy of the STFT column kernel, and the only thing keeping the two
 * copies in agreement was two comments that agreed with each other. Phase
 * 5b removed the duplicate — both paths now call the ONE kernel in
 * src/spectro/spectro_column.c — and this test pins the invariant that
 * made the duplication dangerous in the first place:
 *
 *   1. Build a 3-level pyramid (base fft 256 / hop 1024, so level 2 is
 *      fft 1024 / hop 256) and push a deterministic LCG-noise+tone signal.
 *   2. For time tiles x=0 and x=1 at level 2, copy every frequency tile
 *      (y=0..4) out of the pyramid cache.
 *   3. Call noctilio_spectro_refine() for the same tile's exact time range
 *      ([t0, t0 + 127*hop + fft)) at level 2's fft/hop, serving the IDENTICAL
 *      signal through a pcm_source callback, and memcmp every payload byte,
 *      plus the tile metadata (t0_frame, hop, bins_used).
 *
 * Byte-identity holds because both paths call the SAME column kernel
 * (src/spectro/spectro_column.c): raw window taps, post-FFT division by the
 * same 0 dB reference, the same quantiser, the same tail-row zeroing. Same
 * arithmetic in the same order, so the old +-1 LSB FP-reassociation
 * divergence is gone by construction. The test therefore guards a real
 * property (the kernel stays shared and its callers stay in step), not the
 * coincidence of two hand-written copies.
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
#define DIFF_LEVEL 2u
#define DIFF_FFT 1024u
#define DIFF_HOP 256u
#define DIFF_FRAMES 70000u

static noctilio_stereo_f32_t *g_sig;
static uint32_t g_n;

/* Deterministic LCG noise (no RNG library) + a 1 kHz tone, mono-identical
 * on both channels so the engine's (L+R)/2 mono mix is exact. */
static void gen_signal(void) {
  uint32_t state = 0x2E1B4347u;
  uint32_t i;
  for (i = 0; i < g_n; i++) {
    float n, s;
    state = state * 1664525u + 1013904223u;
    n = (float)((state >> 8) & 0xFFFFu) / 65535.0f - 0.5f;
    s = 0.4f * n +
        0.2f * cosf(2.0f * (float)M_PI * 1000.0f * (float)i / (float)SR);
    g_sig[i].left = s;
    g_sig[i].right = s;
  }
}

static uint32_t pcm_source(void *user, uint64_t start, uint32_t frames,
                           noctilio_stereo_f32_t *dst) {
  uint32_t i;
  (void)user;
  if (start >= g_n)
    return 0u;
  if ((uint64_t)frames > (uint64_t)g_n - start)
    frames = (uint32_t)((uint64_t)g_n - start);
  for (i = 0; i < frames; i++)
    dst[i] = g_sig[start + i];
  return frames;
}

typedef struct {
  long calls;
  uint8_t stored[8][NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta[8];
} sink_ctx_t;

static bool tile_sink(void *user, const uint8_t *values,
                      const noctilio_tile_view_t *meta) {
  sink_ctx_t *s = (sink_ctx_t *)user;
  assert(s->calls < 8);
  memcpy(s->stored[s->calls], values, NOCTILIO_TILE_VALUES);
  s->meta[s->calls] = *meta;
  s->calls++;
  return true;
}

static noctilio_spectro_config_t diff_cfg(void) {
  noctilio_spectro_config_t c;
  memset(&c, 0, sizeof(c));
  c.sample_rate = SR;
  c.base_fft_size = 256;
  c.base_hop = 1024; /* L2: fft 1024 / hop 256 */
  c.num_levels = 3;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 256;
  c.max_history_s = 0;
  return c;
}

int main(void) {
  noctilio_spectro_config_t c = diff_cfg();
  noctilio_spec_level_t li;
  uint32_t ny, tx, y;
  static const uint32_t chunks[] = {1000u, 8191u, 129u, 16384u, 4096u, 777u};
  uint32_t pushed = 0, ci = 0;

  printf("test_spectro_differential:\n");

  g_n = DIFF_FRAMES;
  g_sig = (noctilio_stereo_f32_t *)malloc((size_t)g_n * sizeof(*g_sig));
  assert(g_sig);
  gen_signal();

  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  noctilio_spectro_set_pcm_source(pcm_source, NULL);

  /* Sanity: level 2 really is fft 1024 / hop 256. */
  assert(noctilio_spectro_level_info(DIFF_LEVEL, &li) == NOCTILIO_OK);
  assert(li.fft_size == DIFF_FFT);
  assert(li.hop == DIFF_HOP);
  ny = noctilio_spectro_tiles_y(DIFF_LEVEL);
  assert(ny == 5u); /* 513 bins -> 5 frequency tiles */

  /* Push in uneven chunks (the cross-push tail must be exact regardless). */
  while (pushed < g_n) {
    uint32_t n = chunks[ci++ % 6u];
    if (n > g_n - pushed)
      n = g_n - pushed;
    assert(noctilio_spectro_push(g_sig + pushed, n) == NOCTILIO_OK);
    pushed += n;
  }
  assert(noctilio_spectro_tiles_x(DIFF_LEVEL) >= 2u);

  for (tx = 0; tx < 2u; tx++) {
    uint8_t pyr[5][NOCTILIO_TILE_VALUES];
    noctilio_tile_view_t pyr_meta[5];
    sink_ctx_t sink;
    uint64_t t0, t1;

    memset(&sink, 0, sizeof(sink));

    /* Pyramid side: every frequency tile of time tile tx. */
    for (y = 0; y < ny; y++) {
      assert(noctilio_spectro_copy_tile(DIFF_LEVEL, tx, y, pyr[y],
                                        &pyr_meta[y]) == NOCTILIO_OK);
    }
    t0 = pyr_meta[0].t0_frame;
    assert(t0 == (uint64_t)tx * NOCTILIO_TILE_FRAMES * DIFF_HOP);

    /* Refine side: the same fft/hop over the tile's exact column range.
     * Columns tx*128 .. tx*128+127 sit at [t0 + k*hop, ...+fft), so the
     * last column's window ends at t0 + 127*hop + fft. */
    t1 = t0 + 127u * (uint64_t)DIFF_HOP + (uint64_t)DIFF_FFT;
    assert(noctilio_spectro_refine(t0, t1, DIFF_FFT, DIFF_HOP, tile_sink,
                                   &sink) == NOCTILIO_OK);
    assert((uint32_t)sink.calls == ny);

    for (y = 0; y < ny; y++) {
      uint32_t i;
      /* Metadata must describe the same tile. */
      assert(sink.meta[y].tile_y == y);
      assert(sink.meta[y].t0_frame == t0);
      assert(sink.meta[y].hop == DIFF_HOP);
      assert(sink.meta[y].bins_used == pyr_meta[y].bins_used);
      /* Payload: strict byte identity, no tolerance. Both paths run the
       * same column kernel (spectro_column.c, audit D2) on the same PCM,
       * so ANY difference — even 1 LSB — is a real divergence and fails.
       * The old +/-1 LSB gate and the NOCTILIO_DIFFERENTIAL_REQUIRE_BITEXACT
       * switch are gone: exactness is the requirement, unconditionally. */
      if (memcmp(pyr[y], sink.stored[y], NOCTILIO_TILE_VALUES) != 0) {
        for (i = 0; i < NOCTILIO_TILE_VALUES; i++) {
          if (pyr[y][i] != sink.stored[y][i]) {
            printf("  MISMATCH level=%u tile_x=%u tile_y=%u byte %u: "
                   "pyramid=%u refine=%u\n",
                   DIFF_LEVEL, tx, y, i, pyr[y][i], sink.stored[y][i]);
            break;
          }
        }
        assert(0 && "refine/pyramid payload mismatch (see MISMATCH above)");
      }
    }
    printf("  PASS: tile_x=%u byte-identical across %u frequency tiles\n",
           tx, ny);
  }

  free(g_sig);
  noctilio_spectro_shutdown();
  printf("  All passed.\n");
  return 0;
}
