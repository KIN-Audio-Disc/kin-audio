/**
 * @file spectro_cache.c
 * @brief Noctilio spectral tile engine — bounded tile cache.
 *
 * The cache is a fixed ring of noctilio_tile_slot_t entries, allocated once
 * at engine init. Tiles are:
 *
 *   - APPEND-ONLY and IMMUTABLE once published (the only later modification
 *     of a slot is the producer OVERWRITING it in ring order, and consumers
 *     never see that happen mid-copy — see the seqlock below),
 *   - assigned to slots in publication order, so eviction is OLDEST-FIRST:
 *     publishing tile #n writes slot n % max_tiles, evicting tile #n-max_tiles,
 *   - versioned per slot by a monotonically increasing generation counter
 *     (seq/2).
 *
 * ── Seqlock (no torn reads, no locks on either side) ────────────────────
 *
 *   Producer (single thread, publish):
 *       1. slot->seq = seq + 1          (ODD: slot invalidated)
 *       2. memcpy values into the slot;
 *          write the key (level/tile_x/tile_y/bins_used),
 *       3. slot->seq = seq + 2          (EVEN: coherent tile published).
 *
 *   Consumer (any thread, noc_cache_copy):
 *       loop, bounded:
 *         for each slot:
 *           s1 = slot->seq            (acquire-ish read)
 *           if s1 odd -> skip         (being overwritten right now)
 *           read key; if it matches the request:
 *             memcpy values;
 *             s2 = slot->seq
 *             if s1 == s2 -> coherent copy, return OK
 *         return NOT_FOUND
 *
 *   A slot's payload only changes while its seq is ODD, so any reader that
 *   sees an even seq has a stable slot; a reader that overlaps an overwrite
 *   sees either the odd phase (skipped) or a seq mismatch between its two
 *   reads and retries. Equal even seq values therefore prove the payload
 *   bytes the consumer copied were written by a single publication. The seq
 *   field is volatile for the classic seqlock reason (stop the compiler from
 *   hoisting payload loads above the seq load); the payload itself is
 *   read/written with plain accesses, exactly as in the Linux kernel
 *   seqlock, and the 32-bit aligned seq load/store is atomic on every target
 *   (Cortex-M, x86, ARM64). The retry loop is bounded, so a consumer can
 *   never spin forever: under sustained contention it gives up and reports
 *   NOT_FOUND ("unknown"), which the consumer contract already requires
 *   callers to tolerate.
 *
 *   Generation: seq/2 is the per-slot generation counter (1 after the first
 *   publication, incremented per reuse), exposed in noctilio_tile_view_t.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "spectro/spectro_internal.h"

#include <string.h>

#define NOCTILIO_SPECTRO_COPY_RETRIES 8u /* seqlock retry bound */

/* Whether a slot holds a published tile (odd seq = mid-overwrite). */
static bool slot_valid(const noctilio_tile_slot_t *s) {
  uint32_t seq = atomic_load_explicit(&s->seq, memory_order_acquire);
  return (seq & 1u) == 0u && seq != 0u;
}

void noc_cache_publish(uint8_t level, uint32_t tile_x, uint32_t tile_y,
                       uint16_t bins_used, const uint8_t *src) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  noctilio_tile_slot_t *s = &g->slots[g->slot_next];
  uint32_t n;

  /* Oldest-first eviction: the ring head is about to overwrite the oldest
   * published tile once the ring has wrapped at least once. */
  if (g->tiles_produced >= g->max_tiles) {
    g->tiles_evicted++;
  }

  /* Publish via the classic two-phase seqlock (same discipline as the
   * Linux kernel seqlock):
   *   1. seq -> ODD   : the slot is invalidated. A RELEASE fence after it
   *      keeps the payload stores below from being observed before the odd
   *      bump, so a consumer that reads the OLD even seq can only be
   *      reading the old, still-coherent payload.
   *   2. payload      : values copy + key, written only while seq is odd.
   *   3. seq -> EVEN  : RELEASE store; the payload is coherently published
   *      with the seq bump.
   * The atomics give the acquire/release pairing needed on weakly-ordered
   * multi-core hosts (ARM64); on the single-core Cortex-M55 target the
   * 32-bit aligned access is atomic by construction. */
  n = atomic_load_explicit(&s->seq, memory_order_relaxed);
  atomic_store_explicit(&s->seq, n + 1u, memory_order_relaxed);
  atomic_thread_fence(memory_order_release);
  memcpy(s->values, src, NOCTILIO_TILE_VALUES);
  s->level = level;
  s->tile_x = tile_x;
  s->tile_y = tile_y;
  s->bins_used = bins_used;
  atomic_store_explicit(&s->seq, n + 2u, memory_order_release);

  g->tiles_produced++;
  g->slot_next = (g->slot_next + 1u) % g->max_tiles;
}

