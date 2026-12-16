/**
 * @file test_spectro_cross_golden.c
 * @brief Cross-target spectro golden: S16 in, engine u8 tiles AND RGBA out.
 *
 * Reads the committed corpus in fixtures/spectro-golden/, runs the SHIPPED
 * spectro pipeline (no re-implemented DSP), and compares both tile bytes and
 * engine-derived RGBA bytes. The fixture README states the exact window,
 * dB, band and colour rules; this test never restates them.
 *
 * Regeneration (intentional pipeline/colour change only):
 *   NOCTILIO_REGEN_SPECTRO_GOLDEN=1 ctest -R test_spectro_cross_golden
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_dsp.h"
#include "noctilio/noctilio_tiles.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef NOCTILIO_SPECTRO_FIXTURE_DIR
#define NOCTILIO_SPECTRO_FIXTURE_DIR "fixtures/spectro-golden"
#endif

#define INPUT_FRAMES 40000u
#define LINE_MAX 256

typedef struct {
  noctilio_spectro_config_t cfg;
  uint8_t level;
  uint32_t tile_x;
  uint32_t bins;
  uint32_t tiles_y;
  float bin_hz;
  float dt_s;
  noctilio_spectro_ramp_t ramp;
} fixture_t;

static void fixture_path(char *dst, size_t cap, const char *name) {
  int n = snprintf(dst, cap, "%s/%s", NOCTILIO_SPECTRO_FIXTURE_DIR, name);
  assert(n > 0 && (size_t)n < cap);
}

static void read_blob(const char *path, uint8_t **out, size_t *n) {
  FILE *f = fopen(path, "rb");
  long len;
  assert(f && "fixture missing");
  assert(fseek(f, 0, SEEK_END) == 0);
  len = ftell(f);
  assert(len > 0);
  assert(fseek(f, 0, SEEK_SET) == 0);
  *out = (uint8_t *)malloc((size_t)len);
  assert(*out);
  *n = fread(*out, 1, (size_t)len, f);
  assert(*n == (size_t)len);
  fclose(f);
}

static void write_blob(const char *path, const uint8_t *p, size_t n) {
  FILE *f = fopen(path, "wb");
  assert(f && "cannot regenerate fixture");
  assert(fwrite(p, 1, n, f) == n);
  fclose(f);
}

static void parse_config(fixture_t *fx) {
  char path[1024], line[LINE_MAX];
  FILE *f;
  memset(fx, 0, sizeof(*fx));
  fixture_path(path, sizeof(path), "config.txt");
  f = fopen(path, "rb");
  assert(f && "config.txt missing");
  while (fgets(line, sizeof(line), f)) {
    char *eq = strchr(line, '=');
    char *v;
    if (line[0] == '#' || !eq)
      continue;
    *eq = '\0';
    v = eq + 1;
    if (!strcmp(line, "sample_rate"))
      fx->cfg.sample_rate = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "base_fft_size"))
      fx->cfg.base_fft_size = (uint16_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "base_hop"))
      fx->cfg.base_hop = (uint16_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "num_levels"))
      fx->cfg.num_levels = (uint8_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "window"))
      assert(!strcmp(v, "hann\n") && "fixture window is fixed to hann");
    else if (!strcmp(line, "db_floor"))
      fx->cfg.db_floor = strtof(v, NULL);
    else if (!strcmp(line, "db_ceil"))
      fx->cfg.db_ceil = strtof(v, NULL);
    else if (!strcmp(line, "max_tiles"))
      fx->cfg.max_tiles = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "max_history_s"))
      fx->cfg.max_history_s = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "level"))
      fx->level = (uint8_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "tile_x"))
      fx->tile_x = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "bins"))
      fx->bins = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "tiles_y"))
      fx->tiles_y = (uint32_t)strtoul(v, NULL, 10);
    else if (!strcmp(line, "bin_hz"))
      fx->bin_hz = strtof(v, NULL);
    else if (!strcmp(line, "dt_s"))
      fx->dt_s = strtof(v, NULL);
    else if (!strcmp(line, "ramp"))
      fx->ramp = strncmp(v, "viridis", 7) == 0
                     ? NOCTILIO_SPECTRO_RAMP_VIRIDIS
                     : NOCTILIO_SPECTRO_RAMP_INFERNO;
    else
      assert(0 && "unknown fixture config key");
  }
  fclose(f);
  fx->cfg.window = NOCTILIO_WINDOW_HANN;
  assert(fx->cfg.sample_rate == 48000u && fx->cfg.base_fft_size == 256u);
  assert(fx->cfg.base_hop == 1024u && fx->cfg.num_levels == 3u);
  assert(fx->cfg.db_floor == NOCTILIO_DB_FLOOR_DEFAULT);
  assert(fx->cfg.db_ceil == NOCTILIO_DB_CEIL_DEFAULT);
  assert(fx->level == 2u && fx->tile_x == 0u);
  assert(fx->ramp == NOCTILIO_SPECTRO_RAMP_VIRIDIS);
}

/* The committed S16 corpus is regenerated from THIS rule, and verified
 * against it on every run. All arithmetic is integer except the cosine;
 * both channels carry the same sample. */
