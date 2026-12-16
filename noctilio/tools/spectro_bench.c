/**
 * @file spectro_bench.c
 * @brief Measured-cost benchmark for the Noctilio spectral tile engine.
 *
 * Feeds a synthetic swept sine + noise signal through the engine for several
 * seconds of simulated audio and reports, PER PYRAMID LEVEL and overall:
 *
 *   - tiles produced and the measured tile rate (tiles/s of audio),
 *   - pyramid bytes/second at each tier (u8 payload rate),
 *   - wall-clock ns per audio-second and realtime_load (time spent per
 *     second of audio; below 1.0 means the producer keeps up with real time),
 *   - the tile cache memory footprint (slots + staging + tails).
 *
 * It also measures each tier in ISOLATION (a single-level engine per tier)
 * to expose the 4^L work growth the header predicts, and compares the whole
 * pyramid against the finest tier alone to test the ~4/3 prediction.
 *
 * Named configurations are run:
 *   A: 48 kHz base         (fft 256 / hop 4096, 5 levels, finest fft 4096/hop
 * 256) B: 48 kHz fine finest  (fft 256 / hop 4096, 6 levels, finest fft
 * 8192/hop 128)
 *   D4096/D2048/D1024: Phase 9 device candidates (3 tiers, finest hop 256,
 *   3 s window) with the ADR's predicted finest-tier staging for the delta.
 *
 * Build: cmake -DNOCTILIO_BUILD_TOOLS=ON ...
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Monotonic clock shared with the engine (declared in spectro_internal.h). */
extern uint64_t noc_mono_ns(void);

#define BENCH_SR 48000u

/* Real-time headroom ceiling for Config A's absolute realtime_load, gated
 * only in --gate mode (worklist 0.6).
 *
 * Chosen from measurement, not aspiration: the gate runs under the
 * `host-tools` preset (Debug + ASan/UBSan, -O0), where Config A measures
 * 0.238 — and 0.012 in a host Release build. 0.5 is therefore ~2.1x the
 * Debug baseline (2.1x the measured value in the lane the gate actually runs
 * in) and ~42x the Release baseline, which is the wide band a wall-clock
 * threshold needs in order not to flake. It still does its job: a 3x
 * slowdown of the whole engine puts Config A at ~0.71 and fails, while the
 * timing-normalised ratio gate above would stay green at ~1.36. */
#define NOC_REALTIME_CEILING 0.5

/* Deterministic LCG noise. */
static uint32_t lcg_state = 0x13579bdfu;
static float lcg_next(void) {
  lcg_state = lcg_state * 1664525u + 1013904223u;
  return (float)((lcg_state >> 8) & 0xFFFF) / 65535.0f - 0.5f;
}

/* Synthetic signal: swept sine 20 Hz -> 20 kHz over the run, plus a little
 * noise, deterministic, mono-mixed into a stereo chunk. */
static void gen_chunk(noctilio_stereo_f32_t *out, uint32_t frames,
                      uint32_t offset) {
  uint32_t i;
  for (i = 0; i < frames; i++) {
    uint32_t n = offset + i;
    float t = (float)n / (float)BENCH_SR;
    float f = 20.0f + (20000.0f - 20.0f) * (float)n / (360.0f * BENCH_SR);
    float s = 0.5f * sinf(2.0f * (float)M_PI * f * t) + 0.02f * lcg_next();
    out[i].left = s;
    out[i].right = s;
  }
}

static const char *fmt_mb(double bytes_per_s) {
  static char buf[32];
  if (bytes_per_s >= 1e6)
    snprintf(buf, sizeof(buf), "%.1f MB/s", bytes_per_s / 1e6);
  else if (bytes_per_s >= 1e3)
    snprintf(buf, sizeof(buf), "%.1f KB/s", bytes_per_s / 1e3);
  else
    snprintf(buf, sizeof(buf), "%.0f B/s", bytes_per_s);
  return buf;
}

typedef struct {
  uint16_t fft;
  uint16_t hop;
} tier_t;

