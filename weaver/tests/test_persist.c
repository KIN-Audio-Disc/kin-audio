/* test_persist.c — gate `test_persist`.
 *
 * Claims (include/weaver/weaver.h "persistence", docs/FORMAT.md §2):
 *  - round trip: save, load, save again is byte-identical, and every field
 *    (entries, count, cursor, repeat, shuffle flag, seed) survives;
 *  - the size query reports the need without writing, and a too-small buffer
 *    is WEAVER_ERR_SMALL with the size reported and not one byte written;
 *  - a bad magic, a bad version, a count larger than capacity, a truncated
 *    image, an unknown flag, a bad repeat and an out-of-range cursor are all
 *    refused, and a refusal writes NOT ONE BYTE of the queue.
 */
#include <stdio.h>

#include "weaver/weaver.h"

static int g_fail;
static int g_count;

/* The last assertion inside REFUSE: the queue must be byte-identical to the
 * snapshot taken before the refused load. */
static weaver_queue_t g_snapshot;

#define CHECK(cond)                                                  \
  do {                                                               \
    g_count++;                                                       \
    if (!(cond)) {                                                   \
      g_fail++;                                                      \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
    }                                                                \
  } while (0)

static uint8_t g_img[256];
static uint8_t g_img2[256];
static uint8_t g_scratch[256];
static weaver_queue_t g_q;
static weaver_queue_t g_r;

/* The queue as bytes, so two queues can be compared without comparing the
 * struct's padding: save is field by field, so the image has no padding. */
static uint32_t image_of(const weaver_queue_t *q, uint8_t *buf) {
  uint32_t need = 0;
  if (weaver_save(q, buf, sizeof(g_img), &need) != WEAVER_OK) {
    return 0;
  }
  return need;
}

static int queue_equal(const weaver_queue_t *a, const weaver_queue_t *b) {
  uint32_t na = image_of(a, g_img);
  uint32_t nb = image_of(b, g_img2);
  uint32_t i;
  if (na == 0 || na != nb) {
    return 0;
  }
  for (i = 0; i < na; i++) {
    if (g_img[i] != g_img2[i]) {
      return 0;
    }
  }
  return 1;
}

static void fill_known(weaver_queue_t *q) {
  weaver_init(q, 0xBEEF1234u);
  weaver_append(q, 7u, 1u);
  weaver_append(q, 7u, 2u);
  weaver_append(q, 9u, 1u);
  weaver_append(q, 9u, 2u);
  weaver_append(q, 9u, 3u);
  weaver_set_repeat(q, WEAVER_REPEAT_ALL);
  weaver_set_shuffle(q, 1);
  weaver_seek(q, 3);
}

