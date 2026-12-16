/* test_audio.c — gate `test_audio`.
 *
 * Claims (include/pica/pica.h, the audio block; CATALOG.md §7.6, §14;
 * docs/CATALOG.md §14):
 *  - AUDIO is a registered frame (PICA_FRAME_AUDIO == 0x000A), and the
 *    retired THUMB id (0x0009) stays unregistered;
 *  - its payload is 10 bytes — codec u8, channels u8, sample_rate u32 (bare
 *    Hz), asset u32 — and it costs 14 bytes per record with the frame header;
 *  - PICA_OK fills codec, channels, sample_rate and asset exactly, and the
 *    bytes on the wire are the documented order (44100 = 0xAC44 LE);
 *  - frames AFTER the AUDIO frame still resolve, so the skip arithmetic
 *    (4 + size) is exercised in both directions;
 *  - a record with NO AUDIO frame is PICA_ERR_MISSING, writes not one byte,
 *    and leaves a zero-initialised struct reading codec NONE — the reader
 *    never defaults a missing frame to MP3;
 *  - a frame that disagrees with itself refuses with PICA_ERR_CRC: a payload
 *    of 9 or 11 bytes, an unknown codec, codec NONE carrying a rate or a
 *    channel count, MP3 at 0 Hz, MP3 with 0 or 3 channels, an asset id that
 *    differs from the core's, and two AUDIO frames on one record;
 *  - a payload outside the image refuses with PICA_ERR_BOUNDS;
 *  - ARG for a NULL catalogue, a NULL record and a NULL out;
 *  - mono and 48 kHz are ordinary values: the accessor is not pinned to the
 *    fixture set's 44.1 kHz stereo.
 *
 * RAM-backed vtable only; no files. Every "no byte written" claim is checked
 * against a sentinel-filled struct, never against a zeroed one.
 */
#include <stdio.h>
#include <string.h>

#include "pica/pica.h"

#define IMG_CAP (8u * 1024u)
#define SENTINEL 0xA5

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

/* One AUDIO payload, in the documented order, with every field settable so a
 * single bad value can be isolated per case. */
static void put_audio(uint32_t *at, uint8_t codec, uint8_t channels,
                      uint32_t rate, uint32_t asset) {
  put16(at, PICA_FRAME_AUDIO);
  put16(at, PICA_AUDIO_PAYLOAD_SIZE);
  put8(at, codec);
  put8(at, channels);
  put32(at, rate);
  put32(at, asset);
}

/* A frame with no payload bytes written: `size` is the claim on the wire. */
static void put_frame_header(uint32_t *at, uint16_t id, uint16_t size) {
  put16(at, id);
  put16(at, size);
}

