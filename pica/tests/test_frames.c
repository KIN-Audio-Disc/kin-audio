/* test_frames.c — gate `forward-frames`.
 *
 * Claims (from docs/CATALOG.md §7.1–§7.2):
 *  - an unknown frame id is SKIPPED BY ITS SIZE, never an error, and the
 *    known fields on the same record still render unchanged;
 *  - ids 0x8000..0xFFFF are user-defined and likewise skippable;
 *  - ARTIST frames are repeatable and return in billing order;
 *  - two CREDIT frames with different roles both resolve.
 *
 * RAM-backed vtable only; no files.
 */
#include <stdio.h>
#include <string.h>

#include "pica/pica.h"

#define IMG_CAP 4096

static uint8_t g_img[IMG_CAP];
static uint32_t g_len;

typedef struct {
  const uint8_t *base;
  uint32_t len;
} ram_t;

static int ram_read(void *ctx, uint32_t addr, uint8_t *out, uint32_t len) {
  ram_t *r = (ram_t *)ctx;
  uint32_t i;
  if (addr > r->len || len > r->len || addr + len > r->len) {
    return -1;
  }
  for (i = 0; i < len; i++) {
    out[i] = r->base[addr + i];
  }
  return 0;
}

static uint32_t ram_capacity(void *ctx) {
  return ((ram_t *)ctx)->len;
}

static int g_fail;
static int g_count;

#define CHECK(cond)                                                     \
  do {                                                                  \
    g_count++;                                                          \
    if (!(cond)) {                                                      \
      g_fail++;                                                         \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
    }                                                                   \
  } while (0)

static void put8(uint32_t *at, uint8_t v) {
  g_img[*at] = v;
  (*at)++;
}

static void put16(uint32_t *at, uint16_t v) {
  g_img[*at] = (uint8_t)(v & 0xFF);
  g_img[*at + 1] = (uint8_t)(v >> 8);
  *at += 2;
}

static void put32(uint32_t *at, uint32_t v) {
  g_img[*at] = (uint8_t)(v & 0xFF);
  g_img[*at + 1] = (uint8_t)((v >> 8) & 0xFF);
  g_img[*at + 2] = (uint8_t)((v >> 16) & 0xFF);
  g_img[*at + 3] = (uint8_t)(v >> 24);
  *at += 4;
}

static void putn(uint32_t *at, const void *p, uint32_t n) {
  memcpy(g_img + *at, p, n);
  *at += n;
}

/* One record (id 1) with, in order:
 *   ARTIST sids 0,1,2  (billing: primary + two featurings)
 *   CREDIT PRODUCER sid 3 / CREDIT WRITER sid 0
 *   LABEL sid 4
 *   unknown future frame 0x00C8 (6 payload bytes)
 *   user-defined frame 0x8001 (TXXX-style name + value)
 *   ISRC
 *   USER custom field (name "mood-note", value "first take")
 */
