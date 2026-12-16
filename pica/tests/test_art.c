/* test_art.c — gate `test_art`.
 *
 * Claims (include/pica/pica.h, the release-art block; CATALOG.md §7.5, §13;
 * docs/CATALOG.md §13):
 *  - art is addressed per RELEASE: a table of one entry per release, two
 *    artefacts each — MEDALLION and TILE — and RECORDS carry none of it;
 *  - PICA_OK copies exactly `2*w*h` bytes of u16 LE RGB444 and reports the
 *    stored w/h/fmt;
 *  - `out == NULL && cap == 0` is a size query: geometry written, not one
 *    pixel byte;
 *  - a cap smaller than `2*w*h` is PICA_ERR_SMALL with the geometry still
 *    written, so the caller can size the buffer and retry;
 *  - a release with no entry refuses with PICA_ERR_MISSING;
 *  - a descriptor that disagrees with itself (size != 2*w*h, zero edge,
 *    wrong format, non-zero reserved) refuses with PICA_ERR_CRC;
 *  - a payload outside the art section refuses with PICA_ERR_BOUNDS;
 *  - MISSING / CRC / BOUNDS write NOT ONE BYTE and zero the geometry;
 *  - ARG zeroes the geometry too, including for a NULL catalogue — the one
 *    case that cannot is a NULL geometry out-pointer, where there is nothing
 *    to write to (include/pica/pica.h, the release-art block);
 *  - the two sizes differ in BOTH dimensions (176x176 vs 52x52), the TILE is
 *    not a crop of the MEDALLION, and no stored channel exceeds 4 bits;
 *  - an image with no art section still opens, and a legacy THUMB frame id
 *    (0x0009) is no longer a known frame.
 *
 * RAM-backed vtable only; no files. Every "no byte written" claim is checked
 * against a sentinel-filled buffer, never against a zero-filled one.
 */
#include <stdio.h>
#include <string.h>

#include "pica/pica.h"

#define IMG_CAP (96u * 1024u)
#define SENTINEL 0xA5
#define MED_PX 176u
#define TILE_PX 52u
#define MED_BYTES (2u * MED_PX * MED_PX)  /* 61952 */
#define TILE_BYTES (2u * TILE_PX * TILE_PX) /* 5408 */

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

/* ---- image builder (little-endian, byte by byte) ---- */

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

static void put32_at(uint32_t off, uint32_t v) {
  g_img[off] = (uint8_t)(v & 0xFF);
  g_img[off + 1] = (uint8_t)((v >> 8) & 0xFF);
  g_img[off + 2] = (uint8_t)((v >> 16) & 0xFF);
  g_img[off + 3] = (uint8_t)(v >> 24);
}

/* One release's art in the synthetic image. `*_size_delta` and
 * `med_off_delta` poison one descriptor on purpose; the payload actually
 * written is always the honest `2*w*h`. */
typedef struct art_spec {
  uint32_t release_id;
  uint16_t med_w, med_h;
  uint16_t tile_w, tile_h;
  uint16_t med_fmt, tile_fmt;
  uint16_t med_rsv;
  int32_t med_size_delta;
  int32_t med_off_delta;
} art_spec_t;

#define MAX_ART 4
static art_spec_t g_spec[MAX_ART];
static uint32_t g_nart;

/* The stored pixel at index `i` of artefact `kind` for release slot `slot`.
 * Distinct per kind so "the tile is a copy of the medallion" cannot pass by
 * accident, and every channel stays inside 4 bits. */
static uint16_t pattern_px(uint32_t slot, uint32_t kind, uint32_t i) {
  uint32_t v = (i * 7u) + 0x123u + (kind * 0x40u) + (slot * 0x11u);
  return (uint16_t)(v & 0x0FFFu);
}

static void fill_pattern(uint32_t at, uint32_t slot, uint32_t kind,
                         uint32_t npx) {
  uint32_t i;
  for (i = 0; i < npx; i++) {
    put16(&at, pattern_px(slot, kind, i));
  }
}

