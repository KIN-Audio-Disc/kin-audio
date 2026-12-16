/**
 * @file noc_footprint_query.c
 * @brief Prints the DEV preset's configured-buffer footprint, machine
 *        readable, for the combined RAM gate (test_size_budget.cmake).
 *
 * This is not a test — it is the bridge that lets one gate see both halves
 * of the SRAM budget. test_spectro_footprint.c owns the *assertions* about
 * the seven parts; this program only reports the same numbers (from the
 * same preset, tests/noc_dev_preset.h) so test_size_budget.cmake can assert
 * static RAM + buffers <= the budget without hand-copying 185,656 anywhere.
 *
 * Output contract (parsed by tests/test_size_budget.cmake):
 *   NOC_DEV_PRESET_BUFFERS=<total bytes>
 *   NOC_DEV_PRESET_PART <name>=<bytes>   (one line per part)
 *
 * Exits non-zero if the query itself fails, so a broken footprint query is
 * a loud gate failure, never a zero that silently passes the sum.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"

#include "noc_dev_preset.h"

#include <stdio.h>

int main(void) {
  noctilio_spectro_config_t cfg = noc_dev_preset_cfg();
  noctilio_spectro_footprint_t fp;

  if (noctilio_spectro_footprint(&cfg, &fp) != NOCTILIO_OK) {
    fprintf(stderr, "noc_footprint_query: footprint query failed\n");
    return 1;
  }

  printf("NOC_DEV_PRESET_PART cache=%llu\n", (unsigned long long)fp.cache_bytes);
  printf("NOC_DEV_PRESET_PART staging=%llu\n",
         (unsigned long long)fp.staging_bytes);
  printf("NOC_DEV_PRESET_PART window=%llu\n",
         (unsigned long long)fp.window_bytes);
  printf("NOC_DEV_PRESET_PART fftbuf=%llu\n",
         (unsigned long long)fp.fftbuf_bytes);
  printf("NOC_DEV_PRESET_PART ring=%llu\n",
         (unsigned long long)fp.ring_bytes);
  printf("NOC_DEV_PRESET_PART peaks=%llu\n",
         (unsigned long long)fp.peaks_bytes);
  printf("NOC_DEV_PRESET_PART plan=%llu\n",
         (unsigned long long)fp.plan_bytes);
  printf("NOC_DEV_PRESET_BUFFERS=%llu\n",
         (unsigned long long)fp.total_bytes);
  return 0;
}