static void build_image(void) {
  uint32_t at = 0;
  uint32_t vocab_off, roles_off, strings_off, records_off, total;
  uint32_t i;

  putn(&at, "PICA", 4);
  put16(&at, 2);
  put16(&at, 48);
  put16(&at, 1); /* vocab_count */
  put16(&at, 2); /* role_count */
  put32(&at, 5); /* string_count */
  put32(&at, 1); /* record_count */
  put32(&at, 0);
  put32(&at, 0);
  put32(&at, 0);
  put32(&at, 0);
  put32(&at, 0);
  put16(&at, 0);
  put16(&at, 0);
  put32(&at, 0);

  vocab_off = at;
  put16(&at, 1);
  put8(&at, 4);
  putn(&at, "rock", 4);

  roles_off = at;
  put16(&at, 2);
  put8(&at, 8);
  putn(&at, "PRODUCER", 8);
  put8(&at, 6);
  putn(&at, "WRITER", 6);

  strings_off = at;
  put32(&at, 5);
  {
    const char *canon[5] = {"Mara Voss", "Jonas Feld", "Aline Roth",
                            "Jonas Feld", "Spike Records"};
    const char *fold[5] = {"mara voss", "jonas feld", "aline roth",
                           "jonas feld", "spike records"};
    for (i = 0; i < 5; i++) {
      uint32_t n = (uint32_t)strlen(canon[i]);
      uint32_t m = (uint32_t)strlen(fold[i]);
      put16(&at, (uint16_t)n);
      putn(&at, canon[i], n);
      put16(&at, (uint16_t)m);
      putn(&at, fold[i], m);
    }
  }

  records_off = at;
  put32(&at, 1);   /* id */
  put32(&at, 0);   /* title sid */
  put32(&at, 0);   /* line sid */
  put16(&at, 1);   /* track_no */
  put32(&at, 214); /* duration */
  put32(&at, 1);   /* album */
  put32(&at, 11);  /* artist */
  put32(&at, 0);
  put32(&at, 0);
  put16(&at, 10); /* frame_count */

  /* 3 x ARTIST in billing order */
  put16(&at, 0x0001);
  put16(&at, 4);
  put32(&at, 0);
  put16(&at, 0x0001);
  put16(&at, 4);
  put32(&at, 1);
  put16(&at, 0x0001);
  put16(&at, 4);
  put32(&at, 2);
  /* 2 x CREDIT, different roles */
  put16(&at, 0x0002);
  put16(&at, 6);
  put8(&at, 0);
  put8(&at, 0);
  put32(&at, 3);
  put16(&at, 0x0002);
  put16(&at, 6);
  put8(&at, 1);
  put8(&at, 0);
  put32(&at, 0);
  /* LABEL */
  put16(&at, 0x0003);
  put16(&at, 4);
  put32(&at, 4);
  /* invented future frame: must be skipped, never an error */
  put16(&at, 0x00C8);
  put16(&at, 6);
  putn(&at, "FUTURE", 6);
  /* user-defined frame 0x8001 */
  put16(&at, 0x8001);
  put16(&at, 10);
  put8(&at, 3);
  putn(&at, "bpm", 3);
  putn(&at, "128bpm!", 6);
  /* ISRC after the unknown frames: proves the skip landed right */
  put16(&at, 0x0005);
  put16(&at, 12);
  putn(&at, "CHSKR2500001", 12);
  /* USER custom field: name "mood-note", value "first take" */
  put16(&at, 0x0008);
  put16(&at, 20);
  put8(&at, 9);
  putn(&at, "mood-note", 9);
  putn(&at, "first take", 10);

  total = at;
  g_img[20] = (uint8_t)(vocab_off & 0xFF);
  g_img[21] = (uint8_t)((vocab_off >> 8) & 0xFF);
  g_img[22] = (uint8_t)((vocab_off >> 16) & 0xFF);
  g_img[23] = (uint8_t)(vocab_off >> 24);
  g_img[24] = (uint8_t)(roles_off & 0xFF);
  g_img[25] = (uint8_t)((roles_off >> 8) & 0xFF);
  g_img[26] = (uint8_t)((roles_off >> 16) & 0xFF);
  g_img[27] = (uint8_t)(roles_off >> 24);
  g_img[28] = (uint8_t)(strings_off & 0xFF);
  g_img[29] = (uint8_t)((strings_off >> 8) & 0xFF);
  g_img[30] = (uint8_t)((strings_off >> 16) & 0xFF);
  g_img[31] = (uint8_t)(strings_off >> 24);
  g_img[32] = (uint8_t)(records_off & 0xFF);
  g_img[33] = (uint8_t)((records_off >> 8) & 0xFF);
  g_img[34] = (uint8_t)((records_off >> 16) & 0xFF);
  g_img[35] = (uint8_t)(records_off >> 24);
  g_img[36] = (uint8_t)(total & 0xFF);
  g_img[37] = (uint8_t)((total >> 8) & 0xFF);
  g_img[38] = (uint8_t)((total >> 16) & 0xFF);
  g_img[39] = (uint8_t)(total >> 24);
  {
    uint32_t crc = pica_crc32(g_img, 44);
    g_img[44] = (uint8_t)(crc & 0xFF);
    g_img[45] = (uint8_t)((crc >> 8) & 0xFF);
    g_img[46] = (uint8_t)((crc >> 16) & 0xFF);
    g_img[47] = (uint8_t)(crc >> 24);
  }
  for (i = total; i < IMG_CAP; i++) {
    g_img[i] = 0;
  }
  g_len = total;
}

