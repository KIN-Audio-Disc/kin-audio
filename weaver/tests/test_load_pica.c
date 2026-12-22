/* test_load_pica.c — gate `test_load_pica`.
 *
 * Claims (include/weaver/weaver.h "pica-backed loaders", src/load_pica.c):
 *  - weaver_load_release fills the queue with every catalog record whose
 *    album_id matches, sorted by track_no — the catalog's own order is not
 *    relied on, and a record whose track numbers arrive out of order is
 *    sorted into place;
 *  - weaver_load_playlist fills in the caller's release order, each release
 *    sorted by track_no, and may name the same release twice;
 *  - a release with no record is WEAVER_ERR_MISSING; more tracks than
 *    WEAVER_CAPACITY is WEAVER_ERR_FULL; both leave the queue exactly as it
 *    was — nothing truncated, nothing silently dropped;
 *  - the loaders read the catalog through pica's public reader only
 *    (pica_record_at) and never touch a frame or a string: the image here
 *    carries frames on one record and weaver ignores them.
 *
 * The image is built in RAM by local emit helpers and bound through a
 * RAM-backed block-device vtable, exactly as pica/tests/test_reader.c does.
 * This test never touches a file and never runs the packer.
 */
#include <stdio.h>
#include <string.h>

#include "weaver/weaver.h"

#define IMG_CAP 8192

static uint8_t g_img[IMG_CAP];
static uint32_t g_len;

typedef struct {
  const uint8_t *base;
  uint32_t len;
  uint32_t budget;  /* device reads left; RAM_UNLIMITED = never fails */
  uint32_t reads;   /* device reads served, for the failure-budget test */
} ram_t;

#define RAM_UNLIMITED 0xFFFFFFFFu

