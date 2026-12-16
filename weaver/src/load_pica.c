/* load_pica.c — fill the queue from the catalog through pica's public reader.
 *
 * The ONE parser in this pairing is pica's (pica/src/catalog.c +
 * pica/src/reader.c). weaver calls exactly one function and reads two fields:
 *
 *   pica_record_at(const pica_cat_t *, uint32_t index, pica_rec_t *)
 *       pica/include/pica/pica.h, implemented in pica/src/reader.c — walks
 *       `index` records from records_off and decodes the 36-byte fixed core.
 *   rec.album_id   the release this recording belongs to
 *   rec.track_no   its position within that release
 *   cat->record_count
 *
 * No frame is read, no string is resolved, no image byte is touched: a second
 * decode of the same bytes here is exactly the drift this file avoids. The
 * cost is pica's documented O(index) walk, so a full catalog scan is
 * O(record_count^2) — 165 records at load time, chosen over a second parser
 * and over a heap.
 *
 * Both loaders stage the whole result in a local queue and commit it only
 * after the fill returns WEAVER_OK, so every refusal — FULL, MISSING, BOUNDS
 * and IO — leaves the caller's queue exactly as it was, with no truncation,
 * silent or otherwise. The count pass proves the load FITS; it does not prove
 * the second pass's reads succeed, so the fill writes to the staged queue and
 * a device that stops answering cannot empty the caller's queue.
 */
#include "weaver/weaver.h"

/* pica status -> weaver status, so a caller reads one code family. */
static int map_pica(int rc) {
  if (rc == PICA_OK) {
    return WEAVER_OK;
  }
  if (rc == PICA_ERR_ARG) {
    return WEAVER_ERR_ARG;
  }
  if (rc == PICA_ERR_BOUNDS) {
    return WEAVER_ERR_BOUNDS;
  }
  return WEAVER_ERR_IO; /* IO, CRC, MAGIC, VERSION, SMALL, MISSING, unknown */
}

static int record_at(const pica_cat_t *cat, uint32_t index,
                     pica_rec_t *rec) {
  return map_pica(pica_record_at(cat, index, rec));
}

/* Count the tracks the load would produce, without writing anything: returns
 * WEAVER_ERR_FULL past capacity and WEAVER_ERR_MISSING when a release id has
 * no record at all. */
static int count_tracks(const pica_cat_t *cat, const uint32_t *ids,
                        uint16_t n, uint16_t *need) {
  uint32_t total = 0;
  uint16_t k;
  uint32_t i;
  for (k = 0; k < n; k++) {
    uint32_t found = 0;
    for (i = 0; i < cat->record_count; i++) {
      pica_rec_t rec;
      int rc = record_at(cat, i, &rec);
      if (rc != WEAVER_OK) {
        return rc;
      }
      if (rec.album_id != ids[k]) {
        continue;
      }
      found++;
      total++;
      if (total > (uint32_t)WEAVER_CAPACITY) {
        return WEAVER_ERR_FULL;
      }
    }
    if (found == 0) {
      return WEAVER_ERR_MISSING;
    }
  }
  *need = (uint16_t)total;
  return WEAVER_OK;
}

/* Insert (release_id, track_no) at the end of the block that starts at
 * `block_start`, keeping the block sorted by track_no. Insertion sort: the
 * block is one release (tens of tracks at most), it is stable, and it uses no
 * scratch array beyond one entry. */
static void insert_sorted(weaver_queue_t *q, uint16_t block_start,
                          uint32_t release_id, uint16_t track_no) {
  uint16_t j = q->count;
  while (j > block_start && q->items[j - 1u].track_no > track_no) {
    q->items[j] = q->items[j - 1u];
    j--;
  }
  q->items[j].release_id = release_id;
  q->items[j].track_no = track_no;
  q->count = (uint16_t)(q->count + 1u);
}

static int fill(const pica_cat_t *cat, const uint32_t *ids, uint16_t n,
                weaver_queue_t *q) {
  uint16_t k;
  for (k = 0; k < n; k++) {
    uint16_t block_start = q->count;
    uint32_t i;
    for (i = 0; i < cat->record_count; i++) {
      pica_rec_t rec;
      int rc = record_at(cat, i, &rec);
      if (rc != WEAVER_OK) {
        return rc;
      }
      if (rec.album_id != ids[k]) {
        continue;
      }
      if (q->count >= WEAVER_CAPACITY) {
        return WEAVER_ERR_FULL; /* unreachable: count_tracks ran first */
      }
      insert_sorted(q, block_start, rec.album_id, rec.track_no);
    }
  }
  return WEAVER_OK;
}

/* Commit the staged set into the caller's queue, field by field.
 *
 * A struct assignment (`*dst = *src`) is 460 bytes of copy that clang lowers
 * to a memcpy CALL at -O3 — an external dependency a freestanding build does
 * not take, and `library-purity` fails the build when it appears (it did,
 * once: see src/persist.c's note). The element loop stays inline. */
static void commit(weaver_queue_t *dst, const weaver_queue_t *src) {
  uint16_t i;
  for (i = 0; i < WEAVER_CAPACITY; i++) {
    dst->items[i].release_id = src->items[i].release_id;
    dst->items[i].track_no = src->items[i].track_no;
    dst->order[i] = src->order[i];
  }
  dst->seed = src->seed;
  dst->count = src->count;
  dst->cursor = src->cursor;
  dst->repeat = src->repeat;
  dst->flags = src->flags;
}

/* The shared tail of both loaders.
 *
 * The staged queue costs 460 bytes of stack — the price of the promise
 * include/weaver/weaver.h makes four times over: "on refusal the queue is
 * exactly what it was". Clearing the caller's queue first and filling it
 * directly would be 460 bytes cheaper and would return an EMPTY queue when a
 * read fails part-way through the fill, which is a refusal that lied. */
static int load_ids(const pica_cat_t *cat, const uint32_t *ids, uint16_t n,
                    weaver_queue_t *q) {
  weaver_queue_t staged;
  uint16_t need = 0;
  int rc;

  rc = count_tracks(cat, ids, n, &need);
  if (rc != WEAVER_OK) {
    return rc; /* the caller's queue has not been touched */
  }
  /* The settings survive a load; only the entry set and the cursor change. */
  weaver_init(&staged, q->seed);
  staged.repeat = q->repeat;
  staged.flags = q->flags;
  rc = fill(cat, ids, n, &staged);
  if (rc != WEAVER_OK) {
    return rc; /* the caller's queue is exactly what it was */
  }
  weaver__settle(&staged, 0, 0); /* cursor to 0, permutation for this set */
  commit(q, &staged);
  return WEAVER_OK;
}

int weaver_load_release(const pica_cat_t *cat, uint32_t release_id,
                        weaver_queue_t *q) {
  if (cat == 0 || q == 0) {
    return WEAVER_ERR_ARG;
  }
  return load_ids(cat, &release_id, 1, q);
}

int weaver_load_playlist(const pica_cat_t *cat, const uint32_t *release_ids,
                         uint16_t n, weaver_queue_t *q) {
  if (cat == 0 || q == 0) {
    return WEAVER_ERR_ARG;
  }
  if (n == 0) {
    return WEAVER_ERR_EMPTY;
  }
  if (release_ids == 0) {
    return WEAVER_ERR_ARG;
  }
  return load_ids(cat, release_ids, n, q);
}
