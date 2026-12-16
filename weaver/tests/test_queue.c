/* test_queue.c — gate `test_queue`.
 *
 * Claims (include/weaver/weaver.h, docs/FORMAT.md §3):
 *  - an entry is 6 bytes and the store is 64 * 6 = 384 bytes: the header's
 *    static asserts pin it, and this test re-checks it at run time so the
 *    number in the report is measured, not quoted;
 *  - every mutation returns a named status and either applies completely or
 *    changes nothing (append at capacity is refused, count unchanged);
 *  - remove_at keeps the relative order; move preserves the set exactly;
 *  - clear drops the entries and keeps the mode, the shuffle and the seed;
 *  - every NULL argument is WEAVER_ERR_ARG, not a crash.
 */
#include <stdio.h>

#include "weaver/weaver.h"

static int g_fail;
static int g_count;

#define CHECK(cond)                                                  \
  do {                                                               \
    g_count++;                                                       \
    if (!(cond)) {                                                   \
      g_fail++;                                                      \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
    }                                                                \
  } while (0)

/* Count how many times `e` occurs in `q` (load order). */
static uint16_t occurrences(const weaver_queue_t *q, uint32_t release_id,
                            uint16_t track_no) {
  uint16_t i;
  uint16_t n = 0;
  for (i = 0; i < q->count; i++) {
    if (q->items[i].release_id == release_id &&
        q->items[i].track_no == track_no) {
      n++;
    }
  }
  return n;
}

/* Is the load order exactly this (release, track) sequence? */
static int order_is(const weaver_queue_t *q, const uint16_t *tracks,
                    uint16_t n) {
  uint16_t i;
  if (q->count != n) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    if (q->items[i].track_no != tracks[i]) {
      return 0;
    }
  }
  return 1;
}

static weaver_queue_t g_q;

