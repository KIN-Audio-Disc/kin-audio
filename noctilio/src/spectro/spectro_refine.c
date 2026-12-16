/**
 * @file spectro_refine.c
 * @brief Noctilio spectral tile engine — on-demand re-FFT (native zoom).
 *
 * noctilio_spectro_refine() re-analyses an arbitrary time range at an
 * arbitrary resolution when the user zooms past the pyramid's finest tier.
 * PCM is pulled through the host-supplied noctilio_pcm_source_fn — on
 * desktop that reads the decoded-in-RAM history, on device it seeks and
 * decodes from the file — so the engine never owns PCM.
 *
 * The implementation streams: it keeps a mono ring of the last
 * (fft_size + hop) frames (the same tail discipline as the push path), asks
 * the source for frames only as the analysis window advances, and emits one
 * 128-column tile per frequency-axis tile in time order. Tiles streamed here
 * go to the sink only — they never enter the pyramid cache.
 *
 * Allocations are per refine() CALL (one plan, a few scratch blocks), never
 * per tile. The call blocks on the calling thread by contract; the caller is
 * expected to invoke it off the render thread (or chunk the range).
 *
 * The dB reference, the quantiser, and the tail-row zeroing are the
 * shared column kernel in spectro_column.c (audit D2) — the same code the
 * pyramid push path calls, so refine tiles and pyramid tiles at the same
 * fft/hop are byte-identical by construction, not by comment.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "spectro/spectro_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define NOCTILIO_SPECTRO_FETCH_CHUNK 8192u /* frames per source request */

void noc_refine_set_source(noctilio_pcm_source_fn fn, void *user) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  g->pcm_source = fn;
  g->pcm_user = user;
}

/**
 * Pull mono frames from the source into @p ring until the ring covers
 * absolute frame @p target_end (or the source is exhausted). The ring
 * capacity fft_size + hop guarantees the newest analysis window always fits
 * (identical bound to the push path). Returns false when the source returned
 * 0 before the target was reached.
 */
static bool refine_feed(noctilio_pcm_source_fn fn, void *user, noc_ring_t *r,
                        noctilio_stereo_f32_t *scratch, uint64_t target_end) {
  while (r->base + r->count < target_end) {
    uint64_t start = r->base + r->count;
    uint32_t n = (uint32_t)(target_end - start);
    uint32_t got = 0;

    if (n > NOCTILIO_SPECTRO_FETCH_CHUNK)
      n = NOCTILIO_SPECTRO_FETCH_CHUNK;
    /* When the ring is full, noc_ring_push drops the oldest sample, and
     * the oldest is by construction below the current column start (the
     * column only needs [col, col+fft)), so dropping it is safe. */

    while (got < n) {
      uint32_t k = fn(user, start + got, n - got, scratch + got);
      if (k == 0u)
        break;
      got += k;
    }
    if (got == 0u)
      return false;

    {
      uint32_t i;
      for (i = 0; i < got; i++) {
        noc_ring_push(r, 0.5f * (scratch[i].left + scratch[i].right));
      }
    }
    if (got < n)
      return false; /* partial: source exhausted mid-chunk */
  }
  return true;
}

