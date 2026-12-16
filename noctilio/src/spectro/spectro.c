/**
 * @file spectro.c
 * @brief Noctilio spectral tile engine — engine core.
 *
 * Streaming multi-level STFT. Every pyramid level is a genuine STFT with its
 * own window and hop (level 0 coarsest; each higher level doubles the FFT
 * size and halves the hop), so a level is never a mip of a finer one — that
 * is what keeps "zoomed out" views crisp instead of smeared.
 *
 * The producer path (noctilio_spectro_push) is allocation-free and lock-free:
 * every buffer, FFT plan and window is created in noctilio_spectro_init, and
 * each level carries its own overlap/input tail across calls, so the caller
 * may push any frame count. Cost per call is O(frames * num_levels).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
/* glibc hides clock_gettime/CLOCK_MONOTONIC when the translation unit is strict
 * ANSI (-std=c11 defines __STRICT_ANSI__) unless a feature-test macro asks for
 * POSIX. macOS exposes them unconditionally, so a macOS build cannot see this
 * class of defect at all — only the Linux CI can. Deliberately Linux-only:
 * defining _POSIX_C_SOURCE on another target would change what ITS headers
 * expose, which is not this file's business. */
#define _POSIX_C_SOURCE 200809L
#endif

#include "spectro/spectro_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

noctilio_spectro_t g_noctilio_spectro;

/* ── Monotonic clock (portable shim) ──────────────────────────────────── */

#if defined(__unix__) || defined(__APPLE__)
#include <time.h>

uint64_t noc_mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#else
/* Portable scalar fallback: CPU time is monotonic and needs nothing outside
 * the C standard. Used only on targets without clock_gettime(). */
#include <time.h>

uint64_t noc_mono_ns(void) {
  clock_t c = clock();
  if (c == (clock_t)-1)
    return 0;
  return (uint64_t)c * 1000000000ULL / (uint64_t)CLOCKS_PER_SEC;
}
#endif

/* ── Ring helper (per-level overlap/input tail) ───────────────────────── */

void noc_ring_init(noc_ring_t *r, float *data, uint32_t cap) {
  r->data = data;
  r->cap = cap;
  r->head = 0;
  r->count = 0;
  r->base = 0;
}

void noc_ring_push(noc_ring_t *r, float v) {
  if (r->count == r->cap) {
    /* Full: overwrite the oldest sample and advance the window. */
    r->data[r->head] = v;
    r->head = (r->head + 1u) % r->cap;
    r->base++;
  } else {
    uint32_t idx = (r->head + r->count) % r->cap;
    r->data[idx] = v;
    r->count++;
  }
}

float noc_ring_get(const noc_ring_t *r, uint64_t abs) {
  uint32_t idx = (r->head + (uint32_t)(abs - r->base)) % r->cap;
  return r->data[idx];
}

/* ── Level helpers ────────────────────────────────────────────────────── */

static bool level_is_valid_fft(uint32_t v) {
  return v >= 32u && v <= 8192u && (v & (v - 1u)) == 0u;
}

/* ── Lifecycle ────────────────────────────────────────────────────────── */

/**
 * max_tiles default derivation (documented in the header contract):
 *
 * Tile production rate at level L is sample_rate / (128 * hop(L)) tiles per
 * second. hop halves per level, so the finest level produces tiles fastest
 * and the whole pyramid's combined rate is about 2x the finest level alone
 * (sum of 2^L over K levels, dominated by the finest). With max_tiles == 0
 * the cache must retain the last max_history_s seconds at EVERY level:
 *
 *     max_tiles = ceil(max_history_s * 2 * sample_rate / (128 * hop_finest))
 */
static uint32_t derive_max_tiles(const noctilio_spectro_config_t *cfg) {
  uint16_t hop_finest = (uint16_t)(cfg->base_hop >> (cfg->num_levels - 1u));
  uint64_t numer = (uint64_t)cfg->max_history_s * 2u * cfg->sample_rate;
  uint64_t denom = (uint64_t)128u * hop_finest;
  return (uint32_t)((numer + denom - 1u) / denom);
}

/* Shared config validation (same gates as init; footprint needs it too). */
/* ONE named config gate. init/footprint still return ERR_PARAM (their
 * historic contract); the public validators expose the reason enum. */