int main(void) {
  uint32_t need = 0;
  uint32_t i;
  weaver_entry_t e;

  /* ---- round trip ---- */
  fill_known(&g_q);
  CHECK(weaver_image_size(&g_q) == 16u + 6u * 5u);
  for (i = 0; i < sizeof(g_img); i++) {
    g_img[i] = 0xAAu;
  }
  CHECK(weaver_save(&g_q, g_img, sizeof(g_img), &need) == WEAVER_OK);
  CHECK(need == 46u);
  /* bytes past the image were left alone: save writes exactly `need` */
  CHECK(g_img[46] == 0xAAu && g_img[255] == 0xAAu);
  /* header fields, byte for byte (FORMAT.md §2) */
  CHECK(g_img[0] == 'W' && g_img[1] == 'V' && g_img[2] == 'R' &&
        g_img[3] == 'Q');
  CHECK(g_img[4] == 1 && g_img[5] == 0); /* version 1, LE */
  CHECK(g_img[6] == 5 && g_img[7] == 0); /* count 5, LE */
  CHECK(g_img[8] == 3 && g_img[9] == 0); /* cursor 3, LE */
  CHECK(g_img[10] == WEAVER_REPEAT_ALL);
  CHECK(g_img[11] == WEAVER_FLAG_SHUFFLE);
  CHECK(g_img[12] == 0x34u && g_img[13] == 0x12u && g_img[14] == 0xEFu &&
        g_img[15] == 0xBEu); /* seed 0xBEEF1234, LE */
  /* first entry: release 7 LE, track 1 LE */
  CHECK(g_img[16] == 7 && g_img[17] == 0 && g_img[18] == 0 &&
        g_img[19] == 0);
  CHECK(g_img[20] == 1 && g_img[21] == 0);

  weaver_init(&g_r, 0u);
  CHECK(weaver_load(&g_r, g_img, need) == WEAVER_OK);
  CHECK(weaver_count(&g_r) == 5);
  CHECK(weaver_seed(&g_r) == 0xBEEF1234u);
  CHECK(weaver_repeat(&g_r) == WEAVER_REPEAT_ALL);
  CHECK(weaver_shuffle(&g_r) == 1);
  CHECK(weaver_at(&g_r, 0, &e) == WEAVER_OK && e.release_id == 7u &&
        e.track_no == 1u);
  CHECK(weaver_at(&g_r, 4, &e) == WEAVER_OK && e.release_id == 9u &&
        e.track_no == 3u);
  CHECK(queue_equal(&g_q, &g_r));
  /* and the play order replays identically, which is the whole point of
   * persisting the seed rather than the permutation */
  {
    uint16_t k;
    for (k = 0; k < 5; k++) {
      weaver_entry_t x;
      weaver_entry_t y;
      CHECK(weaver_play_at(&g_q, k, &x) == WEAVER_OK);
      CHECK(weaver_play_at(&g_r, k, &y) == WEAVER_OK);
      CHECK(x.release_id == y.release_id && x.track_no == y.track_no);
    }
    CHECK(weaver_current(&g_r, &e) == WEAVER_OK);
  }

  /* ---- size query: no byte written ---- */
  for (i = 0; i < sizeof(g_scratch); i++) {
    g_scratch[i] = 0x5Au;
  }
  need = 0;
  CHECK(weaver_save(&g_q, 0, 0, &need) == WEAVER_OK);
  CHECK(need == 46u);
  CHECK(weaver_save(&g_q, 0, 4, &need) == WEAVER_ERR_ARG); /* out NULL, cap != 0 */
  CHECK(weaver_save(0, g_scratch, sizeof(g_scratch), &need) == WEAVER_ERR_ARG);

  /* ---- too small: WEAVER_ERR_SMALL, size reported, nothing written ---- */
  need = 0;
  CHECK(weaver_save(&g_q, g_scratch, 45u, &need) == WEAVER_ERR_SMALL);
  CHECK(need == 46u);
  for (i = 0; i < sizeof(g_scratch); i++) {
    if (g_scratch[i] != 0x5Au) {
      break;
    }
  }
  CHECK(i == sizeof(g_scratch)); /* not one byte */
  /* cap == need is enough */
  CHECK(weaver_save(&g_q, g_scratch, 46u, &need) == WEAVER_OK);
  CHECK(need == 46u);
  /* a NULL `needed` is allowed */
  CHECK(weaver_save(&g_q, g_scratch, 46u, 0) == WEAVER_OK);

  /* ---- refusals, each with the queue untouched ---- */
  fill_known(&g_r);

#define REFUSE(code, expect)                                          \
  do {                                                                \
    weaver_entry_t before_e;                                          \
    uint16_t before_cursor = g_r.cursor;                              \
    uint16_t before_count = g_r.count;                                \
    weaver_current(&g_r, &before_e);                                   \
    CHECK(weaver_load(&g_r, code, (uint32_t)(sizeof code)) == (expect)); \
    CHECK(g_r.count == before_count);                                 \
    CHECK(g_r.cursor == before_cursor);                               \
    CHECK(weaver_current(&g_r, &e) == WEAVER_OK);                     \
    CHECK(e.release_id == before_e.release_id);                       \
    CHECK(e.track_no == before_e.track_no);                           \
    CHECK(queue_equal(&g_snapshot, &g_r));                            \
  } while (0)

  /* snapshot once, then run every refusal against the same snapshot */
  {
    uint8_t bad[64];
    uint32_t n = 0;

    fill_known(&g_r);
    g_snapshot = g_r;

    /* a known-good image to corrupt copy by copy */
    CHECK(weaver_save(&g_q, bad, sizeof(bad), &n) == WEAVER_OK);

    REFUSE(bad, WEAVER_OK); /* sanity: the good image still loads */

    /* bad magic */
    {
      uint8_t m[64];
      for (i = 0; i < n; i++) {
        m[i] = bad[i];
      }
      m[0] = 'X';
      REFUSE(m, WEAVER_ERR_MAGIC);
    }
    /* bad version */
    {
      uint8_t m[64];
      for (i = 0; i < n; i++) {
        m[i] = bad[i];
      }
      m[4] = 2;
      REFUSE(m, WEAVER_ERR_VERSION);
    }
    /* count larger than capacity (65) */
    {
      uint8_t m[64];
      for (i = 0; i < n; i++) {
        m[i] = bad[i];
      }
      m[6] = 65;
      m[7] = 0;
      REFUSE(m, WEAVER_ERR_BOUNDS);
    }
    /* count 64 but the image is short: bounds */
    {
      uint8_t m[64];
      for (i = 0; i < n; i++) {
        m[i] = bad[i];
      }
      m[6] = 64;
      m[7] = 0;
      REFUSE(m, WEAVER_ERR_BOUNDS);
    }
    /* unknown flag bit */
    {
      uint8_t m[64];
      for (i = 0; i < n; i++) {
        m[i] = bad[i];
      }
      m[11] = (uint8_t)(bad[11] | 0x80u);
      REFUSE(m, WEAVER_ERR_BOUNDS);
    }
    /* bad repeat mode */
    {
      uint8_t m[64];
      for (i = 0; i < n; i++) {
        m[i] = bad[i];
      }
      m[10] = 3;
      REFUSE(m, WEAVER_ERR_BOUNDS);
    }
    /* cursor >= count */
    {
      uint8_t m[64];
      for (i = 0; i < n; i++) {
        m[i] = bad[i];
      }
      m[8] = 5;
      m[9] = 0;
      REFUSE(m, WEAVER_ERR_BOUNDS);
    }
    /* a truncated header */
    CHECK(weaver_load(&g_r, bad, 15u) == WEAVER_ERR_BOUNDS);
    CHECK(queue_equal(&g_snapshot, &g_r));
    CHECK(weaver_load(&g_r, bad, 45u) == WEAVER_ERR_BOUNDS);
    CHECK(queue_equal(&g_snapshot, &g_r));
    /* NULL arguments */
    CHECK(weaver_load(0, bad, n) == WEAVER_ERR_ARG);
    CHECK(weaver_load(&g_r, 0, n) == WEAVER_ERR_ARG);
  }
#undef REFUSE

  /* ---- empty queue round trip ---- */
  weaver_init(&g_q, 77u);
  CHECK(weaver_set_repeat(&g_q, WEAVER_REPEAT_ONE) == WEAVER_OK);
  CHECK(weaver_image_size(&g_q) == 16u);
  CHECK(weaver_save(&g_q, g_img2, sizeof(g_img2), &need) == WEAVER_OK);
  CHECK(need == 16u);
  weaver_init(&g_r, 0u);
  CHECK(weaver_load(&g_r, g_img2, 16u) == WEAVER_OK);
  CHECK(weaver_count(&g_r) == 0);
  CHECK(weaver_seed(&g_r) == 77u);
  CHECK(weaver_repeat(&g_r) == WEAVER_REPEAT_ONE);
  CHECK(weaver_current(&g_r, &e) == WEAVER_ERR_EMPTY);
  /* an empty image with a cursor is refused */
  g_img2[8] = 1;
  CHECK(weaver_load(&g_r, g_img2, 16u) == WEAVER_ERR_BOUNDS);
  CHECK(weaver_count(&g_r) == 0);
  g_img2[8] = 0;

  /* ---- trailing bytes are ignored (load from a bigger buffer) ---- */
  fill_known(&g_q);
  CHECK(weaver_save(&g_q, g_img, sizeof(g_img), &need) == WEAVER_OK);
  for (i = need; i < sizeof(g_img); i++) {
    g_img[i] = 0xFFu;
  }
  weaver_init(&g_r, 0u);
  CHECK(weaver_load(&g_r, g_img, sizeof(g_img)) == WEAVER_OK);
  CHECK(queue_equal(&g_q, &g_r));

  if (g_fail == 0) {
    printf("PASS test_persist: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL test_persist: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