static uint32_t begin_image(uint32_t nrec) {
  uint32_t at = 0;
  g_img[0] = 'P';
  g_img[1] = 'I';
  g_img[2] = 'C';
  g_img[3] = 'A';
  at = 4;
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

static void put_core(uint32_t *at, uint32_t id, uint32_t audio_asset,
                     uint16_t nframes) {
  put32(at, id);
  put32(at, 0);          /* title_sid */
  put32(at, 0);          /* line_sid */
  put16(at, 1);          /* track_no */
  put32(at, 200);        /* duration_s */
  put32(at, 1);          /* album_id */
  put32(at, 1);          /* artist_id */
  put32(at, 0);          /* art_asset: art is per release (§7.5) */
  put32(at, audio_asset);/* the core's audio asset id (§6) */
  put16(at, nframes);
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

/* Record indices in the one image this test builds. One record per claim, so
 * the variable-length record walk is exercised too: every case is reached by
 * skipping the ones before it. */
enum {
  R_GOOD = 0,   /* MP3, 44100, stereo, asset 7, core 7; LABEL follows AUDIO */
  R_NONE,       /* explicit codec NONE, all-zero payload, core 0 */
  R_MONO_48K,   /* MP3, 48000, mono, asset 3, core 3 */
  R_NOFRAMES,   /* frame_count 0: no AUDIO frame at all */
  R_SHORT,      /* payload 9 bytes */
  R_LONG,       /* payload 11 bytes */
  R_BADCODEC,   /* codec 2 */
  R_NONE_RATE,  /* NONE carrying 44100 Hz */
  R_NONE_CHAN,  /* NONE carrying 2 channels */
  R_MP3_NO_RATE,/* MP3 at 0 Hz */
  R_MP3_NO_CHAN,/* MP3 with 0 channels */
  R_MP3_3CHAN,  /* MP3 with 3 channels */
  R_ASSET_MISM, /* payload asset 9, core audio_asset 7 */
  R_DOUBLE,     /* two AUDIO frames on one record */
  R_TAIL        /* frame claims 10 bytes, image ends inside them: BOUNDS */
};

#define NREC 15u

static void build_image(void) {
  uint32_t at = begin_image(NREC);
  uint32_t strings_off;
  uint32_t records_off;

  at = put_tables(at, &strings_off);
  records_off = at;

  /* 0: the whole good case, plus a LABEL frame AFTER the AUDIO frame so the
   * frame rule's skip arithmetic has to land correctly to find it. */
  put_core(&at, 100, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_frame_header(&at, PICA_FRAME_LABEL, 4);
  put32(&at, 0);

  /* 1: codec NONE, all zero, core 0 — a record that states it has no audio. */
  put_core(&at, 101, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, PICA_AUDIO_CHANNELS_UNKNOWN, 0u, 0u);

  /* 2: mono at 48 kHz is an ordinary parameter set, not the fixture default. */
  put_core(&at, 102, 3, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_MONO, 48000u, 3u);

  /* 3: no frames at all. */
  put_core(&at, 103, 0, 0);

  /* 4: payload one byte short. */
  put_core(&at, 104, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, 9);
  put8(&at, PICA_AUDIO_CODEC_MP3);
  put8(&at, PICA_AUDIO_CHANNELS_STEREO);
  put32(&at, 44100u);
  put8(&at, 7);
  put8(&at, 0);
  put8(&at, 0);

  /* 5: payload one byte long. */
  put_core(&at, 105, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, 11);
  put8(&at, PICA_AUDIO_CODEC_MP3);
  put8(&at, PICA_AUDIO_CHANNELS_STEREO);
  put32(&at, 44100u);
  put32(&at, 7u);
  put8(&at, 0);

  /* 6: an unknown codec. */
  put_core(&at, 106, 7, 1);
  put_audio(&at, 2, PICA_AUDIO_CHANNELS_STEREO, 44100u, 7u);

  /* 7: codec NONE carrying a sample rate. */
  put_core(&at, 107, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, 0, 44100u, 0u);

  /* 8: codec NONE carrying a channel count. */
  put_core(&at, 108, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, PICA_AUDIO_CHANNELS_STEREO, 0u, 0u);

  /* 9: MP3 at 0 Hz. */
  put_core(&at, 109, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 0u, 7u);

  /* 10: MP3 with no channels. */
  put_core(&at, 110, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, 0, 44100u, 7u);

  /* 11: MP3 with three channels. */
  put_core(&at, 111, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, 3, 44100u, 7u);

  /* 12: the frame names an asset the core does not. */
  put_core(&at, 112, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            9u);

  /* 13: two AUDIO frames on one record. */
  put_core(&at, 113, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_MONO, 48000u, 7u);

  /* 14: the last record claims a 10-byte payload the image does not hold. */
  put_core(&at, 114, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, PICA_AUDIO_PAYLOAD_SIZE);

  finish_image(strings_off, records_off, at);
}

static void banner(const char *name) {
  printf("test_audio: %s\n", name);
}

/* A struct no accessor could produce by accident: every field wrong, so a
 * refusal that wrote anything would be visible. */
static void poison(pica_audio_t *a) {
  a->codec = SENTINEL;
  a->channels = SENTINEL;
  a->sample_rate = 0xDEADBEEFu;
  a->asset = 0xDEADBEEFu;
}

static int still_poisoned(const pica_audio_t *a) {
  return a->codec == SENTINEL && a->channels == SENTINEL &&
         a->sample_rate == 0xDEADBEEFu && a->asset == 0xDEADBEEFu;
}

int main(void) {
  pica_io_t io;
  ram_t ram;
  pica_cat_t cat;
  pica_rec_t rec;
  pica_audio_t a;
  pica_frame_t f;
  uint8_t payload[PICA_AUDIO_PAYLOAD_SIZE + 4];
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

  /* --- 0. the arithmetic the wire rests on --- */
  banner("wire: AUDIO is registered, 0x0009 stays retired, 14 B per record");
  CHECK(PICA_FRAME_AUDIO == 0x000A);
  CHECK(pica_frame_is_known(PICA_FRAME_AUDIO) == 1);
  CHECK(pica_frame_is_known(0x0009) == 0);
  CHECK(PICA_AUDIO_PAYLOAD_SIZE == 10);
  CHECK(PICA_AUDIO_FRAME_SIZE == 4 + PICA_AUDIO_PAYLOAD_SIZE);
  CHECK(PICA_AUDIO_FRAME_SIZE == 14);
  CHECK(PICA_AUDIO_CODEC_NONE == 0);
  CHECK(PICA_AUDIO_CODEC_MP3 == 1);
  CHECK(PICA_AUDIO_DEFAULT_SAMPLE_RATE == 44100u);

  build_image();
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  CHECK(cat.record_count == NREC);

  /* --- 1. OK: the fields, exactly, and the bytes on the wire --- */
  banner("copy: MP3 / 44100 Hz / stereo / asset 7 fills the struct");
  CHECK(pica_record_at(&cat, R_GOOD, &rec) == PICA_OK);
  CHECK(rec.audio_asset == 7u);
  CHECK(rec.frame_count == 2); /* AUDIO then LABEL */
  poison(&a);
  rc = pica_audio_at(&cat, &rec, &a);
  CHECK(rc == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_MP3);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_STEREO);
  CHECK(a.sample_rate == 44100u); /* bare Hz, not kHz */
  CHECK(a.asset == 7u);

  banner("wire: the payload byte order is codec, channels, rate u32, asset u32");
  CHECK(pica_frame_at(&cat, &rec, 0, &f) == PICA_OK);
  CHECK(f.id == PICA_FRAME_AUDIO);
  CHECK(f.size == PICA_AUDIO_PAYLOAD_SIZE);
  memset(payload, SENTINEL, sizeof(payload));
  CHECK(pica_frame_bytes(&cat, &f, 0u, payload, PICA_AUDIO_PAYLOAD_SIZE) ==
        PICA_OK);
  CHECK(payload[0] == 1);                         /* codec MP3 */
  CHECK(payload[1] == 2);                         /* stereo */
  CHECK(payload[2] == 0x44 && payload[3] == 0xAC); /* 44100 = 0xAC44 LE */
  CHECK(payload[4] == 0x00 && payload[5] == 0x00);
  CHECK(payload[6] == 7 && payload[7] == 0 && payload[8] == 0 &&
        payload[9] == 0);                          /* asset u32 */
  CHECK(payload[PICA_AUDIO_PAYLOAD_SIZE] == SENTINEL); /* not one byte more */

  /* the frame AFTER the AUDIO frame still resolves: the skip landed */
  banner("walk: a frame after AUDIO still resolves");
  {
    uint32_t sid = 0;
    CHECK(pica_label(&cat, &rec, &sid) == PICA_OK);
    CHECK(sid == 0);
  }

  /* --- 2. mono at 48 kHz: not the fixture default, and still ordinary --- */
  banner("values: 48000 Hz mono is a parameter set, not an error");
  CHECK(pica_record_at(&cat, R_MONO_48K, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_MP3);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_MONO);
  CHECK(a.sample_rate == 48000u);
  CHECK(a.asset == 3u);

  /* --- 3. an explicit codec NONE --- */
  banner("values: an explicit codec NONE frame reads as NONE");
  CHECK(pica_record_at(&cat, R_NONE, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_NONE);
  CHECK(a.channels == 0u);
  CHECK(a.sample_rate == 0u);
  CHECK(a.asset == 0u);

  /* --- 4. MISSING: no AUDIO frame, nothing written, no MP3 guess --- */
  banner("refusal: no AUDIO frame -> MISSING, not one byte written");
  CHECK(pica_record_at(&cat, R_NOFRAMES, &rec) == PICA_OK);
  CHECK(rec.frame_count == 0);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_ERR_MISSING);
  CHECK(still_poisoned(&a));
  {
    /* the caller-side rule the header states: a zero-initialised struct is
     * codec NONE, so an absent frame reports NONE rather than guessing */
    pica_audio_t zeroed;
    memset(&zeroed, 0, sizeof(zeroed));
    CHECK(pica_audio_at(&cat, &rec, &zeroed) == PICA_ERR_MISSING);
    CHECK(zeroed.codec == PICA_AUDIO_CODEC_NONE);
    CHECK(zeroed.sample_rate != 44100u);
  }

  /* --- 5. CRC: every self-disagreement named in the contract --- */
  banner("refusal: malformed frames -> CRC, not one byte written");
  {
    static const struct {
      uint32_t rec_index;
      const char *why;
    } cases[] = {
      {R_SHORT, "payload 9 bytes"},
      {R_LONG, "payload 11 bytes"},
      {R_BADCODEC, "codec 2"},
      {R_NONE_RATE, "NONE carrying a rate"},
      {R_NONE_CHAN, "NONE carrying channels"},
      {R_MP3_NO_RATE, "MP3 at 0 Hz"},
      {R_MP3_NO_CHAN, "MP3 with 0 channels"},
      {R_MP3_3CHAN, "MP3 with 3 channels"},
      {R_ASSET_MISM, "asset disagrees with the core"},
      {R_DOUBLE, "two AUDIO frames"},
    };
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      printf("  case %u: %s\n", (unsigned)cases[i].rec_index,
             cases[i].why);
      CHECK(pica_record_at(&cat, cases[i].rec_index, &rec) == PICA_OK);
      poison(&a);
      CHECK(pica_audio_at(&cat, &rec, &a) == PICA_ERR_CRC);
      CHECK(still_poisoned(&a));
    }
  }

  /* --- 6. BOUNDS: the payload runs outside the image --- */
  banner("refusal: payload outside the image -> BOUNDS, not one byte");
  CHECK(pica_record_at(&cat, R_TAIL, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_ERR_BOUNDS);
  CHECK(still_poisoned(&a));

  /* --- 7. ARG: the three NULLs --- */
  banner("refusal: NULL cat / rec / out -> ARG");
  CHECK(pica_record_at(&cat, R_GOOD, &rec) == PICA_OK);
  CHECK(pica_audio_at(0, &rec, &a) == PICA_ERR_ARG);
  CHECK(pica_audio_at(&cat, 0, &a) == PICA_ERR_ARG);
  CHECK(pica_audio_at(&cat, &rec, 0) == PICA_ERR_ARG);
  {
    /* a NULL cat must not touch out either */
    poison(&a);
    CHECK(pica_audio_at(0, &rec, &a) == PICA_ERR_ARG);
    CHECK(still_poisoned(&a));
  }

  /* --- 8. every record in the image is reachable by the walk --- */
  banner("walk: every record locates, frames and all");
  for (i = 0; i < NREC; i++) {
    CHECK(pica_record_at(&cat, i, &rec) == PICA_OK);
    CHECK(rec.id == 100u + i);
  }

  if (g_fail == 0) {
    printf("PASS test_audio: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL test_audio: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