static noctilio_spectro_refusal_t noc_cfg_refusal(
    const noctilio_spectro_config_t *cfg,
    noctilio_spectro_diagnostics_t *out) {
  uint32_t finest_fft;
  uint32_t finest_hop;

  if (out)
    memset(out, 0, sizeof(*out));
  if (!cfg)
    return NOCTILIO_SPECTRO_REFUSAL_NULL;
  if (cfg->sample_rate < 8000u ||
      cfg->sample_rate > NOCTILIO_MAX_SAMPLE_RATE)
    return NOCTILIO_SPECTRO_REFUSAL_RATE;
  if (!level_is_valid_fft(cfg->base_fft_size))
    return NOCTILIO_SPECTRO_REFUSAL_FFT;
  if (cfg->num_levels < 1u || cfg->num_levels > NOCTILIO_MAX_LEVELS)
    return NOCTILIO_SPECTRO_REFUSAL_LEVELS;
  finest_fft = (uint32_t)cfg->base_fft_size << (cfg->num_levels - 1u);
  if (finest_fft > 8192u)
    return NOCTILIO_SPECTRO_REFUSAL_LEVELS;
  if (cfg->base_hop == 0u ||
      (cfg->base_hop >> (cfg->num_levels - 1u)) == 0u)
    return NOCTILIO_SPECTRO_REFUSAL_HOP;
  if (cfg->window > NOCTILIO_WINDOW_KAISER)
    return NOCTILIO_SPECTRO_REFUSAL_WINDOW;
  if (!isfinite(cfg->db_floor) || !isfinite(cfg->db_ceil) ||
      !(cfg->db_floor < cfg->db_ceil))
    return NOCTILIO_SPECTRO_REFUSAL_DB;
  /* Bin mapping: the finest transform may not resolve below 1 Hz
   * (a window longer than one second). At 48 kHz / 1024 this is
   * 46.875 Hz/bin; an 8192-point transform at 8 kHz is refused. */
  if (finest_fft > cfg->sample_rate)
    return NOCTILIO_SPECTRO_REFUSAL_NYQUIST;
  finest_hop = (uint32_t)cfg->base_hop >> (cfg->num_levels - 1u);
  {
    float dt = (float)finest_hop / (float)cfg->sample_rate;
    if (!isfinite(dt) || dt <= 0.0f || dt > 1.0f)
      return NOCTILIO_SPECTRO_REFUSAL_DT;
    if (cfg->max_tiles == 0u && cfg->max_history_s == 0u)
      return NOCTILIO_SPECTRO_REFUSAL_TILES;
    if (out) {
      out->bin_hz = (float)cfg->sample_rate / (float)finest_fft;
      out->nyquist_hz = (float)cfg->sample_rate * 0.5f;
      out->dt_s = dt;
      out->bins = finest_fft / 2u + 1u;
    }
  }
  return NOCTILIO_SPECTRO_REFUSAL_OK;
}

static bool spectro_cfg_valid(const noctilio_spectro_config_t *cfg) {
  return noc_cfg_refusal(cfg, NULL) == NOCTILIO_SPECTRO_REFUSAL_OK;
}

/* Resolved cache-slot count for a valid config (explicit or derived). */
static uint32_t spectro_resolved_max_tiles(const noctilio_spectro_config_t *cfg) {
  if (cfg->max_tiles != 0u)
    return cfg->max_tiles;
  return derive_max_tiles(cfg);
}

noctilio_err_t noctilio_spectro_footprint(const noctilio_spectro_config_t *cfg,
                                          noctilio_spectro_footprint_t *out) {
  uint32_t max_tiles;
  uint8_t L;

  if (!cfg || !out)
    return NOCTILIO_ERR_PARAM;
  if (!spectro_cfg_valid(cfg))
    return NOCTILIO_ERR_PARAM;
  max_tiles = spectro_resolved_max_tiles(cfg);
  if (max_tiles == 0u)
    return NOCTILIO_ERR_PARAM; /* both knobs zero */

  memset(out, 0, sizeof(*out));
  out->max_tiles_resolved = max_tiles;
  /* Slot bytes from the REAL struct so seqlock/key overhead is counted,
   * not just the 16 KB payload. */
  out->cache_bytes = (uint64_t)max_tiles * sizeof(noctilio_tile_slot_t);

  for (L = 0; L < cfg->num_levels; L++) {
    uint32_t fft = (uint32_t)cfg->base_fft_size << L;
    uint32_t hop = (uint32_t)cfg->base_hop >> L;
    uint32_t bins = fft / 2u + 1u;
    uint32_t ny = (bins + NOCTILIO_TILE_BINS - 1u) / NOCTILIO_TILE_BINS;
    uint32_t m = fft >> 1;
    uint32_t peaks_cap =
        (max_tiles + cfg->num_levels - 1u) / cfg->num_levels;
    if (peaks_cap < 2u)
      peaks_cap = 2u;

    out->staging_bytes += (uint64_t)ny * NOCTILIO_TILE_VALUES;
    out->window_bytes += (uint64_t)fft * sizeof(float);
    out->fftbuf_bytes += (uint64_t)(fft * 2u + 2u) * sizeof(float);
    out->ring_bytes += (uint64_t)(fft + hop) * sizeof(float);
    out->peaks_bytes += (uint64_t)peaks_cap * sizeof(noctilio_peaks_t);
    /* FFT plans: half-plan twiddles (m complex pairs) + split twiddles
     * (m+1 complex pairs) + 64 bytes covering both plan structs with
     * alignment slack (exact struct sizes live in src/dsp/fft.c, which
     * this file must not reach into; the 64-byte cover exceeds the real
     * ~40 bytes). Allocator block overhead on top is out of scope. */
    out->plan_bytes +=
        64u + (uint64_t)m * 2u * sizeof(float) + (uint64_t)(m + 1u) * 2u * sizeof(float);
  }

  out->total_bytes = out->cache_bytes + out->staging_bytes +
                     out->window_bytes + out->fftbuf_bytes +
                     out->ring_bytes + out->peaks_bytes + out->plan_bytes;
  return NOCTILIO_OK;
}

