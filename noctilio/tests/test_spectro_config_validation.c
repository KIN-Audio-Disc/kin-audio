/**
 * @file test_spectro_config_validation.c
 * @brief Named refusals for invalid spectro rate / window / band / dt maps.
 *
 * init's ERR_PARAM contract is unchanged (existing tests pin it); this test
 * exercises the validator that names WHY a configuration was refused, plus
 * the band-map validator consumers must call before drawing a viewport.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static noctilio_spectro_config_t base_cfg(void) {
  noctilio_spectro_config_t c;
  memset(&c, 0, sizeof(c));
  c.sample_rate = 48000u;
  c.base_fft_size = 256u;
  c.base_hop = 1024u;
  c.num_levels = 3u;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 256u;
  return c;
}

static void expect(noctilio_spectro_config_t c,
                   noctilio_spectro_refusal_t want) {
  noctilio_spectro_diagnostics_t d;
  noctilio_err_t err = noctilio_spectro_validate_config(&c, &d);
  if (err != NOCTILIO_ERR_PARAM || d.refusal != want)
    printf("  case: want=%s got=%s err=%d\n",
           noctilio_spectro_refusal_name(want),
           noctilio_spectro_refusal_name(d.refusal), (int)err);
  assert(err == NOCTILIO_ERR_PARAM);
  assert(d.refusal == want);
  assert(strcmp(noctilio_spectro_refusal_name(d.refusal),
                noctilio_spectro_refusal_name(want)) == 0);
  /* init keeps the historic generic refusal. */
  assert(noctilio_spectro_init(&c) == NOCTILIO_ERR_PARAM);
  assert(!noctilio_spectro_is_initialised());
}

int main(void) {
  noctilio_spectro_config_t c = base_cfg();
  noctilio_spectro_diagnostics_t d;
  uint8_t lut[NOCTILIO_SPECTRO_LUT_SIZE * 4u];
  uint8_t v[3] = {0u, 128u, 255u};
  uint8_t px[12];

  printf("test_spectro_config_validation:\n");

  assert(noctilio_spectro_validate_config(NULL, &d) == NOCTILIO_ERR_PARAM);
  assert(d.refusal == NOCTILIO_SPECTRO_REFUSAL_NULL);
  assert(noctilio_spectro_validate_config(&c, NULL) == NOCTILIO_ERR_PARAM);
  assert(noctilio_spectro_validate_config(&c, &d) == NOCTILIO_OK);
  assert(d.refusal == NOCTILIO_SPECTRO_REFUSAL_OK);
  assert(d.bins == 513u && d.bin_hz > 46.87f && d.bin_hz < 46.88f);
  assert(fabsf(d.dt_s - 256.0f / 48000.0f) < 1e-7f);
  assert(strcmp(noctilio_spectro_refusal_name(d.refusal), "ok") == 0);

  c.sample_rate = 7999u;       expect(c, NOCTILIO_SPECTRO_REFUSAL_RATE);
  c = base_cfg(); c.sample_rate = NOCTILIO_MAX_SAMPLE_RATE + 1u;
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_RATE);
  c = base_cfg(); c.base_fft_size = 100u;
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_FFT);
  c = base_cfg(); c.num_levels = 0u;
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_LEVELS);
  c = base_cfg(); c.base_fft_size = 2048u; c.num_levels = 4u;
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_LEVELS);
  c = base_cfg(); c.base_hop = 0u;
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_HOP);
  c = base_cfg(); c.window = (noctilio_window_type_t)(NOCTILIO_WINDOW_KAISER + 1);
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_WINDOW);
  c = base_cfg(); c.db_floor = 0.0f; c.db_ceil = -100.0f;
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_DB);
  c = base_cfg(); c.db_ceil = NAN;
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_DB);
  /* 8192-bin window at 8 kHz resolves below 1 Hz: named Nyquist refusal. */
  c = base_cfg(); c.sample_rate = 8000u; c.base_fft_size = 8192u;
  c.num_levels = 1u;          expect(c, NOCTILIO_SPECTRO_REFUSAL_NYQUIST);
  /* Finest hop 16384 at 8 kHz = 2.048 s per column: named dt refusal. */
  c = base_cfg(); c.sample_rate = 8000u; c.base_hop = 16384u;
  c.num_levels = 1u;          expect(c, NOCTILIO_SPECTRO_REFUSAL_DT);
  c = base_cfg(); c.max_tiles = 0u;
                              expect(c, NOCTILIO_SPECTRO_REFUSAL_TILES);

  /* Band-map refusals: arbitrary fmax and band count are not accepted. */
  c = base_cfg();
  assert(noctilio_spectro_validate_band_map(&c, 255u, 10u, 1000.0f, &d) ==
         NOCTILIO_ERR_PARAM);
  assert(d.refusal == NOCTILIO_SPECTRO_REFUSAL_LEVELS);
  assert(noctilio_spectro_validate_band_map(&c, 2u, 10u, 24001.0f, &d) ==
         NOCTILIO_ERR_PARAM);
  assert(d.refusal == NOCTILIO_SPECTRO_REFUSAL_NYQUIST);
  assert(noctilio_spectro_validate_band_map(&c, 2u, 0u, 20000.0f, &d) ==
         NOCTILIO_ERR_PARAM);
  assert(d.refusal == NOCTILIO_SPECTRO_REFUSAL_BANDS);
  assert(noctilio_spectro_validate_band_map(&c, 2u, 514u, 20000.0f, &d) ==
         NOCTILIO_ERR_PARAM);
  assert(d.refusal == NOCTILIO_SPECTRO_REFUSAL_BANDS);
  assert(noctilio_spectro_validate_band_map(&c, 2u, 513u, 20000.0f, &d) ==
         NOCTILIO_OK);
  assert(d.bins == 513u && d.level == 2u);

  /* Colour export: LUT and u8->RGBA are engine-owned, no consumer LUT. */
  assert(noctilio_spectro_rgba_lut(NOCTILIO_SPECTRO_RAMP_VIRIDIS, lut) ==
         NOCTILIO_OK);
  assert(lut[3] == 255u && lut[NOCTILIO_SPECTRO_LUT_SIZE * 4u - 1u] == 255u);
  assert(noctilio_spectro_tile_rgba(v, px, 3u,
                                    NOCTILIO_SPECTRO_RAMP_VIRIDIS) ==
         NOCTILIO_OK);
  assert(memcmp(px, lut, 4u) == 0);
  assert(memcmp(px + 4u, lut + 128u * 4u, 4u) == 0);
  assert(memcmp(px + 8u, lut + 255u * 4u, 4u) == 0);
  assert(noctilio_spectro_tile_rgba(NULL, px, 1u,
                                    NOCTILIO_SPECTRO_RAMP_VIRIDIS) ==
         NOCTILIO_ERR_PARAM);
  assert(noctilio_spectro_rgba_lut((noctilio_spectro_ramp_t)99, lut) ==
         NOCTILIO_ERR_PARAM);
  assert(!strcmp(noctilio_spectro_ramp_name(NOCTILIO_SPECTRO_RAMP_VIRIDIS),
                 "viridis"));
  assert(!strcmp(noctilio_spectro_ramp_name(NOCTILIO_SPECTRO_RAMP_INFERNO),
                 "inferno"));

  printf("  PASS: named refusals + engine colour export\n");
  return 0;
}