int main(void) {
  weaver_entry_t e;
  uint16_t i;

  /* ---- geometry, measured ---- */
  CHECK(sizeof(weaver_entry_t) == 6);
  CHECK(WEAVER_ENTRY_BYTES == 6);
  CHECK(WEAVER_CAPACITY == 64);
  CHECK(sizeof(g_q.items) == 384);
  CHECK(sizeof(g_q) == 460);

  /* ---- init ---- */
  weaver_init(&g_q, 0xA5A5A5A5u);
  CHECK(weaver_count(&g_q) == 0);
  CHECK(g_q.cursor == 0);
  CHECK(weaver_repeat(&g_q) == WEAVER_REPEAT_OFF);
  CHECK(weaver_shuffle(&g_q) == 0);
  CHECK(weaver_seed(&g_q) == 0xA5A5A5A5u);
  CHECK(weaver_at(&g_q, 0, &e) == WEAVER_ERR_RANGE);
  CHECK(weaver_current(&g_q, &e) == WEAVER_ERR_EMPTY);

  /* ---- append keeps load order ---- */
  CHECK(weaver_append(&g_q, 7u, 1u) == WEAVER_OK);
  CHECK(weaver_append(&g_q, 7u, 2u) == WEAVER_OK);
  CHECK(weaver_append(&g_q, 7u, 3u) == WEAVER_OK);
  CHECK(weaver_count(&g_q) == 3);
  CHECK(weaver_at(&g_q, 0, &e) == WEAVER_OK && e.release_id == 7u &&
        e.track_no == 1u);
  CHECK(weaver_at(&g_q, 2, &e) == WEAVER_OK && e.track_no == 3u);
  CHECK(weaver_at(&g_q, 3, &e) == WEAVER_ERR_RANGE);

  /* ---- insert_at shifts and keeps the order it had ---- */
  CHECK(weaver_insert_at(&g_q, 1, 7u, 9u) == WEAVER_OK);
  {
    const uint16_t want[4] = {1, 9, 2, 3};
    CHECK(order_is(&g_q, want, 4));
  }
  /* index == count is an append; index > count is a range error and must not
   * have touched anything. */
  CHECK(weaver_insert_at(&g_q, 4, 7u, 4u) == WEAVER_OK);
  CHECK(g_q.items[4].track_no == 4u);
  CHECK(weaver_insert_at(&g_q, 6, 7u, 5u) == WEAVER_ERR_RANGE);
  CHECK(weaver_count(&g_q) == 5);

  /* ---- remove_at keeps relative order ---- */
  CHECK(weaver_remove_at(&g_q, 1) == WEAVER_OK); /* drop the 9 */
  {
    const uint16_t want[4] = {1, 2, 3, 4};
    CHECK(order_is(&g_q, want, 4));
  }
  CHECK(weaver_remove_at(&g_q, 3) == WEAVER_OK); /* drop the last */
  CHECK(weaver_remove_at(&g_q, 3) == WEAVER_ERR_RANGE);
  CHECK(weaver_count(&g_q) == 3);
  {
    const uint16_t want[3] = {1, 2, 3};
    CHECK(order_is(&g_q, want, 3));
  }

  /* ---- move preserves the set ---- */
  weaver_init(&g_q, 1u);
  for (i = 0; i < 8; i++) {
    CHECK(weaver_append(&g_q, 3u, (uint16_t)(i + 1u)) == WEAVER_OK);
  }
  CHECK(weaver_move(&g_q, 0, 7) == WEAVER_OK);
  {
    const uint16_t want[8] = {2, 3, 4, 5, 6, 7, 8, 1};
    CHECK(order_is(&g_q, want, 8));
  }
  CHECK(weaver_move(&g_q, 5, 2) == WEAVER_OK);
  {
    const uint16_t want[8] = {2, 3, 7, 4, 5, 6, 8, 1};
    CHECK(order_is(&g_q, want, 8));
  }
  /* the set survived both moves: each track exactly once */
  for (i = 0; i < 8; i++) {
    CHECK(occurrences(&g_q, 3u, (uint16_t)(i + 1u)) == 1);
  }
  CHECK(weaver_move(&g_q, 0, 0) == WEAVER_OK);
  CHECK(weaver_move(&g_q, 8, 0) == WEAVER_ERR_RANGE);
  CHECK(weaver_move(&g_q, 0, 8) == WEAVER_ERR_RANGE);

  /* ---- capacity: the 65th append is refused and changes nothing ---- */
  weaver_init(&g_q, 2u);
  for (i = 0; i < WEAVER_CAPACITY; i++) {
    CHECK(weaver_append(&g_q, 1u, (uint16_t)(i + 1u)) == WEAVER_OK);
  }
  CHECK(weaver_count(&g_q) == WEAVER_CAPACITY);
  CHECK(g_q.items[63].track_no == 64u);
  CHECK(weaver_append(&g_q, 1u, 65u) == WEAVER_ERR_FULL);
  CHECK(weaver_count(&g_q) == WEAVER_CAPACITY); /* the count stands */
  CHECK(g_q.items[63].track_no == 64u);         /* nothing overwritten */
  CHECK(weaver_insert_at(&g_q, 0, 1u, 99u) == WEAVER_ERR_FULL);
  CHECK(weaver_count(&g_q) == WEAVER_CAPACITY);
  CHECK(g_q.items[0].track_no == 1u);
  /* a full queue can still shrink and grow again */
  CHECK(weaver_remove_at(&g_q, 0) == WEAVER_OK);
  CHECK(weaver_append(&g_q, 1u, 65u) == WEAVER_OK);
  CHECK(weaver_count(&g_q) == WEAVER_CAPACITY);
  CHECK(g_q.items[63].track_no == 65u);

  /* ---- clear drops entries, keeps the settings ---- */
  CHECK(weaver_set_repeat(&g_q, WEAVER_REPEAT_ALL) == WEAVER_OK);
  CHECK(weaver_set_shuffle(&g_q, 1) == WEAVER_OK);
  CHECK(weaver_set_seed(&g_q, 0x1234u) == WEAVER_OK);
  weaver_clear(&g_q);
  CHECK(weaver_count(&g_q) == 0);
  CHECK(g_q.cursor == 0);
  CHECK(weaver_repeat(&g_q) == WEAVER_REPEAT_ALL);
  CHECK(weaver_shuffle(&g_q) == 1);
  CHECK(weaver_seed(&g_q) == 0x1234u);
  CHECK(weaver_remove_at(&g_q, 0) == WEAVER_ERR_EMPTY);
  CHECK(weaver_move(&g_q, 0, 0) == WEAVER_ERR_EMPTY);

  /* ---- NULL arguments are refused, never dereferenced ---- */
  CHECK(weaver_append(0, 1u, 1u) == WEAVER_ERR_ARG);
  CHECK(weaver_insert_at(0, 0, 1u, 1u) == WEAVER_ERR_ARG);
  CHECK(weaver_remove_at(0, 0) == WEAVER_ERR_ARG);
  CHECK(weaver_move(0, 0, 0) == WEAVER_ERR_ARG);
  CHECK(weaver_count(0) == 0);
  weaver_clear(0);
  weaver_init(0, 0u); /* no crash, no effect */
  CHECK(weaver_at(&g_q, 0, 0) == WEAVER_ERR_ARG);
  CHECK(weaver_play_at(0, 0, &e) == WEAVER_ERR_ARG);
  CHECK(weaver_current(0, &e) == WEAVER_ERR_ARG);
  CHECK(weaver_seek(0, 0) == WEAVER_ERR_ARG);
  CHECK(weaver_repeat(0) == WEAVER_REPEAT_OFF);
  CHECK(weaver_set_repeat(0, WEAVER_REPEAT_ALL) == WEAVER_ERR_ARG);
  CHECK(weaver_shuffle(0) == 0);
  CHECK(weaver_set_shuffle(0, 1) == WEAVER_ERR_ARG);
  CHECK(weaver_seed(0) == 0);
  CHECK(weaver_set_seed(0, 1u) == WEAVER_ERR_ARG);

  /* ---- a mutation refocuses the cursor, it never strands it ---- */
  weaver_init(&g_q, 3u);
  CHECK(weaver_append(&g_q, 5u, 1u) == WEAVER_OK);
  CHECK(weaver_append(&g_q, 5u, 2u) == WEAVER_OK);
  CHECK(weaver_append(&g_q, 5u, 3u) == WEAVER_OK);
  CHECK(weaver_seek(&g_q, 1) == WEAVER_OK); /* playing track 2 */
  CHECK(weaver_insert_at(&g_q, 0, 5u, 4u) == WEAVER_OK);
  CHECK(weaver_current(&g_q, &e) == WEAVER_OK && e.track_no == 2u);
  CHECK(weaver_remove_at(&g_q, 0) == WEAVER_OK); /* the inserted 4 */
  CHECK(weaver_current(&g_q, &e) == WEAVER_OK && e.track_no == 2u);
  /* removing the current entry leaves the cursor on its successor */
  CHECK(weaver_seek(&g_q, 1) == WEAVER_OK);
  CHECK(weaver_remove_at(&g_q, 1) == WEAVER_OK);
  CHECK(weaver_current(&g_q, &e) == WEAVER_OK && e.track_no == 3u);

  if (g_fail == 0) {
    printf("PASS test_queue: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL test_queue: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