noctilio_err_t noctilio_spectro_init(const noctilio_spectro_config_t *cfg) {
  noctilio_spectro_t *g = &g_noctilio_spectro;

  if (g->inited)
    noctilio_spectro_shutdown();

  /* Same named gate as the public validator; init's historic ERR_PARAM
   * contract is unchanged. */
  if (noc_cfg_refusal(cfg, NULL) != NOCTILIO_SPECTRO_REFUSAL_OK)
    return NOCTILIO_ERR_PARAM;

  memset(g, 0, sizeof(*g));
  g->cfg = *cfg;
  g->num_levels = cfg->num_levels;
  g->cfg.max_tiles =
      (cfg->max_tiles != 0u) ? cfg->max_tiles : derive_max_tiles(cfg);
  if (g->cfg.max_tiles == 0u)
    return NOCTILIO_ERR_PARAM; /* both knobs zero */

  /* SRAM budget gate: fail BEFORE allocating so an over-budget config
   * never silently succeeds and dies on the panel later. */
  if (cfg->sram_budget_bytes != 0u) {
    noctilio_spectro_footprint_t fp;
    /* Validation already passed above; this cannot fail. */
    if (noctilio_spectro_footprint(cfg, &fp) != NOCTILIO_OK)
      return NOCTILIO_ERR_PARAM;
    if (fp.total_bytes > cfg->sram_budget_bytes) {
      memset(g, 0, sizeof(*g)); /* no partial state, not initialised */
      return NOCTILIO_ERR_NOMEM;
    }
  }

  {
    uint8_t L;

    for (L = 0; L < g->num_levels; L++) {
      noctilio_spectro_level_t *lv = &g->levels[L];
      uint32_t fft = (uint32_t)cfg->base_fft_size << L;
      uint32_t hop = (uint32_t)cfg->base_hop >> L;

      lv->fft_size = (uint16_t)fft;
      lv->hop = (uint16_t)hop;
      lv->bins = (uint16_t)(fft / 2u + 1u);
      lv->ny =
          (uint8_t)((lv->bins + NOCTILIO_TILE_BINS - 1u) / NOCTILIO_TILE_BINS);

      lv->rplan = noctilio_rfft_plan_create((uint16_t)fft);
      if (!lv->rplan)
        goto fail;
      lv->half = noctilio_rfft_half_plan(lv->rplan);
      if (!lv->half)
        goto fail;
      lv->window = (float *)calloc(fft, sizeof(float));
      /* 2N+2 floats: [0, N) packed half-transform scratch, [N, 2N+2)
       * the N+2-float packed spectrum (see spectro_internal.h). */
      lv->fftbuf = (float *)calloc(fft * 2u + 2u, sizeof(float));
      lv->ring.data = (float *)calloc(fft + hop, sizeof(float));
      /* Peak envelope history: fair share of the tile-cache bound (at
       * least 2 entries so tile 0 survives its own completion). */
      lv->peaks_cap = (g->cfg.max_tiles + g->num_levels - 1u) / g->num_levels;
      if (lv->peaks_cap < 2u)
        lv->peaks_cap = 2u;
      lv->peaks =
          (noctilio_peaks_t *)calloc(lv->peaks_cap, sizeof(*lv->peaks));
      /* This level's own column staging: ny bands of one 128-column
       * time tile each (see spectro_internal.h for why it must not
       * be shared across levels). */
      lv->staging =
          (uint8_t *)calloc((size_t)lv->ny * NOCTILIO_TILE_VALUES, 1u);
      if (!lv->window || !lv->fftbuf || !lv->ring.data || !lv->staging ||
          !lv->peaks)
        goto fail;

      noc_ring_init(&lv->ring, lv->ring.data, (uint32_t)(fft + hop));
      noctilio_window_generate(cfg->window, lv->window, (uint16_t)fft);
      /* 0 dB reference from the raw taps; shared with refine (D2). */
      lv->ref_mag = noc_stft_ref_mag(lv->window, fft);
    }

    /* Tile cache. */
    g->max_tiles = g->cfg.max_tiles;
    g->slots = (noctilio_tile_slot_t *)calloc(g->max_tiles,
                                              sizeof(noctilio_tile_slot_t));
    if (!g->slots)
      goto fail;
  }

  g->inited = true;
  return NOCTILIO_OK;

fail:
  noctilio_spectro_shutdown();
  return NOCTILIO_ERR_NOMEM;
}