static int ram_read(void *ctx, uint32_t addr, uint8_t *out, uint32_t len) {
  ram_t *r = (ram_t *)ctx;
  uint32_t i;
  if (addr > r->len || len > r->len || addr + len > r->len) {
    return -1;
  }
  /* A device that stops answering: this is how a fill-time IO failure is
   * reproduced without a faulty chip. */
  if (r->budget == 0u) {
    return -1;
  }
  if (r->budget != RAM_UNLIMITED) {
    r->budget--;
  }
  r->reads++;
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

#define CHECK(cond)                                                  \
  do {                                                               \
    g_count++;                                                       \
    if (!(cond)) {                                                   \
      g_fail++;                                                      \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
    }                                                                \
  } while (0)

/* ---- local image emitter (no packer, no second parser) ---- */

static void put16(uint32_t *at, uint16_t v) {
  g_img[*at] = (uint8_t)(v & 0xFFu);
  g_img[*at + 1] = (uint8_t)(v >> 8);
  *at += 2;
}

static void put32(uint32_t *at, uint32_t v) {
  g_img[*at] = (uint8_t)(v & 0xFFu);
  g_img[*at + 1] = (uint8_t)((v >> 8) & 0xFFu);
  g_img[*at + 2] = (uint8_t)((v >> 16) & 0xFFu);
  g_img[*at + 3] = (uint8_t)(v >> 24);
  *at += 4;
}

/* One 36-byte fixed core (pica/docs/CATALOG.md §6, format v3) plus `frames`
 * frames that weaver must ignore. */
static void put_record(uint32_t *at, uint32_t id, uint32_t album_id,
                       uint16_t track_no, uint16_t frames) {
  put32(at, id);        /* id, strictly increasing in the pack */
  put32(at, 0u);        /* title_sid */
  put32(at, 0u);        /* line_sid */
  put16(at, track_no);  /* track_no */
  put32(at, 180u);      /* duration_s */
  put32(at, album_id);  /* album_id */
  put32(at, 1u);        /* artist_id */
  put32(at, 0u);        /* art_asset */
  put32(at, 0u);        /* audio_asset */
  put16(at, frames);    /* frame_count */
}

/* A LABEL frame (id 0x0003, 4-byte sid payload) — the point is that it is
 * there and weaver never reads it. */
static void put_label_frame(uint32_t *at) {
  put16(at, 0x0003u);
  put16(at, 4u);
  put32(at, 0u);
}

/* The catalog, released across five albums and deliberately NOT in track
 * order inside each album:
 *
 *   rec 100  album 7   track 3
 *   rec 101  album 7   track 1
 *   rec 102  album 9   track 2
 *   rec 103  album 7   track 2   (one LABEL frame)
 *   rec 104  album 9   track 1
 *   rec 105  album 11  track 1
 *   rec 106  album 9   track 3
 *   rec 200..264  album 12, tracks 1..65  (one more than WEAVER_CAPACITY)
 *   rec 300..363  album 13, tracks 1..64  (exactly WEAVER_CAPACITY)
 */
static void build_image(void) {
  uint32_t at = 0;
  uint32_t vocab_off;
  uint32_t roles_off;
  uint32_t strings_off;
  uint32_t records_off;
  uint32_t total;
  uint32_t crc;
  uint32_t i;

  g_img[0] = 'P';
  g_img[1] = 'I';
  g_img[2] = 'C';
  g_img[3] = 'A';
  at = 4;
  /* pica/docs/CATALOG.md §2 and §11.1: the wire version is 3; a v2 image is
   * refused by pica_open with PICA_ERR_VERSION before any record is read. */
  put16(&at, PICA_VERSION); /* version */
  put16(&at, 48u); /* header_size */
  put16(&at, 0u);  /* vocab_count */
  put16(&at, 0u);  /* role_count */
  put32(&at, 0u);  /* string_count */
  put32(&at, 136u); /* record_count: 7 + 65 + 64 */
  vocab_off = 48u;
  roles_off = 50u;
  strings_off = 52u;
  records_off = 56u;
  put32(&at, vocab_off);
  put32(&at, roles_off);
  put32(&at, strings_off);
  put32(&at, records_off);
  total = 0; /* patched below */
  put32(&at, total);
  put16(&at, 0u); /* flags */
  put16(&at, 0u); /* reserved */
  put32(&at, 0u); /* header_crc, patched below */

  at = vocab_off;
  put16(&at, 0u); /* vocabulary table: count 0 */
  at = roles_off;
  put16(&at, 0u); /* credit-role table: count 0 */
  at = strings_off;
  put32(&at, 0u); /* string table: count 0 */

  at = records_off;
  put_record(&at, 100u, 7u, 3u, 0u);
  put_record(&at, 101u, 7u, 1u, 0u);
  put_record(&at, 102u, 9u, 2u, 0u);
  put_record(&at, 103u, 7u, 2u, 1u);
  put_label_frame(&at);
  put_record(&at, 104u, 9u, 1u, 0u);
  put_record(&at, 105u, 11u, 1u, 0u);
  put_record(&at, 106u, 9u, 3u, 0u);
  /* album 12: 65 tracks, one more than the queue holds */
  for (i = 0; i < 65u; i++) {
    put_record(&at, 200u + i, 12u, (uint16_t)(i + 1u), 0u);
  }
  /* album 13: exactly 64, so a full load is not a refusal */
  for (i = 0; i < 64u; i++) {
    put_record(&at, 300u + i, 13u, (uint16_t)(i + 1u), 0u);
  }

  total = at;
  g_img[36] = (uint8_t)(total & 0xFFu);
  g_img[37] = (uint8_t)((total >> 8) & 0xFFu);
  g_img[38] = (uint8_t)((total >> 16) & 0xFFu);
  g_img[39] = (uint8_t)(total >> 24);
  crc = pica_crc32(g_img, 44u);
  g_img[44] = (uint8_t)(crc & 0xFFu);
  g_img[45] = (uint8_t)((crc >> 8) & 0xFFu);
  g_img[46] = (uint8_t)((crc >> 16) & 0xFFu);
  g_img[47] = (uint8_t)(crc >> 24);
  for (i = total; i < IMG_CAP; i++) {
    g_img[i] = 0u;
  }
  g_len = total;
}

static pica_io_t g_io;
static ram_t g_ram;
static pica_cat_t g_cat;
static weaver_queue_t g_q;
static weaver_queue_t g_before;

static void bind(void) {
  g_ram.base = g_img;
  g_ram.len = g_len;
  g_ram.budget = RAM_UNLIMITED;
  g_ram.reads = 0u;
  g_io.read = ram_read;
  g_io.write = ram_write;
  g_io.erase = ram_erase;
  g_io.capacity = ram_capacity;
  g_io.erase_size = ram_erase_size;
  g_io.ctx = &g_ram;
}

/* Does the queue hold exactly this (album, track) sequence? */
static int queue_is(const uint16_t *albums, const uint16_t *tracks,
                    uint16_t n) {
  uint16_t i;
  weaver_entry_t e;
  if (weaver_count(&g_q) != n) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    if (weaver_at(&g_q, i, &e) != WEAVER_OK) {
      return 0;
    }
    if (e.release_id != albums[i] || e.track_no != tracks[i]) {
      return 0;
    }
  }
  return 1;
}

