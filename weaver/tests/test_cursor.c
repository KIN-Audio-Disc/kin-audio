/* test_cursor.c — gate `test_cursor`.
 *
 * Claims (include/weaver/weaver.h "cursor" section, docs/FORMAT.md §4):
 *  - repeat OFF stops at the edge: WEAVER_END, the cursor does not move and
 *    nothing is written;
 *  - repeat ALL wraps in both directions;
 *  - repeat ONE stays on the same entry in both directions;
 *  - shuffle ON is a permutation of the loaded set — never a lost or a
 *    duplicated entry — and the same seed reproduces the same order, twice
 *    over, on a second queue as well as the same one;
 *  - shuffle OFF returns the load order and keeps the current entry playing;
 *  - shuffle and repeat are orthogonal: walking the shuffled order with
 *    repeat OFF visits every entry exactly once and then stops.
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

static weaver_queue_t g_a;
static weaver_queue_t g_b;

/* Eight entries whose track_no identifies them: release 4, tracks 1..8. */
static void fill_tracks(weaver_queue_t *q, uint16_t n) {
  uint16_t i;
  weaver_init(q, 0u);
  for (i = 0; i < n; i++) {
    weaver_append(q, 4u, (uint16_t)(i + 1u));
  }
}

/* The playback order as track numbers, for comparing two runs. */
static void play_order(const weaver_queue_t *q, uint16_t *out) {
  uint16_t i;
  for (i = 0; i < q->count; i++) {
    weaver_entry_t e;
    out[i] = (weaver_play_at(q, i, &e) == WEAVER_OK) ? e.track_no : 0xFFFFu;
  }
}

static int same_order(const uint16_t *a, const uint16_t *b, uint16_t n) {
  uint16_t i;
  for (i = 0; i < n; i++) {
    if (a[i] != b[i]) {
      return 0;
    }
  }
  return 1;
}

/* Every track 1..n present exactly once in `order`. */
static int is_permutation(const uint16_t *order, uint16_t n) {
  uint16_t i;
  uint16_t j;
  for (i = 0; i < n; i++) {
    uint16_t seen = 0;
    for (j = 0; j < n; j++) {
      if (order[j] == order[i]) {
        seen++;
      }
    }
    if (seen != 1 || order[i] < 1u || order[i] > n) {
      return 0;
    }
  }
  return 1;
}