void noctilio_spectro_shutdown(void) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  uint8_t L;

  if (!g->inited)
    return;
  for (L = 0; L < g->num_levels; L++) {
    noctilio_spectro_level_t *lv = &g->levels[L];
    if (lv->rplan)
      noctilio_rfft_plan_destroy(lv->rplan);
    lv->rplan = NULL;
    lv->half = NULL;
    free(lv->window);
    free(lv->fftbuf);
    free(lv->peaks);
    lv->peaks = NULL;
    free(lv->ring.data);
    free(lv->staging);
  }
  free(g->slots);
  memset(g, 0, sizeof(*g));
}

bool noctilio_spectro_is_initialised(void) { return g_noctilio_spectro.inited; }

void noctilio_spectro_reset(void) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  uint8_t L;

  if (!g->inited)
    return;
  for (L = 0; L < g->num_levels; L++) {
    noctilio_spectro_level_t *lv = &g->levels[L];
    noc_ring_init(&lv->ring, lv->ring.data, lv->ring.cap);
    lv->next_col = 0;
    lv->tile_cols = 0;
    /* Peak envelope restarts with the stream: no completed tiles, an
     * empty open tile 0. */
    lv->pk_min = 0.0f;
    lv->pk_max = 0.0f;
    lv->pk_sumsq = 0.0f;
    lv->pk_count = 0u;
    lv->pk_open = 0u;
    lv->peaks_done = 0u;
  }
  noc_cache_invalidate_all();
  g->position = 0;
  g->stat_ns = 0;
}

/* ── Producer: streaming STFT over the pushed frames ──────────────────── */

/* Fold one finite mono sample into the open peak tile. Non-finite input
 * is skipped (never counted): NaN must not poison min/max/RMS, mirroring
 * how the tile encoder floors non-finite magnitudes instead of emitting
 * them. */
static void peaks_accum(noctilio_spectro_level_t *lv, float v) {
  if (!isfinite(v))
    return;
  if (lv->pk_count == 0u) {
    lv->pk_min = v;
    lv->pk_max = v;
  } else {
    if (v < lv->pk_min)
      lv->pk_min = v;
    if (v > lv->pk_max)
      lv->pk_max = v;
  }
  lv->pk_sumsq += v * v;
  lv->pk_count++;
}

/* Publish the open tile's envelope into the peaks ring and open the next
 * tile. A tile with no finite sample at all (all-NaN input) reports
 * digital silence rather than NaN, so the envelope stays a usable number. */
static void peaks_close_tile(noctilio_spectro_level_t *lv) {
  noctilio_peaks_t p;
  if (lv->pk_count == 0u) {
    p.min = 0.0f;
    p.max = 0.0f;
    p.rms = 0.0f;
  } else {
    p.min = lv->pk_min;
    p.max = lv->pk_max;
    p.rms = sqrtf(lv->pk_sumsq / (float)lv->pk_count);
  }
  lv->peaks[lv->peaks_done % lv->peaks_cap] = p;
  lv->peaks_done++;
  lv->pk_open++;
  lv->pk_count = 0u;
  lv->pk_sumsq = 0.0f;
}

/**
 * One STFT pass over absolute frames [pos0, pos0+frames) for one level.
 *
 * The per-level overlap tail (a ring of fft_size + hop mono samples, the
 * maximum a column can be behind the stream head) is appended first, then
 * every column whose full window has arrived is produced. Column windows may
 * straddle push boundaries arbitrarily — the ring makes the tail exact no
 * matter how the caller chunks its audio. Cost: O(frames) tail work plus
 * one FFT per column.
 */