/* A refused load must leave the queue byte-identical; the image is the
 * padding-free representative of the queue. */
static int unchanged(void) {
  uint8_t a[448]; /* 16 + 64 * 6: a full image, plus slack */
  uint8_t b[448];
  uint32_t na = 0;
  uint32_t nb = 0;
  uint32_t i;
  if (weaver_save(&g_before, a, sizeof(a), &na) != WEAVER_OK) {
    return 0;
  }
  if (weaver_save(&g_q, b, sizeof(b), &nb) != WEAVER_OK) {
    return 0;
  }
  if (na != nb) {
    return 0;
  }
  for (i = 0; i < na; i++) {
    if (a[i] != b[i]) {
      return 0;
    }
  }
  return 1;
}

int main(void) {
  uint32_t ids[33];
  uint32_t two[2];
  uint32_t i;
  weaver_entry_t e;

  build_image();
  bind();
  CHECK(pica_open(&g_io, 0, &g_cat) == PICA_OK);
  CHECK(g_cat.record_count == 136u);

  /* ---- load_release: album 7, sorted by track_no ---- */
  weaver_init(&g_q, 5u);
  CHECK(weaver_load_release(&g_cat, 7u, &g_q) == WEAVER_OK);
  {
    const uint16_t albums[3] = {7, 7, 7};
    const uint16_t tracks[3] = {1, 2, 3};
    CHECK(queue_is(albums, tracks, 3));
  }
  CHECK(g_q.cursor == 0);
  { /* cursor sits on the first track and next walks the sorted order */
    weaver_entry_t e;
    CHECK(weaver_current(&g_q, &e) == WEAVER_OK && e.track_no == 1u);
    CHECK(weaver_next(&g_q, &e) == WEAVER_OK && e.track_no == 2u);
    CHECK(weaver_next(&g_q, &e) == WEAVER_OK && e.track_no == 3u);
    CHECK(weaver_next(&g_q, &e) == WEAVER_END);
  }

  /* ---- load_release: album 9 and album 11 ---- */
  CHECK(weaver_load_release(&g_cat, 9u, &g_q) == WEAVER_OK);
  {
    const uint16_t albums[3] = {9, 9, 9};
    const uint16_t tracks[3] = {1, 2, 3};
    CHECK(queue_is(albums, tracks, 3));
  }
  CHECK(weaver_load_release(&g_cat, 11u, &g_q) == WEAVER_OK);
  {
    const uint16_t albums[1] = {11};
    const uint16_t tracks[1] = {1};
    CHECK(queue_is(albums, tracks, 1));
  }

  /* ---- an unknown release is MISSING and changes nothing ---- */
  CHECK(weaver_load_release(&g_cat, 7u, &g_q) == WEAVER_OK);
  g_before = g_q;
  CHECK(weaver_load_release(&g_cat, 99u, &g_q) == WEAVER_ERR_MISSING);
  CHECK(unchanged());

  /* ---- load_playlist: caller's release order, sorted inside each ---- */
  two[0] = 9u;
  two[1] = 7u;
  CHECK(weaver_load_playlist(&g_cat, two, 2u, &g_q) == WEAVER_OK);
  {
    const uint16_t albums[6] = {9, 9, 9, 7, 7, 7};
    const uint16_t tracks[6] = {1, 2, 3, 1, 2, 3};
    CHECK(queue_is(albums, tracks, 6));
  }
  /* the same release twice is a playlist, not a mistake */
  CHECK(weaver_load_playlist(&g_cat, two, 1u, &g_q) == WEAVER_OK);
  {
    const uint16_t albums[3] = {9, 9, 9};
    const uint16_t tracks[3] = {1, 2, 3};
    CHECK(queue_is(albums, tracks, 3));
  }
  two[0] = 7u;
  two[1] = 7u;
  CHECK(weaver_load_playlist(&g_cat, two, 2u, &g_q) == WEAVER_OK);
  {
    const uint16_t albums[6] = {7, 7, 7, 7, 7, 7};
    const uint16_t tracks[6] = {1, 2, 3, 1, 2, 3};
    CHECK(queue_is(albums, tracks, 6));
  }

  /* ---- playlist refusals leave the queue alone ---- */
  g_before = g_q;
  two[0] = 7u;
  two[1] = 99u;
  CHECK(weaver_load_playlist(&g_cat, two, 2u, &g_q) == WEAVER_ERR_MISSING);
  CHECK(unchanged());

  /* 33 copies of a 3-track release is 99 tracks: FULL, queue unchanged */
  for (i = 0; i < 33u; i++) {
    ids[i] = 7u;
  }
  CHECK(weaver_load_playlist(&g_cat, ids, 33u, &g_q) == WEAVER_ERR_FULL);
  CHECK(unchanged());
  /* 21 copies is 63 tracks: it fits, and it is not truncated */
  CHECK(weaver_load_playlist(&g_cat, ids, 21u, &g_q) == WEAVER_OK);
  CHECK(weaver_count(&g_q) == 63);
  /* 22 copies is 66: refused, and the 63-entry queue is untouched */
  g_before = g_q;
  CHECK(weaver_load_playlist(&g_cat, ids, 22u, &g_q) == WEAVER_ERR_FULL);
  CHECK(unchanged());
  CHECK(weaver_count(&g_q) == 63);

  /* ---- load_release at and past capacity: FULL, queue untouched ---- */
  CHECK(weaver_load_release(&g_cat, 12u, &g_q) == WEAVER_ERR_FULL); /* 65 */
  CHECK(unchanged());
  CHECK(weaver_load_release(&g_cat, 13u, &g_q) == WEAVER_OK); /* 64 exactly */
  CHECK(weaver_count(&g_q) == WEAVER_CAPACITY);
  CHECK(weaver_at(&g_q, 63, &e) == WEAVER_OK && e.track_no == 64u);
  g_before = g_q;
  CHECK(weaver_append(&g_q, 13u, 99u) == WEAVER_ERR_FULL);
  CHECK(unchanged());

  /* ---- a device that dies mid-fill: IO, and the queue is NOT emptied ----
   *
   * The count pass proves the load fits; it does not prove the fill pass's
   * reads succeed. This binds a read budget one short of a successful load, so
   * count_tracks completes and fill() hits the wall — the exact window in
   * which an implementation that cleared the caller's queue first would return
   * WEAVER_ERR_IO with an EMPTY queue, contradicting
   * include/weaver/weaver.h:225 ("on refusal the queue is exactly what it
   * was") and docs/FORMAT.md §5. */
  {
    uint32_t reads_for_one_load;
    uint32_t cut;

    bind();
    CHECK(weaver_load_release(&g_cat, 9u, &g_q) == WEAVER_OK);
    CHECK(weaver_count(&g_q) == 3);
    g_ram.reads = 0u;
    CHECK(weaver_load_release(&g_cat, 9u, &g_q) == WEAVER_OK);
    reads_for_one_load = g_ram.reads;
    CHECK(reads_for_one_load > 0u);

    /* one read short: the failure lands in the fill pass */
    g_before = g_q;
    for (cut = 1u; cut <= 3u; cut++) {
      g_ram.reads = 0u;
      g_ram.budget = reads_for_one_load - cut;
      CHECK(weaver_load_release(&g_cat, 9u, &g_q) == WEAVER_ERR_IO);
      g_ram.budget = RAM_UNLIMITED;
      CHECK(weaver_count(&g_q) == 3); /* not emptied, not half-filled */
      CHECK(unchanged());
      {
        weaver_entry_t a;
        CHECK(weaver_at(&g_q, 0, &a) == WEAVER_OK && a.track_no == 1u);
        CHECK(weaver_at(&g_q, 2, &a) == WEAVER_OK && a.track_no == 3u);
      }
    }
    /* the playlist path shares the code, so it shares the guarantee */
    two[0] = 9u;
    two[1] = 7u;
    g_ram.budget = reads_for_one_load - 2u;
    CHECK(weaver_load_playlist(&g_cat, two, 2u, &g_q) == WEAVER_ERR_IO);
    g_ram.budget = RAM_UNLIMITED;
    CHECK(unchanged());
    /* and with the budget restored the same call succeeds */
    CHECK(weaver_load_playlist(&g_cat, two, 2u, &g_q) == WEAVER_OK);
    CHECK(weaver_count(&g_q) == 6);
    bind();
  }

  /* ---- argument edges ---- */
  CHECK(weaver_load_playlist(&g_cat, two, 0u, &g_q) == WEAVER_ERR_EMPTY);
  CHECK(weaver_load_playlist(&g_cat, 0, 2u, &g_q) == WEAVER_ERR_ARG);
  CHECK(weaver_load_playlist(0, two, 2u, &g_q) == WEAVER_ERR_ARG);
  CHECK(weaver_load_playlist(&g_cat, two, 2u, 0) == WEAVER_ERR_ARG);
  CHECK(weaver_load_release(0, 7u, &g_q) == WEAVER_ERR_ARG);
  CHECK(weaver_load_release(&g_cat, 7u, 0) == WEAVER_ERR_ARG);

  /* ---- a load keeps the settings and resets the cursor ---- */
  weaver_init(&g_q, 0x99u);
  CHECK(weaver_set_repeat(&g_q, WEAVER_REPEAT_ALL) == WEAVER_OK);
  CHECK(weaver_set_shuffle(&g_q, 1) == WEAVER_OK);
  CHECK(weaver_load_release(&g_cat, 7u, &g_q) == WEAVER_OK);
  CHECK(weaver_repeat(&g_q) == WEAVER_REPEAT_ALL);
  CHECK(weaver_shuffle(&g_q) == 1);
  CHECK(weaver_seed(&g_q) == 0x99u);
  CHECK(g_q.cursor == 0);
  /* the shuffled order is still a permutation of the three loaded tracks */
  {
    uint16_t seen[4] = {0, 0, 0, 0};
    uint16_t k;
    for (k = 0; k < 3; k++) {
      weaver_entry_t e;
      CHECK(weaver_play_at(&g_q, k, &e) == WEAVER_OK);
      CHECK(e.track_no >= 1u && e.track_no <= 3u);
      seen[e.track_no]++;
    }
    CHECK(seen[1] == 1 && seen[2] == 1 && seen[3] == 1);
  }

  if (g_fail == 0) {
    printf("PASS test_load_pica: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL test_load_pica: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
