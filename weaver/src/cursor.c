/* cursor.c — playback order, the cursor, repeat modes and the shuffle.
 *
 * The shuffle is a Fisher-Yates permutation of the loaded indices, driven by a
 * 32-bit LCG seeded by the caller. Both are pure integer arithmetic with
 * fixed masks, so the same seed and the same set yield the same order on the
 * host, on a Cortex-M and in the website emulator — which is what
 * docs/FORMAT.md §4 promises when a saved queue is reloaded.
 *
 * There is no `rand`, no clock and no entropy source: a seed is the caller's
 * business (leafOS persists it, the host tests fix it).
 */
#include "weaver/weaver.h"

/* Numerical Recipes' 32-bit LCG. Chosen for being three constants and an
 * adder: every step is one multiply-add on a 32-bit register file, and the
 * sequence is part of the format contract, not an implementation detail — a
 * different LCG would play a saved queue in a different order. */
static uint32_t lcg_next(uint32_t *s) {
  *s = (*s * 1664525u) + 1013904223u;
  return *s;
}

/* Lemire's multiply-shift: maps `r` onto [0, n) with one 64-bit multiply and
 * no division, no modulo bias worth naming and the same answer everywhere.
 * (A `% n` here would divide on a Cortex-M0 and still be biased.) */
static uint32_t below(uint32_t r, uint32_t n) {
  return (uint32_t)(((uint64_t)r * (uint64_t)n) >> 32);
}

static int same_entry(const weaver_entry_t *a, const weaver_entry_t *b) {
  return a->release_id == b->release_id && a->track_no == b->track_no;
}

/* order[0..count) := the playback permutation.
 *
 * Shuffle OFF is the identity, which is why toggling shuffle off returns the
 * load order without storing a second copy of it. Shuffle ON is derived from
 * (seed, count) alone — not from the current order — so re-enabling it, or
 * reloading a saved queue, reproduces the same permutation. */
static void reorder(weaver_queue_t *q) {
  uint16_t i;
  uint32_t s = q->seed;
  for (i = 0; i < q->count; i++) {
    q->order[i] = (uint8_t)i;
  }
  if ((q->flags & WEAVER_FLAG_SHUFFLE) == 0) {
    return;
  }
  /* Every seed selects exactly one permutation of exactly the loaded set:
   * nothing is lost and nothing is duplicated. */
  for (i = q->count; i > 1; i--) {
    uint32_t j = below(lcg_next(&s), (uint32_t)i);
    uint8_t t = q->order[i - 1];
    q->order[i - 1] = q->order[j];
    q->order[j] = t;
  }
}

void weaver__settle(weaver_queue_t *q, int had_current,
                    const weaver_entry_t *keep) {
  uint16_t i;
  if (q == 0) {
    return;
  }
  reorder(q);
  if (q->count == 0) {
    q->cursor = 0;
    return;
  }
  if (had_current && keep != 0) {
    for (i = 0; i < q->count; i++) {
      if (same_entry(&q->items[q->order[i]], keep)) {
        q->cursor = i;
        return;
      }
    }
    /* The entry the cursor was on is gone (removed, or overwritten by a
     * load): stay at the same position and let the clamp below keep it
     * legal — the successor takes its place. */
  }
  if (q->cursor >= q->count) {
    q->cursor = (uint16_t)(q->count - 1u);
  }
}

/* ---- cursor ---- */

int weaver_current(const weaver_queue_t *q, weaver_entry_t *out) {
  if (q == 0 || out == 0) {
    return WEAVER_ERR_ARG;
  }
  if (q->count == 0) {
    return WEAVER_ERR_EMPTY;
  }
  return weaver_play_at(q, q->cursor, out);
}

int weaver_seek(weaver_queue_t *q, uint16_t index) {
  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (index >= q->count) {
    return WEAVER_ERR_RANGE;
  }
  q->cursor = index;
  return WEAVER_OK;
}

int weaver_next(weaver_queue_t *q, weaver_entry_t *out) {
  if (q == 0 || out == 0) {
    return WEAVER_ERR_ARG;
  }
  if (q->count == 0) {
    return WEAVER_ERR_EMPTY;
  }
  if (q->repeat == WEAVER_REPEAT_ONE) {
    return weaver_play_at(q, q->cursor, out); /* same entry, deliberately */
  }
  if ((uint16_t)(q->cursor + 1u) < q->count) {
    q->cursor = (uint16_t)(q->cursor + 1u);
    return weaver_play_at(q, q->cursor, out);
  }
  if (q->repeat == WEAVER_REPEAT_ALL) {
    q->cursor = 0;
    return weaver_play_at(q, q->cursor, out);
  }
  return WEAVER_END; /* repeat OFF: the cursor stays, `out` is untouched */
}

int weaver_prev(weaver_queue_t *q, weaver_entry_t *out) {
  if (q == 0 || out == 0) {
    return WEAVER_ERR_ARG;
  }
  if (q->count == 0) {
    return WEAVER_ERR_EMPTY;
  }
  if (q->repeat == WEAVER_REPEAT_ONE) {
    return weaver_play_at(q, q->cursor, out);
  }
  if (q->cursor > 0) {
    q->cursor = (uint16_t)(q->cursor - 1u);
    return weaver_play_at(q, q->cursor, out);
  }
  if (q->repeat == WEAVER_REPEAT_ALL) {
    q->cursor = (uint16_t)(q->count - 1u);
    return weaver_play_at(q, q->cursor, out);
  }
  return WEAVER_END;
}

/* ---- modes ---- */

uint8_t weaver_repeat(const weaver_queue_t *q) {
  if (q == 0) {
    return WEAVER_REPEAT_OFF;
  }
  return q->repeat;
}

int weaver_set_repeat(weaver_queue_t *q, uint8_t mode) {
  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (mode != WEAVER_REPEAT_OFF && mode != WEAVER_REPEAT_ALL &&
      mode != WEAVER_REPEAT_ONE) {
    return WEAVER_ERR_ARG;
  }
  q->repeat = mode;
  return WEAVER_OK;
}

int weaver_shuffle(const weaver_queue_t *q) {
  if (q == 0) {
    return 0;
  }
  return (q->flags & WEAVER_FLAG_SHUFFLE) != 0;
}

int weaver_set_shuffle(weaver_queue_t *q, int on) {
  weaver_entry_t keep;
  int had;
  keep.release_id = 0u;
  keep.track_no = 0u;
  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (q->count != 0) {
    had = weaver_current(q, &keep) == WEAVER_OK;
  } else {
    had = 0;
  }
  if (on) {
    q->flags = (uint8_t)(q->flags | WEAVER_FLAG_SHUFFLE);
  } else {
    q->flags = (uint8_t)(q->flags & (uint8_t)~WEAVER_FLAG_SHUFFLE);
  }
  /* Rebuilding from the seed is idempotent: turning shuffle on twice keeps
   * the same permutation, and the current entry keeps playing. */
  weaver__settle(q, had, &keep);
  return WEAVER_OK;
}

uint32_t weaver_seed(const weaver_queue_t *q) {
  if (q == 0) {
    return 0;
  }
  return q->seed;
}

int weaver_set_seed(weaver_queue_t *q, uint32_t seed) {
  weaver_entry_t keep;
  int had;
  keep.release_id = 0u;
  keep.track_no = 0u;
  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (q->count != 0) {
    had = weaver_current(q, &keep) == WEAVER_OK;
  } else {
    had = 0;
  }
  q->seed = seed;
  weaver__settle(q, had, &keep);
  return WEAVER_OK;
}