static void run_level_push(noctilio_spectro_t *g, uint8_t L,
                           const noctilio_stereo_f32_t *pcm, uint32_t frames,
                           uint64_t pos0) {
  noctilio_spectro_level_t *lv = &g->levels[L];
  /* Peak tiles share the STFT tile grid: tile t covers absolute frames
   * [t*128*hop, (t+1)*128*hop), so its t0 matches the STFT tile's. */
  uint32_t tile_frames = (uint32_t)lv->hop * NOCTILIO_TILE_FRAMES;
  uint32_t i;

  /* 1. Append this chunk's mono mix (L+R)/2 to the level's overlap tail,
   * and produce columns as each sample lands. Column production is
   * INTERLEAVED with the append on purpose: the ring only retains the
   * last fft_size + hop samples, so a column's window is present in the
   * ring exactly while the samples around it are being fed — deferring
   * production until after a large push would drop the early columns' data.
   * The invariants line up: column c can be produced once
   *   c*hop + fft_size <= P (P = absolute frames fed so far), which puts
   *   c*hop >= P - fft_size - hop + 1 >= P - ring_cap + 1, so the window
   *   [c*hop, c*hop+fft_size) is fully inside the retained tail. */
  for (i = 0; i < frames; i++) {
    uint64_t fed;
    uint64_t abs;
    float mono = 0.5f * (pcm[i].left + pcm[i].right);
    noc_ring_push(&lv->ring, mono);
    fed = pos0 + (uint64_t)i + 1u;

    /* Peak envelope over the same mono stream (audit P2): accumulate,
     * then close the tile exactly when its last frame lands (tile t is
     * complete once absolute frame (t+1)*tile_frames - 1 arrives — no
     * need to wait for the next tile. Chunk-independent: every absolute
     * frame lands in exactly one tile, and contiguity is the push
     * contract, so no boundary is ever missed. */
    abs = pos0 + (uint64_t)i;
    peaks_accum(lv, mono);
    if ((abs + 1u) % (uint64_t)tile_frames == 0u)
      peaks_close_tile(lv);

    while (lv->next_col * (uint64_t)lv->hop + lv->fft_size <= fed) {
      const uint64_t start = lv->next_col * (uint64_t)lv->hop;
      const uint32_t col = lv->tile_cols;

      /* Col 0 of a new time tile: zero the invalid tail rows of the
       * level's last frequency tile (shared helper, same as refine). */
      if (col == 0u)
        noc_zero_tail_rows(lv->staging, lv->ny, lv->bins);

      /* The column kernel: window+pack, half-FFT, split, u8 encode. */
      noc_stft_column(&lv->ring, start, lv->window, lv->fftbuf, lv->rplan,
                      lv->half, lv->fft_size, lv->bins, lv->ref_mag,
                      g->cfg.db_floor, g->cfg.db_ceil, lv->staging, col);

      lv->tile_cols++;
      lv->next_col++;

      /* 2. A time tile is complete at 128 columns: publish one cache
       * tile per frequency-axis tile (128-row blocks of the spectrum). */
      if (lv->tile_cols == NOCTILIO_TILE_FRAMES) {
        const uint32_t tile_x =
            (uint32_t)((lv->next_col - 1u) / NOCTILIO_TILE_FRAMES);
        uint32_t y;

        for (y = 0; y < lv->ny; y++) {
          uint16_t bins_used = lv->bins - (uint16_t)(y * NOCTILIO_TILE_BINS);
          if (bins_used > NOCTILIO_TILE_BINS)
            bins_used = NOCTILIO_TILE_BINS;
          noc_cache_publish(L, tile_x, y, bins_used,
                            lv->staging + y * NOCTILIO_TILE_VALUES);
        }
        lv->tile_cols = 0;
      }
    }
  }
}

noctilio_err_t noctilio_spectro_push(const noctilio_stereo_f32_t *pcm,
                                     uint32_t frames) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  uint64_t t0;
  uint64_t pos0;
  uint8_t L;

  if (!g->inited)
    return NOCTILIO_ERR_STATE;
  if (frames == 0u)
    return NOCTILIO_OK;
  if (!pcm)
    return NOCTILIO_ERR_PARAM;

  t0 = noc_mono_ns();
  pos0 = g->position;
  for (L = 0; L < g->num_levels; L++) {
    run_level_push(g, L, pcm, frames, pos0);
  }
  g->position = pos0 + frames;
  g->stat_ns += noc_mono_ns() - t0;
  return NOCTILIO_OK;
}

uint64_t noctilio_spectro_position_frames(void) {
  return g_noctilio_spectro.position;
}

/* ── Level queries ────────────────────────────────────────────────────── */

noctilio_err_t noctilio_spectro_level_info(uint8_t level,
                                           noctilio_spec_level_t *out) {
  noctilio_spectro_t *g = &g_noctilio_spectro;

  if (!g->inited)
    return NOCTILIO_ERR_STATE;
  if (level >= g->num_levels || !out)
    return NOCTILIO_ERR_PARAM;
  out->fft_size = g->levels[level].fft_size;
  out->hop = g->levels[level].hop;
  out->bins = g->levels[level].bins;
  out->pad = 0;
  return NOCTILIO_OK;
}