/* Run one engine configuration and print per-tier + overall measurements.
 * pred_finest_staging_kb < 0 disables the ADR-prediction comparison;
 * otherwise it is the ADR's predicted finest-tier staging for the delta. */
static double run_config(const char *name, uint32_t base_fft, uint32_t base_hop,
                         uint8_t levels, uint32_t seconds, uint32_t chunk,
                         uint32_t history_s, uint32_t explicit_tiles,
                         double pred_finest_staging_kb) {
  noctilio_spectro_config_t cfg;
  noctilio_spectro_stats_t st;
  noctilio_stereo_f32_t *buf;
  uint64_t wall_ns = 0;
  uint32_t pushed = 0;
  uint32_t total = seconds * BENCH_SR;
  uint8_t L;
  uint64_t finest_staging = 0;

  memset(&cfg, 0, sizeof(cfg));
  cfg.sample_rate = BENCH_SR;
  cfg.base_fft_size = (uint16_t)base_fft;
  cfg.base_hop = (uint16_t)base_hop;
  cfg.num_levels = levels;
  cfg.window = NOCTILIO_WINDOW_HANN;
  cfg.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  cfg.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  /* explicit_tiles != 0 pins the cache bound (the device-preset style);
   * otherwise the derive-from-history path is exercised. */
  cfg.max_tiles = explicit_tiles;
  cfg.max_history_s = history_s;

  if (noctilio_spectro_init(&cfg) != NOCTILIO_OK) {
    fprintf(stderr, "  init failed for %s\n", name);
    exit(1);
  }

  buf = (noctilio_stereo_f32_t *)malloc((size_t)chunk * sizeof(*buf));
  if (!buf)
    exit(1);

  /* Measurement via the engine's monotonic clock. */
  {
    uint64_t wall_t0 = noc_mono_ns();
    while (pushed < total) {
      uint32_t n = chunk;
      if (n > total - pushed)
        n = total - pushed;
      gen_chunk(buf, n, pushed);
      if (noctilio_spectro_push(buf, n) != NOCTILIO_OK)
        exit(1);
      pushed += n;
    }
    wall_ns = noc_mono_ns() - wall_t0;
  }

  noctilio_spectro_get_stats(&st);
  {
    double audio_s = (double)st.frames_consumed / (double)BENCH_SR;
    double wall_s = (double)wall_ns / 1e9;
    double ns_per_audio_s = (double)st.samples_clock_ns / audio_s;

    printf("\n== %s ==\n", name);
    printf("  audio simulated : %.1f s  (chunk %u frames)\n", audio_s, chunk);
    printf("  wall time       : %.3f s\n", wall_s);
    printf("  tier |   fft |   hop | bins | time-tiles | tiles/s | bytes/s "
           "(u8)\n");
    {
      uint64_t staging_bytes = 0;
      for (L = 0; L < levels; L++) {
        noctilio_spec_level_t li;
        uint32_t tiles;
        double t_s = (double)st.frames_consumed / (double)BENCH_SR;
        double rate;
        double bps;
        uint32_t ny;
        uint64_t tier_staging;
        noctilio_spectro_level_info(L, &li);
        tiles = noctilio_spectro_tiles_x(L);
        rate = (double)tiles / t_s;
        /* Full-spectrum u8 payload rate for this tier: every bin of every
         * column is one byte. Matches the header's cost model (fft 4096 /
         * hop 256 -> 187.5 * 2049 = 384,000 B/s), so the tiers double in
         * tile count AND in bins, i.e. values/s grows 4^L per level. */
        bps = (double)BENCH_SR / (double)li.hop * (double)li.bins;
        ny = (li.bins + NOCTILIO_TILE_BINS - 1u) / NOCTILIO_TILE_BINS;
        tier_staging = (uint64_t)ny * NOCTILIO_TILE_VALUES;
        staging_bytes += tier_staging;
        if (L == (uint8_t)(levels - 1u))
          finest_staging = tier_staging;
        printf("  %4u | %5u | %5u | %4u | %10u | %9.1f | %s\n", L, li.fft_size,
               li.hop, li.bins, tiles, rate, fmt_mb(bps));
      }
      printf("  -----------------------------------------------\n");
      /* Cache slots carry the seqlock seq + key beside the 16 KB payload;
       * per-level staging is scratch (one 128-column band per freq tile). */
      printf("  cache slots    : %u x %zu B = %.1f KB (incl. seqlock+key)\n",
             st.cache_capacity, (size_t)NOCTILIO_TILE_VALUES + 16u,
             (double)st.cache_capacity * ((double)NOCTILIO_TILE_VALUES + 16.0) /
                 1024.0);
      printf(
          "  col staging    : %.1f KB (sum over tiers of ny*16 KB, scratch)\n",
          (double)staging_bytes / 1024.0);
      printf(
          "  total engine   : %.1f KB\n",
          ((double)st.cache_capacity * ((double)NOCTILIO_TILE_VALUES + 16.0) +
           (double)staging_bytes) /
              1024.0);
      /* Authoritative footprint (cache + staging + per-level buffers +
       * plans) straight from the budget-gate query, plus the ADR delta. */
      {
        noctilio_spectro_footprint_t fp;
        if (noctilio_spectro_footprint(&cfg, &fp) == NOCTILIO_OK) {
          printf("  footprint query: cache %.1f + staging %.1f + window %.1f + "
                 "fftbuf %.1f + ring %.1f + peaks %.1f + plans %.1f = "
                 "total %.1f KB\n",
                 (double)fp.cache_bytes / 1024.0,
                 (double)fp.staging_bytes / 1024.0,
                 (double)fp.window_bytes / 1024.0,
                 (double)fp.fftbuf_bytes / 1024.0,
                 (double)fp.ring_bytes / 1024.0,
                 (double)fp.peaks_bytes / 1024.0,
                 (double)fp.plan_bytes / 1024.0,
                 (double)fp.total_bytes / 1024.0);
          printf("  vs 190 KiB SRAM budget: %.1f KB %s\n",
                 (double)fp.total_bytes / 1024.0,
                 fp.total_bytes <= (uint64_t)190 * 1024u ? "FITS" : "OVER");
        }
        if (pred_finest_staging_kb >= 0.0) {
          double meas = (double)finest_staging / 1024.0;
          printf("  ADR prediction (finest-tier staging): %.1f KB, measured "
                 "%.1f KB, delta %+.1f KB\n",
                 pred_finest_staging_kb, meas, meas - pred_finest_staging_kb);
        }
      }
    }
    printf("  frames         : %llu\n", (unsigned long long)st.frames_consumed);
    printf("  samples_clock  : %llu ns\n",
           (unsigned long long)st.samples_clock_ns);
    printf("  ns per audio-s : %.0f\n", ns_per_audio_s);
    printf("  realtime_load  : %.4f  (%s)\n", st.realtime_load,
           st.realtime_load < 1.0 ? "keeps up with real time" : "OVER BUDGET");
    printf("  tiles produced : %u   evicted: %u\n", st.tiles_produced,
           st.tiles_evicted);
  }
  free(buf);
  noctilio_spectro_shutdown();
  return st.realtime_load;
}