static uint32_t begin_image(uint32_t nrec) {
  uint32_t at = 0;
  put32(&at, 0); /* magic, corrected below */
  g_img[0] = 'P';
  g_img[1] = 'I';
  g_img[2] = 'C';
  g_img[3] = 'A';
  put16(&at, 2);    /* version */
  put16(&at, 48);   /* header_size */
  put16(&at, 0);    /* vocab_count */
  put16(&at, 0);    /* role_count */
  put32(&at, 1);    /* string_count */
  put32(&at, nrec); /* record_count */
  put32(&at, 0);    /* vocab_off, patched */
  put32(&at, 0);    /* roles_off, patched */
  put32(&at, 0);    /* strings_off, patched */
  put32(&at, 0);    /* records_off, patched */
  put32(&at, 0);    /* total_size, patched */
  put16(&at, 0);    /* flags */
  put16(&at, 0);    /* reserved */
  put32(&at, 0);    /* header_crc, patched */
  return at;        /* 48 */
}

static void put_core(uint32_t *at, uint32_t id, uint32_t album) {
  put32(at, id);
  put32(at, 0);     /* title_sid */
  put32(at, 0);     /* line_sid */
  put16(at, 1);     /* track_no */
  put32(at, 100);   /* duration_s */
  put32(at, album); /* album_id */
  put32(at, 1);     /* artist_id */
  put32(at, 0);     /* art_asset: the core holds no art (§6) */
  put32(at, 0);     /* audio_asset */
  put16(at, 0);     /* frame_count: every record in this test is artless */
}

static void finish_image(uint32_t strings_off, uint32_t records_off,
                         uint32_t total) {
  uint32_t crc;
  uint32_t i;
  put32_at(20, 48); /* vocab_off */
  put32_at(24, 50); /* roles_off */
  put32_at(28, strings_off);
  put32_at(32, records_off);
  put32_at(36, total);
  crc = pica_crc32(g_img, 44);
  put32_at(44, crc);
  for (i = total; i < IMG_CAP; i++) {
    g_img[i] = 0;
  }
  g_len = total;
}

static uint32_t put_tables(uint32_t at, uint32_t *strings_off) {
  put16(&at, 0); /* vocabulary count */
  put16(&at, 0); /* role count */
  *strings_off = at;
  put32(&at, 1); /* string_count */
  put16(&at, 1);
  put8(&at, 'x');
  put16(&at, 1);
  put8(&at, 'x');
  return at;
}

/* Build: header, tables, [art table + payload area], `nrec` artless records.
 * With g_nart == 0 the art section is absent entirely (a pre-amendment
 * shaped image: string table then records, no gap). */
static void build_image(uint32_t nrec) {
  uint32_t at = begin_image(nrec);
  uint32_t strings_off;
  uint32_t records_off;
  uint32_t payload_off;
  uint32_t i;
  uint32_t off;

  at = put_tables(at, &strings_off);
  payload_off = at + 4u + (g_nart * PICA_ART_ENTRY_SIZE);
  off = payload_off;

  if (g_nart != 0) {
    put32(&at, g_nart);
    for (i = 0; i < g_nart; i++) {
      art_spec_t *s = &g_spec[i];
      uint32_t med_need = 2u * (uint32_t)s->med_w * (uint32_t)s->med_h;
      uint32_t tile_need = 2u * (uint32_t)s->tile_w * (uint32_t)s->tile_h;
      put32(&at, s->release_id);
      /* MEDALLION descriptor */
      put32(&at, (uint32_t)((int32_t)off + s->med_off_delta));
      put32(&at, (uint32_t)((int32_t)med_need + s->med_size_delta));
      put16(&at, s->med_w);
      put16(&at, s->med_h);
      put16(&at, s->med_fmt);
      put16(&at, s->med_rsv);
      /* TILE descriptor: honest, at its own payload offset */
      put32(&at, off + med_need);
      put32(&at, tile_need);
      put16(&at, s->tile_w);
      put16(&at, s->tile_h);
      put16(&at, s->tile_fmt);
      put16(&at, 0);
      off += med_need + tile_need;
    }
    CHECK(at == payload_off); /* the table is exactly as long as computed */
    for (i = 0; i < g_nart; i++) {
      art_spec_t *s = &g_spec[i];
      uint32_t npx = (uint32_t)s->med_w * (uint32_t)s->med_h;
      if (s->med_off_delta == 0 && s->med_w != 0 && s->med_h != 0) {
        fill_pattern(at, i, PICA_ART_MEDALLION, npx);
      }
      at += 2u * npx;
      npx = (uint32_t)s->tile_w * (uint32_t)s->tile_h;
      fill_pattern(at, i, PICA_ART_TILE, npx);
      at += 2u * npx;
    }
    CHECK(at == off); /* the payload area is exactly as long as computed */
    at = off;
  }

  records_off = at;
  for (i = 0; i < nrec; i++) {
    put_core(&at, 100u + i, 1u);
  }
  finish_image(strings_off, records_off, at);
}