uint32_t noctilio_spectro_tiles_x(uint8_t level) {
  noctilio_spectro_t *g = &g_noctilio_spectro;

  if (!g->inited || level >= g->num_levels)
    return 0u;
  return (uint32_t)(g->levels[level].next_col / NOCTILIO_TILE_FRAMES);
}

uint32_t noctilio_spectro_tiles_y(uint8_t level) {
  noctilio_spectro_t *g = &g_noctilio_spectro;

  if (!g->inited || level >= g->num_levels)
    return 0u;
  return g->levels[level].ny;
}

noctilio_err_t noctilio_spectro_peaks(uint8_t level, uint32_t tile_x,
                                       noctilio_peaks_t *out) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  noctilio_spectro_level_t *lv;

  if (!g->inited)
    return NOCTILIO_ERR_STATE;
  if (level >= g->num_levels || !out)
    return NOCTILIO_ERR_PARAM;
  lv = &g->levels[level];
  /* Not yet produced (includes the still-open tile): unknown, never
   * silence — the tile-cache convention. */
  if (tile_x >= lv->peaks_done)
    return NOCTILIO_ERR_NOT_FOUND;
  /* Overwritten in the bounded per-level history: unknown as well. */
  if (tile_x + lv->peaks_cap <= lv->peaks_done)
    return NOCTILIO_ERR_NOT_FOUND;
  *out = lv->peaks[tile_x % lv->peaks_cap];
  return NOCTILIO_OK;
}

/* ── Viewport → pyramid tier selection ────────────────────────────────── */

uint8_t noctilio_spectro_pick_level(float pixels_w, float pixels_h,
                                    float span_s, float fmax_hz) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  uint8_t L;

  if (!g->inited)
    return 0u;

  /* Degenerate requests cannot be served by any tier: report the finest
   * tier (the "needs refine" signal) rather than picking something that
   * would magnify interpolated data. */
  if (pixels_w <= 0.0f || pixels_h <= 0.0f || span_s <= 0.0f ||
      fmax_hz <= 0.0f) {
    return g->num_levels - 1u;
  }

  for (L = 0; L < g->num_levels; L++) {
    /* Values available across the viewport at level L:
     *   columns : span_s * sample_rate / hop(L)
     *   bins    : fmax_hz * fft_size(L) / sample_rate
     * The coarsest level with >= 1 value per pixel in BOTH axes wins. */
    float cols = span_s * (float)g->cfg.sample_rate / (float)g->levels[L].hop;
    float bins_f =
        fmax_hz * (float)g->levels[L].fft_size / (float)g->cfg.sample_rate;
    if (cols / pixels_w >= 1.0f && bins_f / pixels_h >= 1.0f)
      return L;
  }
  /* The request needs more detail than the pyramid holds: finest tier,
   * the caller should go through noctilio_spectro_refine(). */
  return g->num_levels - 1u;
}

/* ── Stats ────────────────────────────────────────────────────────────── */

noctilio_err_t noctilio_spectro_get_stats(noctilio_spectro_stats_t *out) {
  noctilio_spectro_t *g = &g_noctilio_spectro;

  if (!g->inited)
    return NOCTILIO_ERR_STATE;
  if (!out)
    return NOCTILIO_ERR_PARAM;
  out->tiles_produced = g->tiles_produced;
  out->tiles_evicted = g->tiles_evicted;
  out->cache_capacity = g->max_tiles;
  out->cache_used =
      (g->tiles_produced < g->max_tiles) ? g->tiles_produced : g->max_tiles;
  out->frames_consumed = g->position;
  out->samples_clock_ns = g->stat_ns;
  if (g->position > 0u && g->cfg.sample_rate > 0u) {
    /* realtime_load = time spent per second of audio; below 1.0 means
     * the producer keeps up with real time. */
    out->realtime_load = (double)g->stat_ns * (double)g->cfg.sample_rate /
                         ((double)g->position * 1.0e9);
  } else {
    out->realtime_load = 0.0;
  }
  return NOCTILIO_OK;
}

/* ── Named config / band-map validation ─────────────────────────────── */

noctilio_err_t noctilio_spectro_validate_config(
    const noctilio_spectro_config_t *cfg,
    noctilio_spectro_diagnostics_t *out) {
  noctilio_spectro_refusal_t r;

  if (!out)
    return NOCTILIO_ERR_PARAM;
  r = noc_cfg_refusal(cfg, out);
  if (out)
    out->refusal = r;
  return (r == NOCTILIO_SPECTRO_REFUSAL_OK) ? NOCTILIO_OK
                                            : NOCTILIO_ERR_PARAM;
}

