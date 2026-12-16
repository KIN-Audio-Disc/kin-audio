/**
 * @file test_spectro_golden.c
 * @brief Golden spectro tile: pins the tile pipeline against history.
 *
 * Reproduces a fixed tile (config + signal fully deterministic, documented
 * in tests/golden/README.md) and memcmp's it against the committed blob
 * tests/golden/spectro_tile_L2_x0.bin. Analytic spectro tests recompute
 * expectations from the current implementation, so generator + test can
 * drift together and stay green; this blob cannot drift silently.
 *
 * Regeneration (when the pipeline INTENTIONALLY changes):
 *   NOCTILIO_REGEN_GOLDEN=1 ctest -R test_spectro_golden
 * or compile with -DNOCTILIO_REGEN_GOLDEN=1. Either path rewrites the blob
 * and the test passes; the default path is a strict byte comparison.
 * Regenerating without an intended pipeline change is a failure to report,
 * not a fix.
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

#ifndef NOCTILIO_GOLDEN_DIR
#define NOCTILIO_GOLDEN_DIR "golden"
#endif

#define SR 48000u
#define GOLDEN_LEVEL 2u
#define GOLDEN_FFT 1024u
#define GOLDEN_HOP 256u
#define GOLDEN_FRAMES 40000u
#define GOLDEN_NY 5u /* 513 bins -> 5 frequency tiles */
#define GOLDEN_SIZE ((size_t)GOLDEN_NY * NOCTILIO_TILE_VALUES)

/* Fixed signal: LCG(seed 0xC0FFEE42) noise * 0.4 + 880 Hz cosine * 0.25,
 * identical on both stereo channels. Any change here INVALIDATES the blob
 * (see tests/golden/README.md) — that is the point. */
static void gen_golden(noctilio_stereo_f32_t *dst, uint32_t n) {
  uint32_t state = 0xC0FFEE42u;
  uint32_t i;
  for (i = 0; i < n; i++) {
    float nz, s;
    state = state * 1664525u + 1013904223u;
    nz = (float)((state >> 8) & 0xFFFFu) / 65535.0f - 0.5f;
    s = 0.4f * nz +
        0.25f * cosf(2.0f * (float)M_PI * 880.0f * (float)i / (float)SR);
    dst[i].left = s;
    dst[i].right = s;
  }
}

int main(void) {
  noctilio_spectro_config_t c;
  noctilio_stereo_f32_t *sig;
  noctilio_spec_level_t li;
  static uint8_t tile[GOLDEN_SIZE];
  char path[1024];
  uint32_t y;
  FILE *f;
  int regen = 0;

  printf("test_spectro_golden:\n");

#if defined(NOCTILIO_REGEN_GOLDEN)
  regen = 1;
#else
  {
    const char *env = getenv("NOCTILIO_REGEN_GOLDEN");
    if (env && strcmp(env, "1") == 0)
      regen = 1;
  }
#endif

  memset(&c, 0, sizeof(c));
  c.sample_rate = SR;
  c.base_fft_size = 256;
  c.base_hop = 1024; /* level 2: fft 1024 / hop 256 */
  c.num_levels = 3;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 256;
  c.max_history_s = 0;

  sig = (noctilio_stereo_f32_t *)malloc((size_t)GOLDEN_FRAMES * sizeof(*sig));
  assert(sig);
  gen_golden(sig, GOLDEN_FRAMES);

  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);
  assert(noctilio_spectro_push(sig, GOLDEN_FRAMES) == NOCTILIO_OK);

  assert(noctilio_spectro_level_info(GOLDEN_LEVEL, &li) == NOCTILIO_OK);
  assert(li.fft_size == GOLDEN_FFT);
  assert(li.hop == GOLDEN_HOP);
  assert(noctilio_spectro_tiles_y(GOLDEN_LEVEL) == GOLDEN_NY);
  assert(noctilio_spectro_tiles_x(GOLDEN_LEVEL) >= 1u);

  for (y = 0; y < GOLDEN_NY; y++) {
    noctilio_tile_view_t meta;
    assert(noctilio_spectro_copy_tile(GOLDEN_LEVEL, 0, y,
                                      tile + (size_t)y * NOCTILIO_TILE_VALUES,
                                      &meta) == NOCTILIO_OK);
    assert(meta.tile_x == 0u && meta.tile_y == y);
    assert(meta.t0_frame == 0u && meta.hop == GOLDEN_HOP);
  }

  snprintf(path, sizeof(path), "%s/spectro_tile_L2_x0.bin", NOCTILIO_GOLDEN_DIR);

  if (regen) {
    f = fopen(path, "wb");
    assert(f && "regen: cannot open golden blob for writing");
    assert(fwrite(tile, 1, GOLDEN_SIZE, f) == GOLDEN_SIZE);
    fclose(f);
    printf("  REGENERATED %s (%zu bytes)\n", path, GOLDEN_SIZE);
  } else {
    static uint8_t blob[GOLDEN_SIZE];
    size_t n;
    f = fopen(path, "rb");
    assert(f && "golden blob missing (see tests/golden/README.md)");
    n = fread(blob, 1, GOLDEN_SIZE + 1u, f);
    fclose(f);
    assert(n == GOLDEN_SIZE && "golden blob has wrong size");
    if (memcmp(blob, tile, GOLDEN_SIZE) != 0) {
      size_t i;
      for (i = 0; i < GOLDEN_SIZE; i++) {
        if (blob[i] != tile[i]) {
          printf("  GOLDEN MISMATCH byte %zu: committed=%u reproduced=%u\n",
                 i, blob[i], tile[i]);
          break;
        }
      }
      assert(0 && "golden tile mismatch: pipeline output changed");
    }
    printf("  PASS: golden tile matches (%zu bytes)\n", GOLDEN_SIZE);
  }

  free(sig);
  noctilio_spectro_shutdown();
  printf("  All passed.\n");
  return 0;
}