int main(void) {
  weaver_entry_t e;
  uint16_t order_a[16];
  uint16_t order_b[16];
  uint16_t i;
  uint16_t n = 8;
  uint16_t playing;

  /* ---- repeat OFF: stop at the ends ---- */
  fill_tracks(&g_a, n);
  CHECK(weaver_set_repeat(&g_a, WEAVER_REPEAT_OFF) == WEAVER_OK);
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK && e.track_no == 1u);
  for (i = 2; i <= n; i++) {
    CHECK(weaver_next(&g_a, &e) == WEAVER_OK);
    CHECK(e.track_no == i);
  }
  /* at the last entry: END, cursor does not move, `out` is not written */
  e.release_id = 0xDEADu;
  e.track_no = 0xBEAFu;
  CHECK(weaver_next(&g_a, &e) == WEAVER_END);
  CHECK(e.track_no == 0xBEAFu); /* untouched */
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK && e.track_no == n);
  CHECK(weaver_next(&g_a, &e) == WEAVER_END); /* idempotent: still parked */
  /* prev at the first entry is the same edge */
  CHECK(weaver_seek(&g_a, 0) == WEAVER_OK);
  CHECK(weaver_prev(&g_a, &e) == WEAVER_END);
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK && e.track_no == 1u);

  /* ---- repeat ALL wraps both ways ---- */
  CHECK(weaver_set_repeat(&g_a, WEAVER_REPEAT_ALL) == WEAVER_OK);
  CHECK(weaver_seek(&g_a, (uint16_t)(n - 1u)) == WEAVER_OK);
  CHECK(weaver_next(&g_a, &e) == WEAVER_OK && e.track_no == 1u);
  CHECK(weaver_prev(&g_a, &e) == WEAVER_OK && e.track_no == n);
  CHECK(weaver_seek(&g_a, 0) == WEAVER_OK);
  CHECK(weaver_prev(&g_a, &e) == WEAVER_OK && e.track_no == n);
  CHECK(weaver_next(&g_a, &e) == WEAVER_OK && e.track_no == 1u);

  /* ---- repeat ONE stays put ---- */
  CHECK(weaver_set_repeat(&g_a, WEAVER_REPEAT_ONE) == WEAVER_OK);
  CHECK(weaver_seek(&g_a, 3) == WEAVER_OK);
  CHECK(weaver_next(&g_a, &e) == WEAVER_OK && e.track_no == 4u);
  CHECK(weaver_next(&g_a, &e) == WEAVER_OK && e.track_no == 4u);
  CHECK(weaver_prev(&g_a, &e) == WEAVER_OK && e.track_no == 4u);
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK && e.track_no == 4u);
  /* repeat ONE is not a lock: seeking still moves the cursor */
  CHECK(weaver_seek(&g_a, 7) == WEAVER_OK);
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK && e.track_no == 8u);
  CHECK(weaver_set_repeat(&g_a, (uint8_t)3) == WEAVER_ERR_ARG);
  CHECK(weaver_repeat(&g_a) == WEAVER_REPEAT_ONE);

  /* ---- shuffle: a permutation, deterministic from the seed ---- */
  fill_tracks(&g_a, n);
  CHECK(weaver_set_repeat(&g_a, WEAVER_REPEAT_OFF) == WEAVER_OK);
  CHECK(weaver_set_seed(&g_a, 1000u) == WEAVER_OK);
  CHECK(weaver_set_shuffle(&g_a, 1) == WEAVER_OK);
  CHECK(weaver_shuffle(&g_a) == 1);
  play_order(&g_a, order_a);
  CHECK(is_permutation(order_a, n)); /* nothing lost, nothing duplicated */
  /* the same queue, shuffled again with the same seed: same order */
  CHECK(weaver_set_shuffle(&g_a, 0) == WEAVER_OK);
  CHECK(weaver_set_shuffle(&g_a, 1) == WEAVER_OK);
  play_order(&g_a, order_b);
  CHECK(same_order(order_a, order_b, n));
  /* a second queue, same seed, same set: same order */
  fill_tracks(&g_b, n);
  CHECK(weaver_set_seed(&g_b, 1000u) == WEAVER_OK);
  CHECK(weaver_set_shuffle(&g_b, 1) == WEAVER_OK);
  play_order(&g_b, order_b);
  CHECK(same_order(order_a, order_b, n));
  /* a different seed gives a different order (deterministic pair:
   * 1000 vs 7 over eight tracks) */
  CHECK(weaver_set_seed(&g_b, 7u) == WEAVER_OK);
  play_order(&g_b, order_b);
  CHECK(!same_order(order_a, order_b, n));
  CHECK(is_permutation(order_b, n));
  /* the load order is untouched by the shuffle: only `order` changed */
  for (i = 0; i < n; i++) {
    CHECK(g_b.items[i].track_no == (uint16_t)(i + 1u));
  }

  /* ---- shuffle OFF restores the load order and keeps the entry ---- */
  fill_tracks(&g_a, n);
  CHECK(weaver_set_seed(&g_a, 1000u) == WEAVER_OK);
  CHECK(weaver_set_shuffle(&g_a, 1) == WEAVER_OK);
  CHECK(weaver_seek(&g_a, 2) == WEAVER_OK);
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK);
  {
    playing = e.track_no;
    CHECK(weaver_set_shuffle(&g_a, 0) == WEAVER_OK);
    CHECK(weaver_current(&g_a, &e) == WEAVER_OK);
    CHECK(e.track_no == playing); /* the same track keeps playing */
    CHECK(g_a.cursor == (uint16_t)(playing - 1u)); /* and it is in load order */
    play_order(&g_a, order_a);
    for (i = 0; i < n; i++) {
      CHECK(order_a[i] == (uint16_t)(i + 1u));
    }
  }
  /* turning shuffle on keeps the current entry too */
  CHECK(weaver_set_shuffle(&g_a, 1) == WEAVER_OK);
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK && e.track_no == playing);

  /* ---- shuffle + repeat OFF: walk the permutation once, then stop ---- */
  fill_tracks(&g_a, n);
  CHECK(weaver_set_seed(&g_a, 424242u) == WEAVER_OK);
  CHECK(weaver_set_shuffle(&g_a, 1) == WEAVER_OK);
  CHECK(weaver_seek(&g_a, 0) == WEAVER_OK);
  play_order(&g_a, order_a);
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK && e.track_no == order_a[0]);
  for (i = 1; i < n; i++) {
    CHECK(weaver_next(&g_a, &e) == WEAVER_OK);
    CHECK(e.track_no == order_a[i]);
  }
  CHECK(weaver_next(&g_a, &e) == WEAVER_END);
  /* shuffle + repeat ALL wraps to the first of the permutation */
  CHECK(weaver_set_repeat(&g_a, WEAVER_REPEAT_ALL) == WEAVER_OK);
  CHECK(weaver_next(&g_a, &e) == WEAVER_OK && e.track_no == order_a[0]);

  /* ---- edges: empty queue, one entry, single-entry shuffle ---- */
  weaver_init(&g_a, 9u);
  CHECK(weaver_current(&g_a, &e) == WEAVER_ERR_EMPTY);
  CHECK(weaver_next(&g_a, &e) == WEAVER_ERR_EMPTY);
  CHECK(weaver_prev(&g_a, &e) == WEAVER_ERR_EMPTY);
  CHECK(weaver_seek(&g_a, 0) == WEAVER_ERR_RANGE);
  CHECK(weaver_set_shuffle(&g_a, 1) == WEAVER_OK); /* empty: allowed */
  CHECK(weaver_append(&g_a, 4u, 1u) == WEAVER_OK);
  CHECK(weaver_current(&g_a, &e) == WEAVER_OK && e.track_no == 1u);
  CHECK(weaver_set_repeat(&g_a, WEAVER_REPEAT_OFF) == WEAVER_OK);
  CHECK(weaver_next(&g_a, &e) == WEAVER_END); /* one entry, no wrap */
  CHECK(weaver_set_repeat(&g_a, WEAVER_REPEAT_ALL) == WEAVER_OK);
  CHECK(weaver_next(&g_a, &e) == WEAVER_OK && e.track_no == 1u);
  CHECK(weaver_seek(&g_a, 1) == WEAVER_ERR_RANGE);
  CHECK(weaver_next(0, &e) == WEAVER_ERR_ARG);
  CHECK(weaver_prev(&g_a, 0) == WEAVER_ERR_ARG);

  if (g_fail == 0) {
    printf("PASS test_cursor: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL test_cursor: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