noctilio_err_t noctilio_spectro_validate_band_map(
    const noctilio_spectro_config_t *cfg,
    uint8_t level, uint32_t band_count, float fmax_hz,
    noctilio_spectro_diagnostics_t *out) {
  noctilio_spectro_refusal_t r;
  uint32_t fft;

  if (!out)
    return NOCTILIO_ERR_PARAM;
  r = noc_cfg_refusal(cfg, out);
  out->refusal = r;
  if (r != NOCTILIO_SPECTRO_REFUSAL_OK)
    return NOCTILIO_ERR_PARAM;
  if (level >= cfg->num_levels) {
    r = NOCTILIO_SPECTRO_REFUSAL_LEVELS;
  } else if (!isfinite(fmax_hz) || fmax_hz <= 0.0f ||
             fmax_hz > (float)cfg->sample_rate * 0.5f) {
    r = NOCTILIO_SPECTRO_REFUSAL_NYQUIST;
  } else {
    fft = (uint32_t)cfg->base_fft_size << level;
    if (band_count == 0u || band_count > fft / 2u + 1u) {
      r = NOCTILIO_SPECTRO_REFUSAL_BANDS;
    } else {
      if (out) {
        out->level = level;
        out->bins = fft / 2u + 1u;
        out->bin_hz = (float)cfg->sample_rate / (float)fft;
        out->dt_s = (float)((uint32_t)cfg->base_hop >> level) /
                    (float)cfg->sample_rate;
      }
      return NOCTILIO_OK;
    }
  }
  if (out)
    out->refusal = r;
  return NOCTILIO_ERR_PARAM;
}

const char *noctilio_spectro_refusal_name(noctilio_spectro_refusal_t r) {
  switch (r) {
  case NOCTILIO_SPECTRO_REFUSAL_OK:      return "ok";
  case NOCTILIO_SPECTRO_REFUSAL_NULL:    return "null";
  case NOCTILIO_SPECTRO_REFUSAL_RATE:    return "rate";
  case NOCTILIO_SPECTRO_REFUSAL_FFT:     return "fft";
  case NOCTILIO_SPECTRO_REFUSAL_LEVELS:  return "levels";
  case NOCTILIO_SPECTRO_REFUSAL_HOP:     return "hop";
  case NOCTILIO_SPECTRO_REFUSAL_WINDOW:  return "window";
  case NOCTILIO_SPECTRO_REFUSAL_DB:      return "db";
  case NOCTILIO_SPECTRO_REFUSAL_NYQUIST: return "nyquist";
  case NOCTILIO_SPECTRO_REFUSAL_DT:      return "dt";
  case NOCTILIO_SPECTRO_REFUSAL_BANDS:   return "bands";
  case NOCTILIO_SPECTRO_REFUSAL_TILES:   return "tiles";
  default:                               return "unknown";
  }
}

/* ── Engine-owned colour mapping (u8 in, RGBA8 out) ──────────────────── */

typedef struct { float t, r, g, b; } noc_colour_stop_t;

/* The exact float stops from the app's old Swift Colormap. They live here
 * now: a host must never restate a colour stop or a dB LUT. */
static const noc_colour_stop_t k_viridis[] = {
  {0.00f, 0.086f, 0.086f, 0.145f}, {0.18f, 0.106f, 0.231f, 0.412f},
  {0.42f, 0.153f, 0.478f, 0.502f}, {0.66f, 0.416f, 0.722f, 0.415f},
  {0.86f, 0.857f, 0.843f, 0.302f}, {1.00f, 0.988f, 0.962f, 0.878f},
};
static const noc_colour_stop_t k_inferno[] = {
  {0.00f, 0.001f, 0.000f, 0.014f}, {0.14f, 0.106f, 0.043f, 0.216f},
  {0.32f, 0.310f, 0.070f, 0.325f}, {0.50f, 0.510f, 0.140f, 0.290f},
  {0.68f, 0.722f, 0.212f, 0.180f}, {0.85f, 0.886f, 0.353f, 0.106f},
  {1.00f, 0.988f, 0.996f, 0.647f},
};

static bool noc_ramp_stops(noctilio_spectro_ramp_t ramp,
                           const noc_colour_stop_t **stops, uint32_t *n) {
  switch (ramp) {
  case NOCTILIO_SPECTRO_RAMP_VIRIDIS:
    *stops = k_viridis;
    *n = (uint32_t)(sizeof(k_viridis) / sizeof(k_viridis[0]));
    return true;
  case NOCTILIO_SPECTRO_RAMP_INFERNO:
    *stops = k_inferno;
    *n = (uint32_t)(sizeof(k_inferno) / sizeof(k_inferno[0]));
    return true;
  default:
    return false;
  }
}