static void make_input(uint8_t *dst) {
  const double pi = 3.14159265358979323846;
  uint32_t state = 0xC0FFEE42u;
  uint32_t i;
  for (i = 0; i < INPUT_FRAMES; i++) {
    double nz, s, q;
    int32_t v;
    uint16_t le;
    state = state * 1664525u + 1013904223u;
    nz = (double)((state >> 8) & 0xFFFFu) / 65535.0 - 0.5;
    s = 0.4 * nz + 0.25 * cos(2.0 * pi * 880.0 * (double)i / 48000.0);
    q = s * 32768.0;
    v = (q >= 0.0) ? (int32_t)floor(q + 0.5) : (int32_t)ceil(q - 0.5);
    if (v < -32768)
      v = -32768;
    if (v > 32767)
      v = 32767;
    le = (uint16_t)v;
    dst[i * 4u] = (uint8_t)(le & 0xFFu);
    dst[i * 4u + 1u] = (uint8_t)(le >> 8);
    dst[i * 4u + 2u] = dst[i * 4u];
    dst[i * 4u + 3u] = dst[i * 4u + 1u];
  }
}

int main(void) {
  fixture_t fx;
  noctilio_stereo_s16_t *s16;
  noctilio_stereo_f32_t *f32;
  noctilio_spec_level_t li;
  noctilio_tile_view_t meta;
  noctilio_spectro_diagnostics_t diag;
  uint8_t *input, *tiles, *exp_tiles, *rgba, *exp_rgba;
  size_t input_n, tiles_n, exp_tiles_n, exp_rgba_n;
  char path[1024];
  uint8_t *single;
  uint32_t y;
  int regen = getenv("NOCTILIO_REGEN_SPECTRO_GOLDEN") != NULL;

  printf("test_spectro_cross_golden:\n");
  parse_config(&fx);
  assert(noctilio_spectro_validate_config(&fx.cfg, &diag) == NOCTILIO_OK);
  assert(diag.refusal == NOCTILIO_SPECTRO_REFUSAL_OK);
  assert(diag.bins == fx.bins && fabsf(diag.bin_hz - fx.bin_hz) < 1e-4f);
  assert(fabsf(diag.dt_s - fx.dt_s) < 1e-7f);
  assert(noctilio_spectro_validate_band_map(&fx.cfg, fx.level, fx.bins,
                                            24000.0f, &diag) == NOCTILIO_OK);

  fixture_path(path, sizeof(path), "input.s16le");
  if (regen) {
    input = NULL;
    input_n = 0u;
  } else {
    read_blob(path, &input, &input_n);
    assert(input_n == INPUT_FRAMES * 4u);
  }
  single = (uint8_t *)malloc(INPUT_FRAMES * 4u);
  assert(single);
  make_input(single);
  if (!regen)
    assert(memcmp(single, input, input_n) == 0 && "S16 corpus drifted");

  s16 = (noctilio_stereo_s16_t *)malloc((size_t)INPUT_FRAMES * sizeof(*s16));
  assert(s16);
  memcpy(s16, single, (size_t)INPUT_FRAMES * 4u);
  f32 = (noctilio_stereo_f32_t *)malloc((size_t)INPUT_FRAMES * sizeof(*f32));
  assert(f32);
  noctilio_s16_to_f32(f32, s16, INPUT_FRAMES);

  assert(noctilio_spectro_init(&fx.cfg) == NOCTILIO_OK);
  assert(noctilio_spectro_push(f32, INPUT_FRAMES) == NOCTILIO_OK);
  assert(noctilio_spectro_level_info(fx.level, &li) == NOCTILIO_OK);
  assert(li.bins == fx.bins);
  assert(noctilio_spectro_tiles_y(fx.level) == fx.tiles_y);
  assert(noctilio_spectro_tiles_x(fx.level) > 0u);

  tiles_n = (size_t)fx.tiles_y * NOCTILIO_TILE_VALUES;
  tiles = (uint8_t *)malloc(tiles_n);
  rgba = (uint8_t *)malloc(tiles_n * 4u);
  assert(tiles && rgba);
  for (y = 0; y < fx.tiles_y; y++) {
    assert(noctilio_spectro_copy_tile(fx.level, fx.tile_x, y,
                                      tiles + (size_t)y * NOCTILIO_TILE_VALUES,
                                      &meta) == NOCTILIO_OK);
    assert(meta.tile_x == fx.tile_x && meta.tile_y == y);
    assert(meta.hop == li.hop);
    assert(noctilio_spectro_tile_rgba(
               tiles + (size_t)y * NOCTILIO_TILE_VALUES,
               rgba + (size_t)y * NOCTILIO_TILE_VALUES * 4u,
               NOCTILIO_TILE_VALUES, fx.ramp) == NOCTILIO_OK);
  }

  exp_tiles = NULL;
  exp_rgba = NULL;
  exp_tiles_n = exp_rgba_n = 0u;
  if (!regen) {
    fixture_path(path, sizeof(path), "tiles.u8.bin");
    read_blob(path, &exp_tiles, &exp_tiles_n);
    fixture_path(path, sizeof(path), "rgba.u8.bin");
    read_blob(path, &exp_rgba, &exp_rgba_n);
    assert(exp_tiles_n == tiles_n && exp_rgba_n == tiles_n * 4u);
  }
  if (regen) {
    fixture_path(path, sizeof(path), "input.s16le");
    write_blob(path, single, (size_t)INPUT_FRAMES * 4u);
    fixture_path(path, sizeof(path), "tiles.u8.bin");
    write_blob(path, tiles, tiles_n);
    fixture_path(path, sizeof(path), "rgba.u8.bin");
    write_blob(path, rgba, tiles_n * 4u);
    printf("  REGENERATED corpus (input %zu, tiles %zu, rgba %zu bytes)\n",
           input_n, tiles_n, tiles_n * 4u);
  } else {
    assert(memcmp(exp_tiles, tiles, tiles_n) == 0 && "u8 tile golden mismatch");
    assert(memcmp(exp_rgba, rgba, tiles_n * 4u) == 0 && "RGBA golden mismatch");
    printf("  PASS: %zu tile bytes + %zu RGBA bytes byte-for-byte\n",
           tiles_n, tiles_n * 4u);
  }

  free(input);
  free(single);
  free(s16);
  free(f32);
  free(tiles);
  free(rgba);
  free(exp_tiles);
  free(exp_rgba);
  noctilio_spectro_shutdown();
  printf("  All passed.\n");
  return 0;
}