/* One tier of the pyramid as a standalone single-level engine. Returns the
 * measured realtime_load. */
static double run_tier_isolated(const tier_t *t, uint32_t seconds,
                                uint32_t chunk) {
  noctilio_spectro_config_t cfg;
  noctilio_spectro_stats_t st;
  noctilio_stereo_f32_t *buf;
  uint32_t pushed = 0;
  uint32_t total = seconds * BENCH_SR;

  memset(&cfg, 0, sizeof(cfg));
  cfg.sample_rate = BENCH_SR;
  cfg.base_fft_size = t->fft;
  cfg.base_hop = t->hop;
  cfg.num_levels = 1;
  cfg.window = NOCTILIO_WINDOW_HANN;
  cfg.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  cfg.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  cfg.max_tiles = 256;
  cfg.max_history_s = 0;

  if (noctilio_spectro_init(&cfg) != NOCTILIO_OK)
    exit(1);
  buf = (noctilio_stereo_f32_t *)malloc((size_t)chunk * sizeof(*buf));
  if (!buf)
    exit(1);

  while (pushed < total) {
    uint32_t n = chunk;
    if (n > total - pushed)
      n = total - pushed;
    gen_chunk(buf, n, pushed);
    if (noctilio_spectro_push(buf, n) != NOCTILIO_OK)
      exit(1);
    pushed += n;
  }
  noctilio_spectro_get_stats(&st);
  free(buf);
  noctilio_spectro_shutdown();
  return st.realtime_load;
}