/* Swift UInt8(x.rounded()): nearest, ties away from zero, then saturate
 * so an out-of-gamut stop can never wrap a channel byte. */
static uint8_t noc_rgba_byte(float x) {
  float r = floorf(x + 0.5f);
  if (r <= 0.0f)
    return 0u;
  if (r >= 255.0f)
    return 255u;
  return (uint8_t)r;
}

noctilio_err_t noctilio_spectro_rgba_lut(noctilio_spectro_ramp_t ramp,
                                         uint8_t *out_rgba) {
  const noc_colour_stop_t *stops;
  uint32_t n, i, j;

  if (!out_rgba || !noc_ramp_stops(ramp, &stops, &n))
    return NOCTILIO_ERR_PARAM;
  for (i = 0; i < NOCTILIO_SPECTRO_LUT_SIZE; i++) {
    float t = (float)i / 255.0f;
    noc_colour_stop_t lo = stops[0];
    noc_colour_stop_t hi = stops[n - 1u];
    float span, f;
    for (j = 0; j < n; j++) {
      if (stops[j].t <= t)
        lo = stops[j];
      if (stops[j].t >= t) {
        hi = stops[j];
        break;
      }
    }
    span = (hi.t - lo.t) > 1.0e-6f ? (hi.t - lo.t) : 1.0e-6f;
    f = (t - lo.t) / span;
    if (f < 0.0f)
      f = 0.0f;
    if (f > 1.0f)
      f = 1.0f;
    /* Swift did (channel * 255).rounded(): scale BEFORE rounding. */
    out_rgba[i * 4u] = noc_rgba_byte((lo.r + (hi.r - lo.r) * f) * 255.0f);
    out_rgba[i * 4u + 1u] =
        noc_rgba_byte((lo.g + (hi.g - lo.g) * f) * 255.0f);
    out_rgba[i * 4u + 2u] =
        noc_rgba_byte((lo.b + (hi.b - lo.b) * f) * 255.0f);
    out_rgba[i * 4u + 3u] = 255u;
  }
  return NOCTILIO_OK;
}

noctilio_err_t noctilio_spectro_tile_rgba(const uint8_t *values,
                                          uint8_t *out_rgba,
                                          uint32_t count,
                                          noctilio_spectro_ramp_t ramp) {
  uint8_t lut[NOCTILIO_SPECTRO_LUT_SIZE * 4u];
  noctilio_err_t err = noctilio_spectro_rgba_lut(ramp, lut);
  uint32_t i;

  if (err != NOCTILIO_OK)
    return err;
  if (!values || !out_rgba)
    return NOCTILIO_ERR_PARAM;
  for (i = 0; i < count; i++) {
    /* u8 values are 0..255, so they index the 256-entry LUT directly. */
    memcpy(out_rgba + (size_t)i * 4u,
           lut + (size_t)values[i] * 4u, 4u);
  }
  return NOCTILIO_OK;
}

const char *noctilio_spectro_ramp_name(noctilio_spectro_ramp_t ramp) {
  switch (ramp) {
  case NOCTILIO_SPECTRO_RAMP_VIRIDIS: return "viridis";
  case NOCTILIO_SPECTRO_RAMP_INFERNO: return "inferno";
  default: return "unknown";
  }
}

const char *noctilio_spectro_window_name(void) {
  noctilio_spectro_t *g = &g_noctilio_spectro;

  if (!g->inited)
    return "not-initialised";
  switch (g->cfg.window) {
  case NOCTILIO_WINDOW_RECTANGULAR:
    return "rectangular";
  case NOCTILIO_WINDOW_HANN:
    return "hann";
  case NOCTILIO_WINDOW_HAMMING:
    return "hamming";
  case NOCTILIO_WINDOW_BLACKMAN:
    return "blackman";
  case NOCTILIO_WINDOW_BLACKMAN_HARRIS:
    return "blackman-harris";
  case NOCTILIO_WINDOW_KAISER:
    return "kaiser";
  default:
    return "unknown";
  }
}

/* ── PCM source + refine (implemented in spectro_refine.c) ────────────── */

void noctilio_spectro_set_pcm_source(noctilio_pcm_source_fn fn, void *user) {
  noc_refine_set_source(fn, user);
}

noctilio_err_t noctilio_spectro_refine(uint64_t t0_frame, uint64_t t1_frame,
                                       uint16_t fft_size, uint16_t hop,
                                       noctilio_tile_sink_fn sink, void *user) {
  return noc_refine_run(t0_frame, t1_frame, fft_size, hop, sink, user);
}
