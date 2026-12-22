/* test_audio.c — gate `test_audio`.
 *
 * Claims (include/pica/pica.h, the audio block; CATALOG.md §7.6, §11.1,
 * §14):
 *  - there is one AUDIO frame (0x000A), 12 payload bytes / 16 on the wire
 *    with codec u16 LE, channels u8, bits_per_sample u8, sample_rate u32,
 *    asset u32;
 *  - every legal codec/bits vector (MP3 16; WAV 8/16/24/32; FLAC 8/16/24;
 *    AAC 16; Opus 16; Vorbis 16; ALAC 16/24/32) unpacks with its fields;
 *  - codec NONE carries all-zero fields and a zero core asset;
 *  - a record with no AUDIO frame is PICA_ERR_MISSING and writes nothing;
 *  - invalid frames refuse with PICA_ERR_CRC: wrong size, codec > 7,
 *    NONE with any non-zero field, channels 0 or 3, illegal bits, rate 0,
 *    asset 0, asset differing from the core, and a repeated AUDIO frame;
 *  - a payload outside the image refuses with PICA_ERR_BOUNDS;
 *  - a v2 pack (wire version 2) is refused by name with PICA_ERR_VERSION;
 *  - ARG for NULL catalogue, NULL record and NULL out;
 *  - every refusal writes not one byte of the caller's struct.
 *
 * RAM-backed vtable only; no files. Every "no byte written" claim is checked
 * against a sentinel-filled struct, never against a zeroed one.
 */
#include <stdio.h>
#include <string.h>

#include "pica/pica.h"

#define IMG_CAP (16u * 1024u)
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

/* One AUDIO payload (12 bytes), in the documented order, with every field
 * settable so a single bad value can be isolated per case. */
static void put_audio(uint32_t *at, uint16_t codec, uint8_t channels,
                      uint8_t bits, uint32_t rate, uint32_t asset) {
  put16(at, PICA_FRAME_AUDIO);
  put16(at, PICA_AUDIO_PAYLOAD_SIZE);
  put16(at, codec);
  put8(at, channels);
  put8(at, bits);
  put32(at, rate);
  put32(at, asset);
}

/* A frame with no payload bytes written: `size` is the claim on the wire. */
static void put_frame_header(uint32_t *at, uint16_t id, uint16_t size) {
  put16(at, id);
  put16(at, size);
}

static uint32_t begin_image_v(uint32_t nrec, uint16_t version) {
  uint32_t at = 0;
  g_img[0] = 'P';
  g_img[1] = 'I';
  g_img[2] = 'C';
  g_img[3] = 'A';
  at = 4;
  put16(&at, version); /* wire version */
  put16(&at, 48);      /* header_size */
  put16(&at, 0);       /* vocab_count */
  put16(&at, 0);       /* role_count */
  put32(&at, 1);       /* string_count */
  put32(&at, nrec);    /* record_count */
  put32(&at, 0);       /* vocab_off, patched */
  put32(&at, 0);       /* roles_off, patched */
  put32(&at, 0);       /* strings_off, patched */
  put32(&at, 0);       /* records_off, patched */
  put32(&at, 0);       /* total_size, patched */
  put16(&at, 0);       /* flags */
  put16(&at, 0);       /* reserved */
  put32(&at, 0);       /* header_crc, patched */
  return at;           /* 48 */
}

