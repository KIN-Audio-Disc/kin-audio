/* queue.c — the fixed-capacity entry store and the structural mutations.
 *
 * Everything here is a member-by-member move inside the caller's struct: no
 * heap, no memcpy, no float, no clock. The playback permutation (`order`) is
 * rebuilt by weaver__settle() in src/cursor.c after every change to the entry
 * set, so a mutation can never leave a stale index behind.
 */
#include "weaver/weaver.h"

/* Read the entry under the cursor, if there is one. `*had` says whether the
 * caller has an entry worth keeping across the mutation. */
static void snapshot(const weaver_queue_t *q, int *had, weaver_entry_t *keep) {
  *had = 0;
  if (q->count != 0 && q->cursor < q->count && q->order[q->cursor] < q->count) {
    *keep = q->items[q->order[q->cursor]];
    *had = 1;
  }
}

static void set_entry(weaver_entry_t *e, uint32_t release_id,
                      uint16_t track_no) {
  e->release_id = release_id;
  e->track_no = track_no;
}

void weaver_init(weaver_queue_t *q, uint32_t seed) {
  uint16_t i;
  if (q == 0) {
    return;
  }
  for (i = 0; i < WEAVER_CAPACITY; i++) {
    set_entry(&q->items[i], 0u, 0u);
    q->order[i] = (uint8_t)i;
  }
  q->seed = seed;
  q->count = 0;
  q->cursor = 0;
  q->repeat = WEAVER_REPEAT_OFF;
  q->flags = 0;
}

void weaver_clear(weaver_queue_t *q) {
  if (q == 0) {
    return;
  }
  q->count = 0;
  q->cursor = 0;
  weaver__settle(q, 0, 0);
}

uint16_t weaver_count(const weaver_queue_t *q) {
  if (q == 0) {
    return 0;
  }
  return q->count;
}

int weaver_append(weaver_queue_t *q, uint32_t release_id, uint16_t track_no) {
  int had;
  weaver_entry_t keep;
  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (q->count >= WEAVER_CAPACITY) {
    return WEAVER_ERR_FULL; /* nothing written; the count stands */
  }
  snapshot(q, &had, &keep);
  set_entry(&q->items[q->count], release_id, track_no);
  q->count = (uint16_t)(q->count + 1u);
  weaver__settle(q, had, &keep);
  return WEAVER_OK;
}

int weaver_insert_at(weaver_queue_t *q, uint16_t index, uint32_t release_id,
                     uint16_t track_no) {
  int had;
  weaver_entry_t keep;
  uint16_t i;
  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (index > q->count) {
    return WEAVER_ERR_RANGE;
  }
  if (q->count >= WEAVER_CAPACITY) {
    return WEAVER_ERR_FULL;
  }
  snapshot(q, &had, &keep);
  for (i = q->count; i > index; i--) {
    q->items[i] = q->items[i - 1];
  }
  set_entry(&q->items[index], release_id, track_no);
  q->count = (uint16_t)(q->count + 1u);
  weaver__settle(q, had, &keep);
  return WEAVER_OK;
}

int weaver_remove_at(weaver_queue_t *q, uint16_t index) {
  int had;
  weaver_entry_t keep;
  uint16_t i;
  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (q->count == 0) {
    return WEAVER_ERR_EMPTY;
  }
  if (index >= q->count) {
    return WEAVER_ERR_RANGE;
  }
  snapshot(q, &had, &keep);
  for (i = index; (uint16_t)(i + 1u) < q->count; i++) {
    q->items[i] = q->items[i + 1u];
  }
  q->count = (uint16_t)(q->count - 1u);
  weaver__settle(q, had, &keep);
  return WEAVER_OK;
}

int weaver_move(weaver_queue_t *q, uint16_t from, uint16_t to) {
  int had;
  weaver_entry_t keep;
  weaver_entry_t moved;
  uint16_t i;
  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (q->count == 0) {
    return WEAVER_ERR_EMPTY;
  }
  if (from >= q->count || to >= q->count) {
    return WEAVER_ERR_RANGE;
  }
  if (from == to) {
    return WEAVER_OK;
  }
  snapshot(q, &had, &keep);
  moved = q->items[from];
  if (from < to) {
    for (i = from; i < to; i++) {
      q->items[i] = q->items[i + 1u];
    }
  } else {
    for (i = from; i > to; i--) {
      q->items[i] = q->items[i - 1u];
    }
  }
  q->items[to] = moved;
  weaver__settle(q, had, &keep); /* the set is unchanged: count stands */
  return WEAVER_OK;
}

int weaver_at(const weaver_queue_t *q, uint16_t index, weaver_entry_t *out) {
  if (q == 0 || out == 0) {
    return WEAVER_ERR_ARG;
  }
  if (index >= q->count) {
    return WEAVER_ERR_RANGE;
  }
  *out = q->items[index];
  return WEAVER_OK;
}

int weaver_play_at(const weaver_queue_t *q, uint16_t play_index,
                   weaver_entry_t *out) {
  if (q == 0 || out == 0) {
    return WEAVER_ERR_ARG;
  }
  if (play_index >= q->count) {
    return WEAVER_ERR_RANGE;
  }
  *out = q->items[q->order[play_index]];
  return WEAVER_OK;
}

