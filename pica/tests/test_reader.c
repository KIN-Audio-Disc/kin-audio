/* test_reader.c — gate `reader-core`.
 *
 * Claims (from include/pica/pica.h and docs/CATALOG.md):
 *  - the reader opens a well-formed image (magic/version/CRC/sections);
 *  - fixed-core fields decode exactly;
 *  - typed accessors (ARTIST/LABEL/RELEASED/ISRC/TAGS/strings) resolve;
 *  - a record without a TAGS frame reads as all-zero bits;
 *  - corrupt magic/version/CRC and out-of-range indexes are rejected.
 *
 * The image is built in RAM by local emit helpers and bound through a
 * RAM-backed block-device vtable. This test never touches a file.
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

static uint32_t ram_erase_size(void *ctx) {
  (void)ctx;
  return 4096;
}

static int ram_write(void *ctx, uint32_t addr, const uint8_t *in,
                     uint32_t len) {
  (void)ctx;
  (void)addr;
  (void)in;
  (void)len;
  return -1;
}

static int ram_erase(void *ctx, uint32_t addr, uint32_t len) {
  (void)ctx;
  (void)addr;
  (void)len;
  return -1;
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

/* ---- local image emitter (independent of the packer) ---- */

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

static void put_folded(uint32_t *at, const char *s) {
  uint32_t n = (uint32_t)strlen(s);
  put8(at, (uint8_t)n);
  putn(at, s, n);
}

static void put_string(uint32_t *at, const char *canon, const char *fold) {
  uint32_t n = (uint32_t)strlen(canon);
  uint32_t m = (uint32_t)strlen(fold);
  put16(at, (uint16_t)n);
  putn(at, canon, n);
  put16(at, (uint16_t)m);
  putn(at, fold, m);
}

/* Image: vocab [rock, pop], roles [PRODUCER, WRITER],
 * strings [Night Signals, Mara Voss, Jonas Feld, Spike Records],
 * record 0 (id 7, 5 frames), record 1 (id 9, bare). */