int main(int argc, char **argv) {
  /* Gate mode (used by the CTest spectro_bench_gate test): two independent
   * assertions, both with deliberately WIDE bands so the gate cannot flake:
   *
   *   1. the measured whole-pyramid/finest-tier ratio must fall inside
   *      1.2..1.6 (measured 1.361 Debug / 1.37-1.42 Release, header
   *      prediction 1.333). Timing-normalised — blind to a uniform slowdown.
   *   2. Config A's absolute realtime_load must stay under
   *      NOC_REALTIME_CEILING (top of file). This is the real-time headroom the
   *      ratio gate cannot see: a 3x regression of the whole engine keeps
   *      the ratio at ~1.36 and still fails here.
   *
   * Default runs still always exit 0. */
  double load_config_a = 0.0;
  bool gate = false;
  {
    int i;
    for (i = 1; i < argc; i++) {
      if (strcmp(argv[i], "--gate") == 0)
        gate = true;
    }
  }
  /* Config A: the header's canonical 48 kHz pyramid. Its realtime_load is
   * the ONE absolute timing number this tool gates (see the headroom check at
   * the end of main) — the ratio gate below is timing-NORMALISED and so is
   * blind to a uniform slowdown. */
  load_config_a = run_config(
      "Config A: 48 kHz base pyramid (fft 256/hop 4096, 5 levels)", 256u, 4096u,
      5u, 60u, 2048u, 10u, 0u, -1.0);

  /* Config B: the same base with a finer finest tier. */
  run_config("Config B: 48 kHz, fine finest tier (fft 256/hop 4096, 6 levels)",
             256u, 4096u, 6u, 60u, 2048u, 10u, 0u, -1.0);

  /* ── Phase 9 device candidates: fewest tiers for a usable zoom range ──
   * Three tiers (4x zoom), finest hop 256 like the desktop finest so the
   * staging comparison is apples-to-apples, 3 s sliding window (the
   * device keeps a bounded window, not desktop-full history). The last
   * argument is the ADR's predicted finest-tier staging for the delta. */
  run_config("Device D4096: 3 tiers, finest fft 4096/hop 256 (1024/2048/4096)",
             1024u, 1024u, 3u, 20u, 2048u, 3u, 0u, 272.0);
  run_config("Device D2048: 3 tiers, finest fft 2048/hop 256 (512/1024/2048)",
             512u, 1024u, 3u, 20u, 2048u, 3u, 0u, 144.0);
  run_config("Device D1024: 3 tiers, finest fft 1024/hop 256 (256/512/1024)",
             256u, 1024u, 3u, 20u, 2048u, 3u, 0u, 80.0);
  /* DEV: the device preset (2 tiers, finest fft 512/hop 256, 5 slots =
   * one full time-tile set, 190 KiB budget). No ADR prediction exists
   * for it; the gate is the budget line in its own block. */
  run_config("Device DEV: preset (fft 256/512, hop 512/256, 5 slots)", 256u,
             512u, 2u, 20u, 2048u, 0u, 5u, -1.0);

  /* ── Isolated per-tier cost (4^L shape) and the 4/3 pyramid check ─── */
  {
    static const tier_t tiers[6] = {
        {256, 4096}, {512, 2048}, {1024, 1024},
        {2048, 512}, {4096, 256}, {8192, 128},
    };
    double load[6];
    int i;

    printf("\n== Isolated tier cost (single-level engines, 20 s audio) ==\n");
    printf("  tier |   fft |    hop | realtime_load | vs previous\n");
    for (i = 0; i < 6; i++) {
      load[i] = run_tier_isolated(&tiers[i], 20u, 2048u);
      printf("  %4d | %5u | %5u | %12.5f |", i, tiers[i].fft, tiers[i].hop,
             load[i]);
      if (i > 0) {
        double ratio = load[i] / load[i - 1];
        printf(" x%.2f (predicted ~x4)", ratio);
      }
      printf("\n");
    }

    /* Whole pyramid (levels 0..4) vs finest tier alone (tier 4). */
    {
      noctilio_spectro_config_t c;
      noctilio_spectro_stats_t st;
      noctilio_stereo_f32_t *buf;
      uint32_t pushed = 0;
      const uint32_t total = 20u * BENCH_SR;

      memset(&c, 0, sizeof(c));
      c.sample_rate = BENCH_SR;
      c.base_fft_size = 256;
      c.base_hop = 4096;
      c.num_levels = 5;
      c.window = NOCTILIO_WINDOW_HANN;
      c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
      c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
      c.max_tiles = 256;
      c.max_history_s = 0;
      noctilio_spectro_init(&c);
      buf = (noctilio_stereo_f32_t *)malloc(2048u * sizeof(*buf));
      if (!buf)
        return 1;
      while (pushed < total) {
        uint32_t n = 2048u;
        if (n > total - pushed)
          n = total - pushed;
        gen_chunk(buf, n, pushed);
        noctilio_spectro_push(buf, n);
        pushed += n;
      }
      noctilio_spectro_get_stats(&st);
      free(buf);
      noctilio_spectro_shutdown();

      printf("\n== 4/3 prediction (header cost model) ==\n");
      printf("  whole pyramid (5 levels) realtime_load : %.5f\n",
             st.realtime_load);
      printf("  finest tier 4 alone  (fft 4096/hop 256): %.5f\n", load[4]);
      printf("  measured ratio whole/finest           : %.3f\n",
             st.realtime_load / load[4]);
      printf("  header predicts ~4/3 = %.3f\n", 4.0 / 3.0);
      if (load[4] > 0.0) {
        double ratio = st.realtime_load / load[4];
        bool matches = ratio > 1.2 && ratio < 1.6;
        printf("  prediction %s\n", matches
                                        ? "MATCHES (within 1.2..1.6)"
                                        : "DOES NOT MATCH - see numbers above");
        if (gate && !matches) {
          fprintf(stderr,
                  "GATE FAILED: whole/finest ratio %.3f outside 1.2..1.6\n",
                  ratio);
          return 1;
        }
      } else if (gate) {
        fprintf(stderr, "GATE FAILED: finest-tier load is zero, no ratio\n");
        return 1;
      }
    }
  }

  /* ── Real-time headroom (worklist 0.6) ────────────────────────────────
   * The only absolute-timing gate anywhere in the suite. Both gates print
   * their numbers unconditionally so a failure is diagnosable from the
   * CTest log without a re-run. */
  printf("\n== real-time headroom (Config A, absolute) ==\n");
  printf("  measured realtime_load : %.4f\n", load_config_a);
  printf("  ceiling                : %.4f\n", (double)NOC_REALTIME_CEILING);
  if (gate) {
    if (!(load_config_a > 0.0)) {
      fprintf(stderr,
              "GATE FAILED: Config A realtime_load is %f — the engine did "
              "no measurable work, so headroom is meaningless\n",
              load_config_a);
      return 1;
    }
    if (load_config_a >= (double)NOC_REALTIME_CEILING) {
      fprintf(stderr,
              "GATE FAILED: Config A realtime_load %.4f >= ceiling %.4f "
              "(measured baseline 0.238 Debug+ASan / 0.012 Release) — a "
              "slowdown this large no longer hides behind the 4/3 ratio\n",
              load_config_a, (double)NOC_REALTIME_CEILING);
      return 1;
    }
    printf("  headroom gate %s\n", "PASSED");
  }
  return 0;
}