static uint32_t begin_image(uint32_t nrec) {
  return begin_image_v(nrec, PICA_VERSION);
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
 * skipping the ones before it. The BOUNDS case is last because its frame
 * claims payload bytes the image does not hold. */
enum {
  R_MP3 = 0,      /* MP3, stereo, 16-bit, 44100, asset 7; LABEL follows */
  R_NONE,         /* codec NONE, all-zero payload, core 0 */
  R_MONO_48K,     /* MP3, mono, 16-bit, 48000, asset 3 */
  R_WAV_8,        /* WAV PCM, mono, 8-bit, 44100, asset 11 */
  R_WAV_16,       /* WAV PCM, stereo, 16-bit, 44100, asset 11 */
  R_WAV_24,       /* WAV PCM, mono, 24-bit, 48000, asset 11; LABEL follows */
  R_WAV_32,       /* WAV PCM, stereo, 32-bit, 96000, asset 11 */
  R_FLAC_8,       /* FLAC, mono, 8-bit, 44100, asset 12 */
  R_FLAC_16,      /* FLAC, stereo, 16-bit, 96000, asset 12 */
  R_FLAC_24,      /* FLAC, mono, 24-bit, 192000, asset 12 */
  R_AAC_16,       /* AAC, stereo, 16-bit, 44100, asset 13 */
  R_OPUS_16,      /* Opus, mono, 16-bit, 48000, asset 14 */
  R_VORBIS_16,    /* Vorbis, stereo, 16-bit, 48000, asset 15 */
  R_ALAC_16,      /* ALAC, stereo, 16-bit, 44100, asset 16 */
  R_ALAC_24,      /* ALAC, mono, 24-bit, 48000, asset 17 */
  R_ALAC_32,      /* ALAC, stereo, 32-bit, 96000, asset 18 */
  R_NOFRAMES,     /* frame_count 0: no audio frame at all */
  R_SHORT,        /* payload 11 bytes */
  R_LONG,         /* payload 13 bytes */
  R_BADCODEC_8,   /* codec 8 (one past ALAC) */
  R_BADCODEC_HIGH,/* codec 0x0100 (u16 high byte set) */
  R_NONE_CHAN,    /* NONE carrying 2 channels */
  R_NONE_BITS,    /* NONE carrying 16 bits */
  R_NONE_RATE,    /* NONE carrying 44100 Hz */
  R_NONE_ASSET,   /* NONE carrying asset 7 (core 7) */
  R_NONE_CORE,    /* NONE all-zero frame, core asset 7 */
  R_CH0,          /* WAV channels 0 */
  R_CH3,          /* WAV channels 3 */
  R_BITS_MP3_8,   /* MP3 with 8 bits (MP3 is 16 only) */
  R_BITS_WAV_12,  /* WAV with 12 bits (not 8/16/24/32) */
  R_BITS_FLAC_32, /* FLAC with 32 bits (FLAC is 8/16/24) */
  R_BITS_AAC_24,  /* AAC with 24 bits (reserved codec is 16 only) */
  R_BITS_OPUS_8,  /* Opus with 8 bits */
  R_BITS_VORBIS_24,/* Vorbis with 24 bits */
  R_BITS_ALAC_8,  /* ALAC with 8 bits (ALAC is 16/24/32) */
  R_BITS_ZERO,    /* MP3 with 0 bits */
  R_RATE0,        /* WAV at 0 Hz */
  R_ASSET0_CORE0, /* WAV asset 0 with core 0 */
  R_ASSET0_CORE7, /* WAV asset 0 with core 7 (mismatch) */
  R_ASSET_MISM,   /* WAV asset 9, core audio_asset 7 */
  R_REPEAT,       /* two identical AUDIO frames on one record */
  R_REPEAT_DIFF,  /* two AUDIO frames, second differs */
  R_TAIL          /* frame claims 12 bytes, image ends inside them: BOUNDS */
};

#define NREC 43u

static void build_image(void) {
  uint32_t at = begin_image(NREC);
  uint32_t strings_off;
  uint32_t records_off;

  at = put_tables(at, &strings_off);
  records_off = at;

  /* 0: MP3 + LABEL, so the frame rule's skip arithmetic has to land right. */
  put_core(&at, 100, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
            44100u, 7u);
  put_frame_header(&at, PICA_FRAME_LABEL, 4);
  put32(&at, 0);

  /* 1: codec NONE, all zero, core 0. */
  put_core(&at, 101, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, PICA_AUDIO_CHANNELS_UNKNOWN, 0, 0u,
            0u);

  /* 2: mono MP3 at 48 kHz. */
  put_core(&at, 102, 3, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_MONO, 16, 48000u,
            3u);

  /* 3-6: every legal WAV PCM width. */
  put_core(&at, 103, 11, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_MONO, 8, 44100u,
            11u);
  put_core(&at, 104, 11, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u,
            11u);
  put_core(&at, 105, 11, 2);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_MONO, 24, 48000u,
            11u);
  put_frame_header(&at, PICA_FRAME_LABEL, 4);
  put32(&at, 0);
  put_core(&at, 106, 11, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 32, 96000u,
            11u);

  /* 7-9: FLAC 8/16/24. */
  put_core(&at, 107, 12, 1);
  put_audio(&at, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_MONO, 8, 44100u,
            12u);
  put_core(&at, 108, 12, 1);
  put_audio(&at, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_STEREO, 16,
            96000u, 12u);
  put_core(&at, 109, 12, 1);
  put_audio(&at, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_MONO, 24, 192000u,
            12u);

  /* 10-15: AAC/Opus/Vorbis/ALAC legal vectors. */
  put_core(&at, 110, 13, 1);
  put_audio(&at, PICA_AUDIO_CODEC_AAC, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u,
            13u);
  put_core(&at, 111, 14, 1);
  put_audio(&at, PICA_AUDIO_CODEC_OPUS, PICA_AUDIO_CHANNELS_MONO, 16, 48000u,
            14u);
  put_core(&at, 112, 15, 1);
  put_audio(&at, PICA_AUDIO_CODEC_VORBIS, PICA_AUDIO_CHANNELS_STEREO, 16,
            48000u, 15u);
  put_core(&at, 113, 16, 1);
  put_audio(&at, PICA_AUDIO_CODEC_ALAC, PICA_AUDIO_CHANNELS_STEREO, 16,
            44100u, 16u);
  put_core(&at, 114, 17, 1);
  put_audio(&at, PICA_AUDIO_CODEC_ALAC, PICA_AUDIO_CHANNELS_MONO, 24, 48000u,
            17u);
  put_core(&at, 115, 18, 1);
  put_audio(&at, PICA_AUDIO_CODEC_ALAC, PICA_AUDIO_CHANNELS_STEREO, 32,
            96000u, 18u);

  /* 16: no frames at all. */
  put_core(&at, 116, 0, 0);

  /* 17: payload one byte short (11 payload bytes on the wire). */
  put_core(&at, 117, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, 11);
  put16(&at, PICA_AUDIO_CODEC_MP3);
  put8(&at, PICA_AUDIO_CHANNELS_STEREO);
  put8(&at, 16);
  put32(&at, 44100u);
  put8(&at, 7);
  put8(&at, 0);
  put8(&at, 0);

  /* 18: payload one byte long (13 payload bytes on the wire). */
  put_core(&at, 118, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, 13);
  put16(&at, PICA_AUDIO_CODEC_MP3);
  put8(&at, PICA_AUDIO_CHANNELS_STEREO);
  put8(&at, 16);
  put32(&at, 44100u);
  put32(&at, 7u);
  put8(&at, 0);

  /* 19: codec 8 (one past ALAC). */
  put_core(&at, 119, 7, 1);
  put_audio(&at, 8, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u, 7u);

  /* 20: codec 0x0100 (u16 high byte set; > 7). */
  put_core(&at, 120, 7, 1);
  put_audio(&at, 0x0100, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u, 7u);

  /* 21-25: NONE carrying any non-zero field / core mismatch. */
  put_core(&at, 121, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, PICA_AUDIO_CHANNELS_STEREO, 0, 0u,
            0u);
  put_core(&at, 122, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, 0, 16, 0u, 0u);
  put_core(&at, 123, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, 0, 0, 44100u, 0u);
  put_core(&at, 124, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, 0, 0, 0u, 7u);
  put_core(&at, 125, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, 0, 0, 0u, 0u);

  /* 26-27: channels 0 and 3. */
  put_core(&at, 126, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, 0, 16, 44100u, 7u);
  put_core(&at, 127, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, 3, 16, 44100u, 7u);

  /* 28-35: illegal bits per codec. */
  put_core(&at, 128, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 8,
            44100u, 7u);
  put_core(&at, 129, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 12,
            44100u, 7u);
  put_core(&at, 130, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_STEREO, 32,
            44100u, 7u);
  put_core(&at, 131, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_AAC, PICA_AUDIO_CHANNELS_STEREO, 24,
            44100u, 7u);
  put_core(&at, 132, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_OPUS, PICA_AUDIO_CHANNELS_STEREO, 8,
            48000u, 7u);
  put_core(&at, 133, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_VORBIS, PICA_AUDIO_CHANNELS_STEREO, 24,
            48000u, 7u);
  put_core(&at, 134, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_ALAC, PICA_AUDIO_CHANNELS_STEREO, 8,
            48000u, 7u);
  put_core(&at, 135, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 0,
            44100u, 7u);

  /* 36: rate 0. */
  put_core(&at, 136, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16, 0u,
            7u);

  /* 37-39: asset 0 / asset mismatch. */
  put_core(&at, 137, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16,
            44100u, 0u);
  put_core(&at, 138, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16,
            44100u, 0u);
  put_core(&at, 139, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16,
            44100u, 9u);

  /* 40-41: repeated AUDIO frames on one record. */
  put_core(&at, 140, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
            44100u, 7u);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
            44100u, 7u);
  put_core(&at, 141, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
            44100u, 7u);
  put_audio(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_MONO, 24, 48000u,
            7u);

  /* 42: last record claims a 12-byte payload the image lacks. */
  put_core(&at, 142, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, PICA_AUDIO_PAYLOAD_SIZE);

  finish_image(strings_off, records_off, at);
}