noctilio_err_t noc_refine_run(uint64_t t0_frame, uint64_t t1_frame,
                              uint16_t fft_size, uint16_t hop,
                              noctilio_tile_sink_fn sink, void *user) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  noctilio_rfft_plan_t *rplan = NULL;
  noctilio_fft_plan_t *half = NULL;
  float *window = NULL;
  float *fftbuf = NULL;
  noctilio_stereo_f32_t *scratch = NULL;
  float *ring_data = NULL;
  uint8_t *tilebufs = NULL;
  noc_ring_t ring;
  uint32_t bins;
  uint32_t ny;
  uint32_t cap;
  uint64_t col;
  uint32_t col_in_tile = 0;
  uint32_t tile_idx = 0;
  bool have_data = false;
  float ref_mag = 0.0f;
  noctilio_err_t rc;

  /* ── Validation ───────────────────────────────────────────────────── */
  if (!g->inited)
    return NOCTILIO_ERR_STATE;
  if (!sink)
    return NOCTILIO_ERR_PARAM;
  if (!g->pcm_source) {
    /* Refinement without PCM would produce silence by construction:
     * refuse loudly instead. */
    return NOCTILIO_ERR_PARAM;
  }
  if (t0_frame >= t1_frame)
    return NOCTILIO_ERR_PARAM;
  if (fft_size < 32u || fft_size > 8192u ||
      (fft_size & (fft_size - 1u)) != 0u) {
    return NOCTILIO_ERR_PARAM;
  }
  if (hop == 0u)
    return NOCTILIO_ERR_PARAM;

  bins = fft_size / 2u + 1u;
  ny = (bins + NOCTILIO_TILE_BINS - 1u) / NOCTILIO_TILE_BINS;
  cap = (uint32_t)fft_size + (uint32_t)hop;

  /* ── Per-call scratch (never per tile) ────────────────────────────── */
  rplan = noctilio_rfft_plan_create(fft_size);
  if (!rplan)
    return NOCTILIO_ERR_NOMEM;
  half = noctilio_rfft_half_plan(rplan);
  if (!half) {
    noctilio_rfft_plan_destroy(rplan);
    return NOCTILIO_ERR_NOMEM;
  }
  window = (float *)malloc((size_t)fft_size * sizeof(float));
  /* 2N+2 floats: [0, N) packed half-transform scratch, [N, 2N+2) the
   * N+2-float packed spectrum — same layout as the push path. */
  fftbuf = (float *)malloc(((size_t)fft_size * 2u + 2u) * sizeof(float));
  scratch = (noctilio_stereo_f32_t *)malloc(NOCTILIO_SPECTRO_FETCH_CHUNK *
                                            sizeof(noctilio_stereo_f32_t));
  ring_data = (float *)malloc((size_t)cap * sizeof(float));
  tilebufs = (uint8_t *)calloc((size_t)ny * NOCTILIO_TILE_VALUES, 1u);
  if (!window || !fftbuf || !scratch || !ring_data || !tilebufs) {
    rc = NOCTILIO_ERR_NOMEM;
    goto out;
  }

  {
    noc_ring_init(&ring, ring_data, cap);

    /* Raw window taps + post-FFT reference: the SAME convention as the
     * push path (shared kernel, audit D2). The old pre-divided window
     * is gone — it was the +-1 LSB divergence. */
    noctilio_window_generate(g->cfg.window, window, fft_size);
    ref_mag = noc_stft_ref_mag(window, fft_size);
  }

  /* ── Stream the requested range ───────────────────────────────────── */
  col = t0_frame;
  while (col + (uint64_t)fft_size <= t1_frame) {
    /* Col 0 of a new time tile: zero the invalid tail rows of the last
     * frequency tile — same helper, same placement as the push path.
     * (tilebufs start zeroed from calloc, so the first tile is free.) */
    if (col_in_tile == 0u)
      noc_zero_tail_rows(tilebufs, ny, (uint16_t)bins);

    /* Ensure the ring holds the column's full window. */
    if (ring.base + ring.count < col + (uint64_t)fft_size) {
      if (!refine_feed(g->pcm_source, g->pcm_user, &ring, scratch,
                       col + (uint64_t)fft_size)) {
        if (!have_data) {
          /* The source had no PCM for the very first window. */
          rc = NOCTILIO_ERR_IO;
          goto out;
        }
        break; /* source shorter than the requested range */
      }
    }
    have_data = true;

    /* The column kernel: window+pack, half-FFT, split, u8 encode.
     * Shared with the push path, so refine and pyramid bytes agree by
     * construction. */
    noc_stft_column(&ring, col, window, fftbuf, rplan, half,
                    (uint16_t)fft_size, (uint16_t)bins, ref_mag,
                    g->cfg.db_floor, g->cfg.db_ceil, tilebufs, col_in_tile);

    col_in_tile++;
    col += (uint64_t)hop;

    /* A 128-column time tile is complete: emit it, tiles in time order. */
    if (col_in_tile == NOCTILIO_TILE_FRAMES) {
      uint32_t y;

      for (y = 0; y < ny; y++) {
        noctilio_tile_view_t meta;
        uint16_t bins_used = bins - (uint16_t)(y * NOCTILIO_TILE_BINS);
        uint32_t start_offset = (uint32_t)tile_idx * NOCTILIO_TILE_FRAMES * hop;

        if (bins_used > NOCTILIO_TILE_BINS)
          bins_used = NOCTILIO_TILE_BINS;
        meta.level = NOCTILIO_SPECTRO_INVALID_LEVEL; /* not a pyramid tier */
        meta.reserved = 0;
        meta.bins_used = bins_used;
        meta.tile_x = tile_idx;
        meta.tile_y = y;
        meta.t0_frame = t0_frame + start_offset;
        meta.hop = hop;
        meta.generation = 0; /* refine tiles are streamed, not cached */
        meta.values = tilebufs + y * NOCTILIO_TILE_VALUES;

        if (!sink(user, meta.values, &meta)) {
          rc = NOCTILIO_OK; /* sink requested abort: normal stop */
          goto out;
        }
      }
      col_in_tile = 0;
      tile_idx++;
    }
  }

  rc = NOCTILIO_OK;

out:
  if (rplan)
    noctilio_rfft_plan_destroy(rplan);
  free(window);
  free(fftbuf);
  free(scratch);
  free(ring_data);
  free(tilebufs);
  return rc;
}