/* Expected payload bytes, computed independently of the builder. */
static void want_payload(uint8_t *out, uint32_t slot, uint32_t kind,
                         uint32_t npx) {
  uint32_t i;
  for (i = 0; i < npx; i++) {
    uint16_t v = pattern_px(slot, kind, i);
    out[2u * i] = (uint8_t)(v & 0xFF);
    out[2u * i + 1] = (uint8_t)(v >> 8);
  }
}

static void banner(const char *name) {
  printf("test_art: %s\n", name);
}

int main(void) {
  pica_io_t io;
  ram_t ram;
  pica_cat_t cat;
  pica_rec_t rec;
  uint8_t buf[MED_BYTES + 8];
  uint8_t want[MED_BYTES + 8];
  uint16_t w;
  uint16_t h;
  uint16_t fmt;
  uint32_t i;
  int rc;

  memset(&ram, 0, sizeof(ram));
  ram.base = g_img;
  io.read = ram_read;
  io.write = 0;
  io.erase = 0;
  io.capacity = ram_capacity;
  io.erase_size = 0;
  io.ctx = &ram;

  /* --- 1. the real image: one release, 176x176 medallion + 52x52 tile --- */
  banner("copy: 176x176 MEDALLION and 52x52 TILE, geometry reported");
  g_nart = 1;
  memset(&g_spec[0], 0, sizeof(g_spec[0]));
  g_spec[0].release_id = 1;
  g_spec[0].med_w = MED_PX;
  g_spec[0].med_h = MED_PX;
  g_spec[0].tile_w = TILE_PX;
  g_spec[0].tile_h = TILE_PX;
  g_spec[0].med_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].tile_fmt = PICA_ART_FMT_RGB444;
  build_image(2);
  ram.len = g_len;
  rc = pica_open(&io, 0, &cat);
  CHECK(rc == PICA_OK);
  CHECK(cat.art_count == 1);
  CHECK(cat.art_off != 0);
  CHECK(pica_art_bytes(&cat) != 0);
  /* the art section sits between the string table and the records */
  CHECK(cat.art_off == cat.strings_off + pica_strings_bytes(&cat));
  CHECK(cat.art_off + pica_art_bytes(&cat) == cat.records_off);

  /* records carry no art and no frames at all */
  CHECK(pica_record_at(&cat, 0, &rec) == PICA_OK);
  CHECK(rec.frame_count == 0);
  CHECK(rec.art_asset == 0);
  CHECK(pica_record_at(&cat, 1, &rec) == PICA_OK);
  CHECK(rec.frame_count == 0);
  CHECK(rec.album_id == 1);
  /* 0x0009 is no longer a registered frame id */
  CHECK(pica_frame_is_known((uint16_t)0x0009) == 0);
  CHECK(pica_frame_is_known((uint16_t)0x0008) == 1);

  /* --- 2. the size query: NULL buffer, cap 0 --- */
  banner("query: out == NULL && cap == 0 -> geometry, not one byte");
  memset(buf, SENTINEL, sizeof(buf));
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, 0, 0u, &w, &h, &fmt);
  CHECK(rc == PICA_OK);
  CHECK(w == MED_PX && h == MED_PX);
  CHECK(fmt == PICA_ART_FMT_RGB444);
  CHECK(buf[0] == SENTINEL);
  w = 0;
  h = 0;
  rc = pica_release_art_at(&cat, 1, PICA_ART_TILE, 0, 0u, &w, &h, &fmt);
  CHECK(rc == PICA_OK);
  CHECK(w == TILE_PX && h == TILE_PX);
  CHECK(fmt == PICA_ART_FMT_RGB444);

  /* --- 3. the two sizes differ in BOTH dimensions --- */
  banner("geometry: TILE and MEDALLION differ in width and height");
  {
    uint16_t mw, mh, tw, th, mf, tf;
    CHECK(pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, 0, 0u,
                              &mw, &mh, &mf) == PICA_OK);
    CHECK(pica_release_art_at(&cat, 1, PICA_ART_TILE, 0, 0u,
                              &tw, &th, &tf) == PICA_OK);
    CHECK(mw != tw);
    CHECK(mh != th);
    CHECK(mw == 176 && mh == 176);
    CHECK(tw == 52 && th == 52);
  }

  /* --- 4. cap too small: SMALL, geometry STILL written, no byte --- */
  banner("refusal: cap too small -> PICA_ERR_SMALL, geometry written");
  memset(buf, SENTINEL, sizeof(buf));
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, MED_BYTES - 1u,
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_SMALL);
  CHECK(w == MED_PX && h == MED_PX);
  CHECK(fmt == PICA_ART_FMT_RGB444);
  for (i = 0; i < 64u; i++) {
    CHECK(buf[i] == SENTINEL);
  }
  /* the retry with the reported geometry succeeds */
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, MED_BYTES,
                           &w, &h, &fmt);
  CHECK(rc == PICA_OK);
  CHECK(w == MED_PX && h == MED_PX);

  /* --- 5. the copy path: exact bytes, RGB444, no crop of the other --- */
  banner("copy: MEDALLION bytes exact, every channel inside 4 bits");
  memset(buf, SENTINEL, sizeof(buf));
  memset(want, 0, sizeof(want));
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_OK);
  CHECK(w == MED_PX && h == MED_PX);
  want_payload(want, 0, PICA_ART_MEDALLION, MED_PX * MED_PX);
  CHECK(memcmp(buf, want, MED_BYTES) == 0);
  CHECK(buf[MED_BYTES] == SENTINEL); /* nothing past 2*w*h */
  {
    uint32_t bad = 0;
    for (i = 0; i < MED_PX * MED_PX; i++) {
      uint16_t v =
          (uint16_t)(buf[2u * i] | ((uint16_t)buf[2u * i + 1] << 8));
      if (v > 0x0FFFu) {
        bad++;
      }
    }
    CHECK(bad == 0); /* RGB444: no channel wider than 4 bits */
  }

  banner("copy: TILE bytes exact, and the tile is not a crop of the medallion");
  {
    uint8_t tbuf[TILE_BYTES];
    uint8_t twant[TILE_BYTES];
    memset(tbuf, SENTINEL, sizeof(tbuf));
    memset(twant, 0, sizeof(twant));
    rc = pica_release_art_at(&cat, 1, PICA_ART_TILE, tbuf, sizeof(tbuf),
                             &w, &h, &fmt);
    CHECK(rc == PICA_OK);
    CHECK(w == TILE_PX && h == TILE_PX);
    CHECK(fmt == PICA_ART_FMT_RGB444);
    want_payload(twant, 0, PICA_ART_TILE, TILE_PX * TILE_PX);
    CHECK(memcmp(tbuf, twant, TILE_BYTES) == 0);
    /* A crop of the medallion would be a run of the medallion's own bytes,
     * in the same order. It is not: kind is part of the pixel pattern. */
    CHECK(memcmp(tbuf, buf, TILE_BYTES) != 0);
    {
      uint32_t bad = 0;
      for (i = 0; i < TILE_PX * TILE_PX; i++) {
        uint16_t v =
            (uint16_t)(tbuf[2u * i] | ((uint16_t)tbuf[2u * i + 1] << 8));
        if (v > 0x0FFFu) {
          bad++;
        }
      }
      CHECK(bad == 0);
    }
  }

  /* --- 6. a release with no entry: MISSING, geometry 0, no byte --- */
  banner("refusal: release with no art entry -> PICA_ERR_MISSING");
  memset(buf, SENTINEL, sizeof(buf));
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 2, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_MISSING);
  CHECK(w == 0 && h == 0 && fmt == 0);
  for (i = 0; i < 32u; i++) {
    CHECK(buf[i] == SENTINEL);
  }
  /* a lookup past the last release takes the ascending early exit */
  CHECK(pica_release_art_at(&cat, 999, PICA_ART_TILE, buf, sizeof(buf),
                            &w, &h, &fmt) == PICA_ERR_MISSING);
  CHECK(w == 0 && h == 0 && fmt == 0);
  /* the size query refuses the same way */
  CHECK(pica_release_art_at(&cat, 2, PICA_ART_TILE, 0, 0u, &w, &h, &fmt) ==
        PICA_ERR_MISSING);
  CHECK(w == 0 && h == 0 && fmt == 0);

  /* --- 7. descriptor disagrees with itself: CRC --- */
  banner("refusal: size != 2*w*h -> PICA_ERR_CRC");
  g_nart = 1;
  memset(&g_spec[0], 0, sizeof(g_spec[0]));
  g_spec[0].release_id = 1;
  g_spec[0].med_w = 4;
  g_spec[0].med_h = 4;
  g_spec[0].tile_w = 2;
  g_spec[0].tile_h = 2;
  g_spec[0].med_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].tile_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].med_size_delta = 2; /* claims 34 bytes for a 32-byte picture */
  build_image(1);
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  memset(buf, SENTINEL, sizeof(buf));
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_CRC);
  CHECK(w == 0 && h == 0 && fmt == 0);
  for (i = 0; i < 32u; i++) {
    CHECK(buf[i] == SENTINEL);
  }
  /* a small cap must not turn a corrupt descriptor into a size report */
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, 1u, &w, &h,
                           &fmt);
  CHECK(rc == PICA_ERR_CRC);
  CHECK(w == 0 && h == 0 && fmt == 0);
  /* the honest TILE in the same entry still reads */
  CHECK(pica_release_art_at(&cat, 1, PICA_ART_TILE, buf, sizeof(buf),
                            &w, &h, &fmt) == PICA_OK);
  CHECK(w == 2 && h == 2);

  banner("refusal: zero edge -> PICA_ERR_CRC");
  memset(&g_spec[0], 0, sizeof(g_spec[0]));
  g_spec[0].release_id = 1;
  g_spec[0].med_w = 0;
  g_spec[0].med_h = 0;
  g_spec[0].tile_w = 2;
  g_spec[0].tile_h = 2;
  g_spec[0].med_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].tile_fmt = PICA_ART_FMT_RGB444;
  build_image(1);
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  memset(buf, SENTINEL, sizeof(buf));
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_CRC);
  CHECK(w == 0 && h == 0 && fmt == 0);
  for (i = 0; i < 32u; i++) {
    CHECK(buf[i] == SENTINEL);
  }

  banner("refusal: format is not RGB444 -> PICA_ERR_CRC");
  memset(&g_spec[0], 0, sizeof(g_spec[0]));
  g_spec[0].release_id = 1;
  g_spec[0].med_w = 2;
  g_spec[0].med_h = 2;
  g_spec[0].tile_w = 1;
  g_spec[0].tile_h = 1;
  g_spec[0].med_fmt = 2; /* not PICA_ART_FMT_RGB444 */
  g_spec[0].tile_fmt = PICA_ART_FMT_RGB444;
  build_image(1);
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_CRC);
  CHECK(w == 0 && h == 0 && fmt == 0);

  banner("refusal: reserved != 0 -> PICA_ERR_CRC");
  memset(&g_spec[0], 0, sizeof(g_spec[0]));
  g_spec[0].release_id = 1;
  g_spec[0].med_w = 2;
  g_spec[0].med_h = 2;
  g_spec[0].tile_w = 1;
  g_spec[0].tile_h = 1;
  g_spec[0].med_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].tile_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].med_rsv = 1;
  build_image(1);
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_CRC);
  CHECK(w == 0 && h == 0 && fmt == 0);

  /* --- 8. payload outside the art section: BOUNDS --- */
  banner("refusal: payload before the art payload area -> PICA_ERR_BOUNDS");
  memset(&g_spec[0], 0, sizeof(g_spec[0]));
  g_spec[0].release_id = 1;
  g_spec[0].med_w = 2;
  g_spec[0].med_h = 2;
  g_spec[0].tile_w = 1;
  g_spec[0].tile_h = 1;
  g_spec[0].med_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].tile_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].med_off_delta = -1; /* points into the table, not the payloads */
  build_image(1);
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  memset(buf, SENTINEL, sizeof(buf));
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_BOUNDS);
  CHECK(w == 0 && h == 0 && fmt == 0);
  for (i = 0; i < 32u; i++) {
    CHECK(buf[i] == SENTINEL);
  }

  banner("refusal: payload past the record section -> PICA_ERR_BOUNDS");
  memset(&g_spec[0], 0, sizeof(g_spec[0]));
  g_spec[0].release_id = 1;
  g_spec[0].med_w = 2;
  g_spec[0].med_h = 2;
  g_spec[0].tile_w = 1;
  g_spec[0].tile_h = 1;
  g_spec[0].med_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].tile_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].med_off_delta = 4096; /* far past the end of the image */
  build_image(1);
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_BOUNDS);
  CHECK(w == 0 && h == 0 && fmt == 0);

  /* --- 9. an image with no art section at all --- */
  banner("compat: image with no art section opens, every lookup MISSING");
  g_nart = 0;
  build_image(2);
  ram.len = g_len;
  rc = pica_open(&io, 0, &cat);
  CHECK(rc == PICA_OK);
  CHECK(cat.art_off == 0);
  CHECK(cat.art_count == 0);
  CHECK(pica_art_bytes(&cat) == 0);
  CHECK(cat.records_off == cat.strings_off + pica_strings_bytes(&cat));
  memset(buf, SENTINEL, sizeof(buf));
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  rc = pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf),
                           &w, &h, &fmt);
  CHECK(rc == PICA_ERR_MISSING);
  CHECK(w == 0 && h == 0 && fmt == 0);
  for (i = 0; i < 32u; i++) {
    CHECK(buf[i] == SENTINEL);
  }
  /* and the records still walk */
  CHECK(pica_record_at(&cat, 1, &rec) == PICA_OK);
  CHECK(rec.id == 101);

  /* --- 10. argument errors --- */
  banner("refusal: NULL out / kind out of range / writer without buffer");
  g_nart = 1;
  memset(&g_spec[0], 0, sizeof(g_spec[0]));
  g_spec[0].release_id = 1;
  g_spec[0].med_w = 2;
  g_spec[0].med_h = 2;
  g_spec[0].tile_w = 1;
  g_spec[0].tile_h = 1;
  g_spec[0].med_fmt = PICA_ART_FMT_RGB444;
  g_spec[0].tile_fmt = PICA_ART_FMT_RGB444;
  build_image(1);
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  /* A NULL catalogue still zeroes the geometry. src/art.c:136-143 zeroes
   * BEFORE it looks at `cat`, so a caller never keeps the previous picture
   * size after a refusal. Asserting the out-params, not just the code, is the
   * whole point: the return code alone cannot tell the two orderings apart. */
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  CHECK(pica_release_art_at(0, 1, PICA_ART_MEDALLION, buf, sizeof(buf), &w,
                            &h, &fmt) == PICA_ERR_ARG);
  CHECK(w == 0 && h == 0 && fmt == 0);
  /* The exception: a NULL geometry OUT-pointer is the one case the function
   * cannot zero. It returns before touching anything, so the pointers it WAS
   * given are left exactly as the caller left them. */
  h = 0xEE;
  fmt = 0xEE;
  CHECK(pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf), 0,
                            &h, &fmt) == PICA_ERR_ARG);
  CHECK(h == 0xEE && fmt == 0xEE);
  w = 0xEE;
  fmt = 0xEE;
  CHECK(pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf), &w,
                            0, &fmt) == PICA_ERR_ARG);
  CHECK(w == 0xEE && fmt == 0xEE);
  w = 0xEE;
  h = 0xEE;
  CHECK(pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, buf, sizeof(buf), &w,
                            &h, 0) == PICA_ERR_ARG);
  CHECK(w == 0xEE && h == 0xEE);
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  CHECK(pica_release_art_at(&cat, 1, PICA_ART_KIND_COUNT, buf, sizeof(buf),
                            &w, &h, &fmt) == PICA_ERR_ARG);
  CHECK(w == 0 && h == 0 && fmt == 0); /* geometry zeroed, nothing read */
  /* a NULL buffer with a non-zero cap is a caller bug, not a size query */
  w = 0xEE;
  h = 0xEE;
  fmt = 0xEE;
  CHECK(pica_release_art_at(&cat, 1, PICA_ART_MEDALLION, 0, 8u, &w, &h,
                            &fmt) == PICA_ERR_ARG);
  CHECK(w == 0 && h == 0 && fmt == 0);

  printf("test_art: %d check(s), %d failure(s)\n", g_count, g_fail);
  if (g_fail == 0) {
    printf("test_art: outcomes named: OK (copy), OK (size query), "
           "SMALL (geometry written), MISSING, CRC (size/edge/format/"
           "reserved), BOUNDS (payload outside the art section), ARG\n");
    return 0;
  }
  return 1;
}