noctilio_err_t noc_cache_copy(uint8_t level, uint32_t tile_x, uint32_t tile_y,
                              uint8_t *out_values,
                              noctilio_tile_view_t *out_meta) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  uint32_t attempt;

  if (!g->inited)
    return NOCTILIO_ERR_STATE;
  if (!out_values || !out_meta)
    return NOCTILIO_ERR_PARAM;

  for (attempt = 0; attempt < NOCTILIO_SPECTRO_COPY_RETRIES; attempt++) {
    uint32_t i;
    bool raced = false;

    for (i = 0; i < g->max_tiles; i++) {
      const noctilio_tile_slot_t *s = &g->slots[i];
      uint32_t s1 = atomic_load_explicit(&s->seq, memory_order_acquire);

      /* Empty slot or mid-overwrite: nothing coherent to read here. */
      if (s1 == 0u || (s1 & 1u) != 0u)
        continue;

      /* Read the key; the acquire load above plus the second acquire
       * load after the copy bound the payload reads so a torn or
       * racing read is caught by the seq re-check. */
      if (s->level != level || s->tile_x != tile_x || s->tile_y != tile_y) {
        if (atomic_load_explicit(&s->seq, memory_order_acquire) != s1) {
          raced = true; /* slot changed under us */
          break;
        }
        continue; /* coherent non-match */
      }

      memcpy(out_values, s->values, NOCTILIO_TILE_VALUES);

      {
        uint32_t s2 = atomic_load_explicit(&s->seq, memory_order_acquire);
        if (s1 == s2) {
          /* Coherent copy: the payload we copied was written by a
           * single publication between seq values s1 and s1+2. */
          uint8_t *vals = out_values;
          out_meta->level = s->level;
          out_meta->reserved = 0;
          out_meta->bins_used = s->bins_used;
          out_meta->tile_x = s->tile_x;
          out_meta->tile_y = s->tile_y;
          out_meta->hop = g->levels[s->level].hop;
          out_meta->t0_frame = (uint64_t)s->tile_x * NOCTILIO_TILE_FRAMES *
                               (uint64_t)g->levels[s->level].hop;
          out_meta->generation = s2 >> 1u;
          out_meta->values = vals;
          return NOCTILIO_OK;
        }
        /* Copy overlapped an overwrite: retry the whole scan. */
        raced = true;
        break;
      }
    }
    /* A full scan with no racing slot: the tile is evicted or not yet
     * produced. */
    if (!raced)
      return NOCTILIO_ERR_NOT_FOUND;
  }
  /* Bounded retries exhausted under sustained contention: report the tile
   * as unknown rather than ever returning a torn copy. */
  return NOCTILIO_ERR_NOT_FOUND;
}

noctilio_err_t noctilio_spectro_copy_tile(uint8_t level, uint32_t tile_x,
                                          uint32_t tile_y, uint8_t *out_values,
                                          noctilio_tile_view_t *out_meta) {
  return noc_cache_copy(level, tile_x, tile_y, out_values, out_meta);
}

void noc_cache_invalidate_all(void) {
  noctilio_spectro_t *g = &g_noctilio_spectro;
  uint32_t i;

  if (!g->inited || !g->slots)
    return;
  for (i = 0; i < g->max_tiles; i++) {
    noctilio_tile_slot_t *s = &g->slots[i];
    if (slot_valid(s)) {
      uint32_t n = atomic_load_explicit(&s->seq, memory_order_relaxed);
      /* Invalidate with the same two-phase discipline: odd, payload,
       * even. Consumers that held the old even seq across the rewrite
       * see the new even seq and retry (the 0xFF level never matches). */
      atomic_store_explicit(&s->seq, n + 1u, memory_order_relaxed);
      atomic_thread_fence(memory_order_release);
      s->level = NOCTILIO_SPECTRO_INVALID_LEVEL;
      s->tile_x = 0;
      s->tile_y = 0;
      atomic_store_explicit(&s->seq, n + 2u, memory_order_release);
    }
  }
  g->slot_next = 0;
  g->tiles_produced = 0;
  g->tiles_evicted = 0;
}