static void build_version_image(uint16_t version) {
  uint32_t at = begin_image_v(1, version);
  uint32_t strings_off;
  uint32_t records_off;

  at = put_tables(at, &strings_off);
  records_off = at;
  put_core(&at, 100, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, 0, 0, 0u, 0u);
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
  a->bits_per_sample = SENTINEL;
  a->sample_rate = 0xDEADBEEFu;
  a->asset = 0xDEADBEEFu;
}

static int still_poisoned(const pica_audio_t *a) {
  return a->codec == SENTINEL && a->channels == SENTINEL &&
         a->bits_per_sample == SENTINEL &&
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
  banner("wire: one registered AUDIO frame, 12 B payload / 16 B on the wire");
  CHECK(PICA_VERSION == 3);
  CHECK(PICA_FRAME_AUDIO == 0x000A);
  CHECK(pica_frame_is_known(PICA_FRAME_AUDIO) == 1);
  CHECK(pica_frame_is_known(0x0009) == 0);
  CHECK(pica_frame_is_known(0x0001) == 1);
  CHECK(PICA_AUDIO_PAYLOAD_SIZE == 12);
  CHECK(PICA_AUDIO_FRAME_SIZE == 4 + PICA_AUDIO_PAYLOAD_SIZE);
  CHECK(PICA_AUDIO_FRAME_SIZE == 16);
  CHECK(PICA_AUDIO_CODEC_NONE == 0);
  CHECK(PICA_AUDIO_CODEC_MP3 == 1);
  CHECK(PICA_AUDIO_CODEC_WAV == 2);
  CHECK(PICA_AUDIO_CODEC_FLAC == 3);
  CHECK(PICA_AUDIO_CODEC_AAC == 4);
  CHECK(PICA_AUDIO_CODEC_OPUS == 5);
  CHECK(PICA_AUDIO_CODEC_VORBIS == 6);
  CHECK(PICA_AUDIO_CODEC_ALAC == 7);
  CHECK(PICA_AUDIO_CODEC_COUNT == 8);
  CHECK(PICA_AUDIO_BITS_MP3 == 16);
  CHECK(PICA_AUDIO_DEFAULT_SAMPLE_RATE == 44100u);

  build_image();
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  CHECK(cat.record_count == NREC);

  /* --- 1. OK: every valid codec/bits vector --- */
  banner("copy: every legal codec/bits vector unpacks with its fields");
  {
    static const struct {
      uint32_t index;
      uint8_t codec;
      uint8_t channels;
      uint8_t bits;
      uint32_t rate;
      uint32_t asset;
    } valid[] = {
      {R_MP3, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u,
       7u},
      {R_MONO_48K, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_MONO, 16, 48000u,
       3u},
      {R_WAV_8, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_MONO, 8, 44100u, 11u},
      {R_WAV_16, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u,
       11u},
      {R_WAV_24, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_MONO, 24, 48000u,
       11u},
      {R_WAV_32, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 32, 96000u,
       11u},
      {R_FLAC_8, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_MONO, 8, 44100u,
       12u},
      {R_FLAC_16, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_STEREO, 16,
       96000u, 12u},
      {R_FLAC_24, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_MONO, 24, 192000u,
       12u},
      {R_AAC_16, PICA_AUDIO_CODEC_AAC, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u,
       13u},
      {R_OPUS_16, PICA_AUDIO_CODEC_OPUS, PICA_AUDIO_CHANNELS_MONO, 16, 48000u,
       14u},
      {R_VORBIS_16, PICA_AUDIO_CODEC_VORBIS, PICA_AUDIO_CHANNELS_STEREO, 16,
       48000u, 15u},
      {R_ALAC_16, PICA_AUDIO_CODEC_ALAC, PICA_AUDIO_CHANNELS_STEREO, 16,
       44100u, 16u},
      {R_ALAC_24, PICA_AUDIO_CODEC_ALAC, PICA_AUDIO_CHANNELS_MONO, 24, 48000u,
       17u},
      {R_ALAC_32, PICA_AUDIO_CODEC_ALAC, PICA_AUDIO_CHANNELS_STEREO, 32,
       96000u, 18u},
    };
    for (i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
      CHECK(pica_record_at(&cat, valid[i].index, &rec) == PICA_OK);
      CHECK(rec.audio_asset == valid[i].asset);
      poison(&a);
      rc = pica_audio_at(&cat, &rec, &a);
      CHECK(rc == PICA_OK);
      CHECK(a.codec == valid[i].codec);
      CHECK(a.channels == valid[i].channels);
      CHECK(a.bits_per_sample == valid[i].bits);
      CHECK(a.sample_rate == valid[i].rate);
      CHECK(a.asset == valid[i].asset);
    }
  }

  /* --- 2. NONE and MISSING --- */
  banner("copy: explicit NONE reads codec 0 with all-zero fields");
  CHECK(pica_record_at(&cat, R_NONE, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_NONE);
  CHECK(a.channels == 0u);
  CHECK(a.bits_per_sample == 0u);
  CHECK(a.sample_rate == 0u);
  CHECK(a.asset == 0u);

  banner("refusal: no AUDIO frame -> MISSING, not one byte written");
  CHECK(pica_record_at(&cat, R_NOFRAMES, &rec) == PICA_OK);
  CHECK(rec.frame_count == 0);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_ERR_MISSING);
  CHECK(still_poisoned(&a));
  {
    pica_audio_t zeroed;
    memset(&zeroed, 0, sizeof(zeroed));
    CHECK(pica_audio_at(&cat, &rec, &zeroed) == PICA_ERR_MISSING);
    CHECK(zeroed.codec == PICA_AUDIO_CODEC_NONE);
    CHECK(zeroed.sample_rate != 44100u);
  }

  /* --- 3. wire order --- */
  banner("wire: AUDIO payload is codec u16 LE, channels u8, bits u8, rate u32, asset u32");
  CHECK(pica_record_at(&cat, R_MP3, &rec) == PICA_OK);
  CHECK(rec.frame_count == 2); /* AUDIO then LABEL */
  CHECK(pica_frame_at(&cat, &rec, 0, &f) == PICA_OK);
  CHECK(f.id == PICA_FRAME_AUDIO);
  CHECK(f.size == PICA_AUDIO_PAYLOAD_SIZE);
  memset(payload, SENTINEL, sizeof(payload));
  CHECK(pica_frame_bytes(&cat, &f, 0u, payload, PICA_AUDIO_PAYLOAD_SIZE) ==
        PICA_OK);
  CHECK(payload[0] == 1 && payload[1] == 0);       /* MP3 u16 LE */
  CHECK(payload[2] == 2);                          /* stereo */
  CHECK(payload[3] == 16);                         /* bits_per_sample */
  CHECK(payload[4] == 0x44 && payload[5] == 0xAC); /* 44100 = 0xAC44 LE */
  CHECK(payload[6] == 0x00 && payload[7] == 0x00);
  CHECK(payload[8] == 7 && payload[9] == 0 && payload[10] == 0 &&
        payload[11] == 0);                         /* asset u32 */
  CHECK(payload[PICA_AUDIO_PAYLOAD_SIZE] == SENTINEL); /* not one byte more */

  /* the frame AFTER the AUDIO frame still resolves: the skip landed */
  banner("walk: a frame after AUDIO still resolves");
  {
    uint32_t sid = 0;
    CHECK(pica_label(&cat, &rec, &sid) == PICA_OK);
    CHECK(sid == 0);
  }
  CHECK(pica_record_at(&cat, R_WAV_24, &rec) == PICA_OK);
  CHECK(rec.frame_count == 2);
  {
    uint32_t sid = 0;
    CHECK(pica_label(&cat, &rec, &sid) == PICA_OK);
    CHECK(sid == 0);
  }

  /* --- 4. CRC: every self-consistency failure, no fallback --- */
  banner("refusal: malformed AUDIO frames -> CRC, not one byte written");
  {
    static const struct {
      uint32_t rec_index;
      const char *why;
    } cases[] = {
      {R_SHORT, "payload 11 bytes"},
      {R_LONG, "payload 13 bytes"},
      {R_BADCODEC_8, "codec 8"},
      {R_BADCODEC_HIGH, "codec 0x0100"},
      {R_NONE_CHAN, "NONE carrying channels"},
      {R_NONE_BITS, "NONE carrying bits"},
      {R_NONE_RATE, "NONE carrying a rate"},
      {R_NONE_ASSET, "NONE carrying an asset"},
      {R_NONE_CORE, "NONE frame vs non-zero core asset"},
      {R_CH0, "channels 0"},
      {R_CH3, "channels 3"},
      {R_BITS_MP3_8, "MP3 with 8 bits"},
      {R_BITS_WAV_12, "WAV with 12 bits"},
      {R_BITS_FLAC_32, "FLAC with 32 bits"},
      {R_BITS_AAC_24, "AAC with 24 bits"},
      {R_BITS_OPUS_8, "Opus with 8 bits"},
      {R_BITS_VORBIS_24, "Vorbis with 24 bits"},
      {R_BITS_ALAC_8, "ALAC with 8 bits"},
      {R_BITS_ZERO, "MP3 with 0 bits"},
      {R_RATE0, "rate 0"},
      {R_ASSET0_CORE0, "asset 0 with core 0"},
      {R_ASSET0_CORE7, "asset 0 with core 7"},
      {R_ASSET_MISM, "asset disagrees with the core"},
      {R_REPEAT, "repeated identical AUDIO frames"},
      {R_REPEAT_DIFF, "repeated differing AUDIO frames"},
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

  /* --- 5. BOUNDS: the payload runs outside the image --- */
  banner("refusal: payload outside the image -> BOUNDS, not one byte");
  CHECK(pica_record_at(&cat, R_TAIL, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_ERR_BOUNDS);
  CHECK(still_poisoned(&a));

  /* --- 6. ARG: the three NULLs --- */
  banner("refusal: NULL cat / rec / out -> ARG");
  CHECK(pica_record_at(&cat, R_MP3, &rec) == PICA_OK);
  CHECK(pica_audio_at(0, &rec, &a) == PICA_ERR_ARG);
  CHECK(pica_audio_at(&cat, 0, &a) == PICA_ERR_ARG);
  CHECK(pica_audio_at(&cat, &rec, 0) == PICA_ERR_ARG);
  {
    poison(&a);
    CHECK(pica_audio_at(0, &rec, &a) == PICA_ERR_ARG);
    CHECK(still_poisoned(&a));
  }

  /* --- 7. every record in the image is reachable by the walk --- */
  banner("walk: every record locates, frames and all");
  for (i = 0; i < NREC; i++) {
    CHECK(pica_record_at(&cat, i, &rec) == PICA_OK);
    CHECK(rec.id == 100u + i);
  }

  /* --- 8. the v3 reader refuses v2 (and every other non-v3) by name --- */
  banner("refusal: a v2 pack is refused with PICA_ERR_VERSION");
  {
    pica_cat_t vcat;
    static const uint16_t rejected[] = {1u, 2u, 4u};
    for (i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
      build_version_image(rejected[i]);
      ram.len = g_len;
      CHECK(pica_open(&io, 0, &vcat) == PICA_ERR_VERSION);
    }
    build_version_image(PICA_VERSION);
    ram.len = g_len;
    CHECK(pica_open(&io, 0, &vcat) == PICA_OK);
  }

  if (g_fail == 0) {
    printf("PASS test_audio: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL test_audio: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
