/* persist.c — the versioned save/load image.
 *
 * Wire: weaver/docs/FORMAT.md §2. 16 header bytes then count * 6 entry bytes,
 * little-endian, entries in LOAD order (items[0..count)), never play order:
 * the permutation is re-derived from the seed on load, so the image does not
 * have to carry it and a shuffle change never rewrites the image.
 *
 * Multi-byte fields are assembled byte by byte — no struct is cast at the
 * image, so the 6-byte packed entry and the wire are the same six bytes
 * without depending on struct layout.
 *
 * Load validates the whole header AND the length before it touches the
 * caller's queue: a refusal writes NOT ONE BYTE. (Parsing into a scratch
 * struct and assigning it would be a memcpy call at -O3 — an external
 * dependency a freestanding library does not take — so the validation pass and
 * the write pass are separated instead, and the write pass cannot fail.)
 */
#include "weaver/weaver.h"

static void put16(uint8_t *b, uint16_t v) {
  b[0] = (uint8_t)(v & 0xFFu);
  b[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put32(uint8_t *b, uint32_t v) {
  b[0] = (uint8_t)(v & 0xFFu);
  b[1] = (uint8_t)((v >> 8) & 0xFFu);
  b[2] = (uint8_t)((v >> 16) & 0xFFu);
  b[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t rd16(const uint8_t *b) {
  return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static uint32_t rd32(const uint8_t *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

uint32_t weaver_image_size(const weaver_queue_t *q) {
  if (q == 0) {
    return 0;
  }
  return WEAVER_HEADER_SIZE + (WEAVER_ENTRY_BYTES * (uint32_t)q->count);
}

int weaver_save(const weaver_queue_t *q, uint8_t *out, uint32_t cap,
                uint32_t *needed) {
  uint32_t n;
  uint32_t at;
  uint16_t i;

  if (q == 0) {
    return WEAVER_ERR_ARG;
  }
  n = weaver_image_size(q);
  if (needed != 0) {
    *needed = n;
  }
  if (out == 0) {
    /* Size query (cap 0) or a caller bug (cap != 0): same rule as pica's art
     * accessor, so a retry loop is written once. */
    return (cap == 0) ? WEAVER_OK : WEAVER_ERR_ARG;
  }
  if (cap < n) {
    return WEAVER_ERR_SMALL; /* *needed is the retry size; no byte written */
  }

  out[0] = WEAVER_MAGIC0;
  out[1] = WEAVER_MAGIC1;
  out[2] = WEAVER_MAGIC2;
  out[3] = WEAVER_MAGIC3;
  put16(out + 4, WEAVER_VERSION);
  put16(out + 6, q->count);
  put16(out + 8, q->cursor);
  out[10] = q->repeat;
  out[11] = q->flags;
  put32(out + 12, q->seed);

  at = WEAVER_HEADER_SIZE;
  for (i = 0; i < q->count; i++) {
    put32(out + at, q->items[i].release_id);
    put16(out + at + 4u, q->items[i].track_no);
    at += WEAVER_ENTRY_BYTES;
  }
  return WEAVER_OK;
}

int weaver_load(weaver_queue_t *q, const uint8_t *in, uint32_t len) {
  uint16_t count;
  uint16_t cursor;
  uint8_t repeat;
  uint8_t flags;
  uint32_t need;
  uint32_t at;
  uint16_t i;

  if (q == 0 || in == 0) {
    return WEAVER_ERR_ARG;
  }
  if (len < WEAVER_HEADER_SIZE) {
    return WEAVER_ERR_BOUNDS;
  }
  if (in[0] != WEAVER_MAGIC0 || in[1] != WEAVER_MAGIC1 ||
      in[2] != WEAVER_MAGIC2 || in[3] != WEAVER_MAGIC3) {
    return WEAVER_ERR_MAGIC;
  }
  if (rd16(in + 4) != WEAVER_VERSION) {
    return WEAVER_ERR_VERSION;
  }
  count = rd16(in + 6);
  if (count > WEAVER_CAPACITY) {
    return WEAVER_ERR_BOUNDS;
  }
  need = WEAVER_HEADER_SIZE + (WEAVER_ENTRY_BYTES * (uint32_t)count);
  if (len < need) {
    return WEAVER_ERR_BOUNDS; /* truncated image */
  }
  cursor = rd16(in + 8);
  repeat = in[10];
  flags = in[11];
  if ((flags & (uint8_t)~WEAVER_FLAG_SHUFFLE) != 0) {
    return WEAVER_ERR_BOUNDS; /* an unknown flag is a version we do not read */
  }
  if (repeat != WEAVER_REPEAT_OFF && repeat != WEAVER_REPEAT_ALL &&
      repeat != WEAVER_REPEAT_ONE) {
    return WEAVER_ERR_BOUNDS;
  }
  if (count == 0) {
    if (cursor != 0) {
      return WEAVER_ERR_BOUNDS;
    }
  } else if (cursor >= count) {
    return WEAVER_ERR_BOUNDS;
  }

  /* Every check has passed, so the write below cannot refuse halfway and
   * needs no scratch queue (a struct assignment here would be a memcpy call
   * at -O3, which is an external dependency this library does not take). */
  weaver_init(q, rd32(in + 12));
  q->count = count;
  q->cursor = cursor;
  q->repeat = repeat;
  q->flags = flags;
  at = WEAVER_HEADER_SIZE;
  for (i = 0; i < count; i++) {
    q->items[i].release_id = rd32(in + at);
    q->items[i].track_no = rd16(in + at + 4u);
    at += WEAVER_ENTRY_BYTES;
  }
  /* The cursor in the image is a playback position; rebuilding the
   * permutation from the seed keeps it pointing at the same entry it did
   * before the save. */
  weaver__settle(q, 0, 0);
  return WEAVER_OK;
}
