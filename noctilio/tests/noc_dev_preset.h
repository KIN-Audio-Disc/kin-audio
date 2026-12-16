/**
 * @file noc_dev_preset.h
 * @brief The DEV spectrogram preset, defined once for both footprint gates.
 *
 * test_spectro_footprint.c (which measures the seven configured buffers)
 * and tests/noc_footprint_query.c (which hands the same number to the
 * combined RAM gate in test_size_budget.cmake) MUST be looking at the same
 * preset — otherwise the two halves of the budget would be measured on
 * different configurations and the sum would be fiction. The config lives
 * here, once.
 *
 * DEV preset: 2 tiers, finest fft 512, hop 512, 5 slots (one full
 * time-tile set), no history ring. Mirrors the bench DEV row.
 */

#ifndef NOCTILIO_TEST_NOC_DEV_PRESET_H
#define NOCTILIO_TEST_NOC_DEV_PRESET_H

#include "noctilio/noctilio.h"

#include "noc_budget.h"

#include <string.h>

#define NOC_DEV_PRESET_SR 48000u

static inline noctilio_spectro_config_t noc_dev_preset_cfg(void) {
  noctilio_spectro_config_t c;
  memset(&c, 0, sizeof(c));
  c.sample_rate = NOC_DEV_PRESET_SR;
  c.base_fft_size = 256;
  c.base_hop = 512;
  c.num_levels = 2;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 5u; /* explicit: one full time-tile set (2 + 3 across tiers) */
  c.max_history_s = 0u;
  /* The SRAM gate the engine applies at init is the SAME budget the
   * footprint gates measure against (tests/noc_budget.cmake). */
  c.sram_budget_bytes = NOC_RAM_BUDGET_BYTES;
  return c;
}

#endif /* NOCTILIO_TEST_NOC_DEV_PRESET_H */