static void build_image(void) {
  uint32_t at = 0;
  uint32_t vocab_off, roles_off, strings_off, records_off, total;
  uint32_t i;

  /* header with zeroed CRC for now */
  putn(&at, "PICA", 4);
  put16(&at, 3);   /* version */
  put16(&at, 48);  /* header_size */
  put16(&at, 2);   /* vocab_count */
  put16(&at, 2);   /* role_count */
  put32(&at, 4);   /* string_count */
  put32(&at, 2);   /* record_count */
  vocab_off = at;  /* == 48 */
  put32(&at, 0);   /* vocab_off placeholder */
  put32(&at, 0);   /* roles_off placeholder */
  put32(&at, 0);   /* strings_off placeholder */
  put32(&at, 0);   /* records_off placeholder */
  put32(&at, 0);   /* total_size placeholder */
  put16(&at, 0);   /* flags */
  put16(&at, 0);   /* reserved */
  put32(&at, 0);   /* header_crc placeholder */

  roles_off = 0;
  strings_off = 0;
  records_off = 0;

  /* vocabulary */
  vocab_off = at;
  put16(&at, 2);
  put_folded(&at, "rock");
  put_folded(&at, "pop");

  roles_off = at;
  put16(&at, 2);
  put_folded(&at, "PRODUCER");
  put_folded(&at, "WRITER");

  strings_off = at;
  put32(&at, 4);
  put_string(&at, "Night Signals", "night signals");
  put_string(&at, "Mara Voss", "mara voss");
  put_string(&at, "Jonas Feld", "jonas feld");
  put_string(&at, "Spike Records", "spike records");

  records_off = at;
  /* record 0 core: id 7, title 0, line 1, track 3, dur 200, album 1,
   * artist 11, art 0, audio 0, 5 frames */
  put32(&at, 7);
  put32(&at, 0);
  put32(&at, 1);
  put16(&at, 3);
  put32(&at, 200);
  put32(&at, 1);
  put32(&at, 11);
  put32(&at, 0);
  put32(&at, 0);
  put16(&at, 5);
  /* ARTIST sid 2 */
  put16(&at, 0x0001);
  put16(&at, 4);
  put32(&at, 2);
  /* LABEL sid 3 */
  put16(&at, 0x0003);
  put16(&at, 4);
  put32(&at, 3);
  /* RELEASED 2025-03-14 */
  put16(&at, 0x0004);
  put16(&at, 4);
  put16(&at, 2025);
  put8(&at, 3);
  put8(&at, 14);
  /* ISRC */
  put16(&at, 0x0005);
  put16(&at, 12);
  putn(&at, "CHSKR2500001", 12);
  /* TAGS: bit 0 (rock) */
  put16(&at, 0x0007);
  put16(&at, 1);
  put8(&at, 0x01);
  /* record 1 core: id 9, bare */
  put32(&at, 9);
  put32(&at, 0);
  put32(&at, 1);
  put16(&at, 1);
  put32(&at, 180);
  put32(&at, 1);
  put32(&at, 11);
  put32(&at, 0);
  put32(&at, 0);
  put16(&at, 0);

  total = at;
  /* fix offsets */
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

static pica_io_t g_io;
static ram_t g_ram;
static pica_cat_t g_cat;

static void bind(void) {
  g_ram.base = g_img;
  g_ram.len = g_len;
  g_io.read = ram_read;
  g_io.write = ram_write;
  g_io.erase = ram_erase;
  g_io.capacity = ram_capacity;
  g_io.erase_size = ram_erase_size;
  g_io.ctx = &g_ram;
}

int main(void) {
  pica_rec_t rec;
  pica_rec_t rec1;
  uint8_t buf[64];
  uint32_t out_len;
  uint32_t sid;
  uint16_t y;
  uint8_t mo;
  uint8_t dy;
  uint8_t isrc[12];
  int set;

  build_image();
  bind();

  CHECK(pica_open(&g_io, 0, &g_cat) == PICA_OK);
  CHECK(g_cat.vocab_count == 2);
  CHECK(g_cat.role_count == 2);
  CHECK(g_cat.string_count == 4);
  CHECK(g_cat.record_count == 2);
  CHECK(g_cat.total_size == g_len);
  CHECK(pica_tags_len(&g_cat) == 1);
  CHECK(pica_vocab_bytes(&g_cat) > 0);
  CHECK(pica_roles_bytes(&g_cat) > 0);
  CHECK(pica_strings_bytes(&g_cat) > 0);
  CHECK(pica_records_bytes(&g_cat) ==
        g_len - g_cat.records_off);

  /* fixed core of record 0 */
  CHECK(pica_record_at(&g_cat, 0, &rec) == PICA_OK);
  CHECK(rec.id == 7);
  CHECK(rec.title_sid == 0);
  CHECK(rec.line_sid == 1);
  CHECK(rec.track_no == 3);
  CHECK(rec.duration_s == 200);
  CHECK(rec.album_id == 1);
  CHECK(rec.artist_id == 11);
  CHECK(rec.frame_count == 5);

  /* ARTIST single, LABEL, RELEASED, ISRC */
  CHECK(pica_artist_at(&g_cat, &rec, 0, &sid) == PICA_OK);
  CHECK(sid == 2);
  CHECK(pica_artist_at(&g_cat, &rec, 1, &sid) == PICA_ERR_MISSING);
  CHECK(pica_label(&g_cat, &rec, &sid) == PICA_OK);
  CHECK(sid == 3);
  CHECK(pica_released(&g_cat, &rec, &y, &mo, &dy) == PICA_OK);
  CHECK(y == 2025 && mo == 3 && dy == 14);
  CHECK(pica_isrc(&g_cat, &rec, isrc) == PICA_OK);
  CHECK(memcmp(isrc, "CHSKR2500001", 12) == 0);

  /* TAGS: rock set, pop clear */
  CHECK(pica_tag_bit(&g_cat, &rec, 0, &set) == PICA_OK);
  CHECK(set == 1);
  CHECK(pica_tag_bit(&g_cat, &rec, 1, &set) == PICA_OK);
  CHECK(set == 0);
  CHECK(pica_tag_bit(&g_cat, &rec, 2, &set) == PICA_ERR_BOUNDS);

  /* strings: fold + canon */
  CHECK(pica_string_fold(&g_cat, 0, buf, sizeof(buf), &out_len) ==
        PICA_OK);
  CHECK(out_len == 13);
  CHECK(memcmp(buf, "night signals", 13) == 0);
  CHECK(pica_string_canon(&g_cat, 2, buf, sizeof(buf), &out_len) ==
        PICA_OK);
  CHECK(out_len == 10);
  CHECK(memcmp(buf, "Jonas Feld", 10) == 0);
  CHECK(pica_string_fold(&g_cat, 0, buf, 4, &out_len) == PICA_ERR_SMALL);
  CHECK(out_len == 13);
  CHECK(pica_string_fold(&g_cat, 99, buf, sizeof(buf), &out_len) ==
        PICA_ERR_BOUNDS);

  /* vocabulary + roles */
  CHECK(pica_vocab_name(&g_cat, 0, buf, sizeof(buf), &out_len) ==
        PICA_OK);
  CHECK(out_len == 4 && memcmp(buf, "rock", 4) == 0);
  CHECK(pica_vocab_name(&g_cat, 1, buf, sizeof(buf), &out_len) ==
        PICA_OK);
  CHECK(out_len == 3 && memcmp(buf, "pop", 3) == 0);
  CHECK(pica_role_name(&g_cat, 0, buf, sizeof(buf), &out_len) == PICA_OK);
  CHECK(out_len == 8 && memcmp(buf, "PRODUCER", 8) == 0);
  CHECK(pica_role_name(&g_cat, 1, buf, sizeof(buf), &out_len) == PICA_OK);
  CHECK(out_len == 6 && memcmp(buf, "WRITER", 6) == 0);

  /* bare record: no tags reads as all-zero, singletons missing */
  CHECK(pica_record_at(&g_cat, 1, &rec1) == PICA_OK);
  CHECK(rec1.id == 9 && rec1.frame_count == 0);
  CHECK(pica_tag_bit(&g_cat, &rec1, 0, &set) == PICA_OK);
  CHECK(set == 0);
  CHECK(pica_label(&g_cat, &rec1, &sid) == PICA_ERR_MISSING);
  CHECK(pica_isrc(&g_cat, &rec1, isrc) == PICA_ERR_MISSING);

  /* record walk: end of record 0 is the start of record 1's core */
  CHECK(pica_record_end(&rec, &g_cat) != 0);

  /* rejects */
  CHECK(pica_record_at(&g_cat, 2, &rec) == PICA_ERR_BOUNDS);
  {
    uint8_t saved = g_img[0];
    pica_cat_t bad;
    g_img[0] = 'X';
    bind();
    CHECK(pica_open(&g_io, 0, &bad) == PICA_ERR_MAGIC);
    g_img[0] = saved;
    bind();
  }
  {
    uint8_t saved = g_img[4];
    pica_cat_t bad;
    g_img[4] = 2; /* version 2 (old v2 pack) */
    /* re-CRC so the failure is the version, not the checksum */
    {
      uint32_t crc = pica_crc32(g_img, 44);
      g_img[44] = (uint8_t)(crc & 0xFF);
      g_img[45] = (uint8_t)((crc >> 8) & 0xFF);
      g_img[46] = (uint8_t)((crc >> 16) & 0xFF);
      g_img[47] = (uint8_t)(crc >> 24);
    }
    bind();
    CHECK(pica_open(&g_io, 0, &bad) == PICA_ERR_VERSION);
    g_img[4] = saved;
    build_image();
    bind();
    CHECK(pica_open(&g_io, 0, &bad) == PICA_OK);
  }
  {
    pica_cat_t bad;
    g_img[44] ^= 0xFF;
    bind();
    CHECK(pica_open(&g_io, 0, &bad) == PICA_ERR_CRC);
    g_img[44] ^= 0xFF;
    bind();
    CHECK(pica_open(&g_io, 0, &bad) == PICA_OK);
  }

  if (g_fail == 0) {
    printf("PASS reader-core: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL reader-core: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