int main(void) {
  pica_io_t io;
  ram_t ram;
  pica_cat_t cat;
  pica_rec_t rec;
  uint32_t sid;
  uint8_t role;
  uint16_t n;
  uint8_t isrc[12];
  uint8_t buf[64];
  uint32_t blen;
  uint32_t vlen;

  build_image();
  ram.base = g_img;
  ram.len = g_len;
  io.read = ram_read;
  io.write = 0;
  io.erase = 0;
  io.capacity = ram_capacity;
  io.erase_size = 0;
  io.ctx = &ram;

  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  CHECK(pica_record_at(&cat, 0, &rec) == PICA_OK);
  CHECK(rec.frame_count == 10);

  /* repeatable ARTIST frames return in billing order */
  CHECK(pica_artist_count(&cat, &rec, &n) == PICA_OK);
  CHECK(n == 3);
  CHECK(pica_artist_at(&cat, &rec, 0, &sid) == PICA_OK);
  CHECK(sid == 0);
  CHECK(pica_artist_at(&cat, &rec, 1, &sid) == PICA_OK);
  CHECK(sid == 1);
  CHECK(pica_artist_at(&cat, &rec, 2, &sid) == PICA_OK);
  CHECK(sid == 2);
  CHECK(pica_artist_at(&cat, &rec, 3, &sid) == PICA_ERR_MISSING);

  /* two CREDIT frames with different roles both resolve */
  CHECK(pica_credit_at(&cat, &rec, 0, &role, &sid) == PICA_OK);
  CHECK(role == PICA_ROLE_PRODUCER && sid == 3);
  CHECK(pica_credit_at(&cat, &rec, 1, &role, &sid) == PICA_OK);
  CHECK(role == PICA_ROLE_WRITER && sid == 0);
  CHECK(pica_credit_at(&cat, &rec, 2, &role, &sid) == PICA_ERR_MISSING);

  /* the invented future frame is skippable, not an error */
  CHECK(pica_frame_is_known(0x00C8) == 0);
  CHECK(pica_frame_is_known(0x8001) == 1);
  CHECK(pica_frame_is_known(PICA_FRAME_ARTIST) == 1);
  {
    pica_frame_t f;
    uint8_t future[6];
    /* frame index 6 is the 0x00C8 frame (3 ARTIST + 2 CREDIT + LABEL) */
    CHECK(pica_frame_at(&cat, &rec, 6, &f) == PICA_OK);
    CHECK(f.id == 0x00C8 && f.size == 6);
    CHECK(pica_frame_bytes(&cat, &f, 0, future, 6) == PICA_OK);
    CHECK(memcmp(future, "FUTURE", 6) == 0);
    /* frame index 7 is the user-defined frame */
    CHECK(pica_frame_at(&cat, &rec, 7, &f) == PICA_OK);
    CHECK(f.id == 0x8001 && f.size == 10);
  }

  /* known fields AFTER the unknown frames are unchanged: the skip landed */
  CHECK(pica_label(&cat, &rec, &sid) == PICA_OK);
  CHECK(sid == 4);
  CHECK(pica_isrc(&cat, &rec, isrc) == PICA_OK);
  CHECK(memcmp(isrc, "CHSKR2500001", 12) == 0);

  /* ISRC sits after the unknown frames at index 8: the skip landed */
  {
    pica_frame_t f;
    CHECK(pica_frame_at(&cat, &rec, 8, &f) == PICA_OK);
    CHECK(f.id == PICA_FRAME_ISRC);
  }
  /* USER escape hatch: folded name + value at index 9 */
  {
    pica_frame_t f;
    CHECK(pica_frame_at(&cat, &rec, 9, &f) == PICA_OK);
    CHECK(f.id == PICA_FRAME_USER);
  }
  CHECK(pica_user_at(&cat, &rec, 0, buf, sizeof(buf), &blen, 0, 0, &vlen) ==
        PICA_ERR_SMALL);
  CHECK(blen == 9);
  CHECK(vlen == 10);
  {
    uint8_t name[16];
    uint8_t value[16];
    uint32_t nl;
    uint32_t vl;
    CHECK(pica_user_at(&cat, &rec, 0, name, sizeof(name), &nl, value,
                       sizeof(value), &vl) == PICA_OK);
    CHECK(nl == 9 && memcmp(name, "mood-note", 9) == 0);
    CHECK(vl == 10 && memcmp(value, "first take", 10) == 0);
  }
  CHECK(pica_user_at(&cat, &rec, 1, buf, sizeof(buf), &blen, buf,
                     sizeof(buf), &vlen) == PICA_ERR_MISSING);

  /* artist names resolve through the string table in order */
  {
    const char *want[3] = {"mara voss", "jonas feld", "aline roth"};
    uint16_t k;
    for (k = 0; k < 3; k++) {
      CHECK(pica_artist_at(&cat, &rec, k, &sid) == PICA_OK);
      CHECK(pica_string_fold(&cat, sid, buf, sizeof(buf), &blen) ==
            PICA_OK);
      CHECK(blen == (uint32_t)strlen(want[k]));
      CHECK(memcmp(buf, want[k], blen) == 0);
    }
  }

  if (g_fail == 0) {
    printf("PASS forward-frames: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL forward-frames: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
