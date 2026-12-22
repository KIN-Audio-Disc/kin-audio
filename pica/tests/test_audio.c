/* test_audio.c — gate `test_audio`.
 *
 * Claims (include/pica/pica.h, the audio block; CATALOG.md §7.6-§7.7, §11.1,
 * §14; ADR 0007 §2):
 *  - AUDIO (0x000A) is frozen MP3-only and 10 payload bytes / 14 on the wire;
 *    AUDIO2 (0x000B) is 12 payload bytes / 16 on the wire with codec u16 LE,
 *    channels u8, bits_per_sample u8, sample_rate u32, asset u32;
 *  - new readers prefer AUDIO2 and fall back to AUDIO; legacy AUDIO-only
 *    records read as MP3/16 bits (or NONE/0 bits) without a missing frame;
 *  - both frames agreeing on codec 1/MP3 and the shared fields is accepted;
 *    disagreement is PICA_ERR_CRC, as is a repeated AUDIO or repeated AUDIO2;
 *  - AUDIO2-only non-MP3 records (WAV/FLAC/ALAC/Vorbis) unpack with their
 *    codec, channels, bits, rate and asset;
 *  - invalid AUDIO2 payloads refuse with PICA_ERR_CRC: wrong size, codec 0
 *    or 8, channels 0 or 3, bits illegal for the codec, rate 0, asset 0,
 *    asset differing from the core, and a malformed AUDIO2 is never hidden
 *    by a valid legacy AUDIO frame;
 *  - a payload outside the image refuses with PICA_ERR_BOUNDS;
 *  - ARG for NULL catalogue, NULL record and NULL out;
 *  - every refusal writes not one byte of the caller's struct.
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

/* One legacy AUDIO payload, in the documented order, with every field
 * settable so a single bad value can be isolated per case. */
static void put_audio(uint32_t *at, uint8_t codec, uint8_t channels,
                      uint32_t rate, uint32_t asset) {
  put16(at, PICA_FRAME_AUDIO);
  put16(at, PICA_AUDIO_PAYLOAD_SIZE);
  put8(at, codec);
  put8(at, channels);
  put32(at, rate);
  put32(at, asset);
}

/* One AUDIO2 payload: codec u16 LE, channels u8, bits u8, rate u32, asset. */
static void put_audio2(uint32_t *at, uint16_t codec, uint8_t channels,
                       uint8_t bits, uint32_t rate, uint32_t asset) {
  put16(at, PICA_FRAME_AUDIO2);
  put16(at, PICA_AUDIO2_PAYLOAD_SIZE);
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
 * skipping the ones before it. The BOUNDS case is last because its frame
 * claims payload bytes the image does not hold. */
enum {
  R_GOOD = 0,   /* legacy AUDIO MP3, 44100, stereo, asset 7; LABEL follows */
  R_NONE,       /* legacy codec NONE, all-zero payload, core 0 */
  R_MONO_48K,   /* legacy MP3, 48000, mono, asset 3, core 3 */
  R_NOFRAMES,   /* frame_count 0: no audio frame at all */
  R_SHORT,      /* legacy payload 9 bytes */
  R_LONG,       /* legacy payload 11 bytes */
  R_BADCODEC,   /* legacy AUDIO codec 2 (AUDIO is frozen MP3-only) */
  R_NONE_RATE,  /* legacy NONE carrying 44100 Hz */
  R_NONE_CHAN,  /* legacy NONE carrying 2 channels */
  R_MP3_NO_RATE,/* legacy MP3 at 0 Hz */
  R_MP3_NO_CHAN,/* legacy MP3 with 0 channels */
  R_MP3_3CHAN,  /* legacy MP3 with 3 channels */
  R_ASSET_MISM, /* legacy payload asset 9, core audio_asset 7 */
  R_DOUBLE,     /* two legacy AUDIO frames on one record */
  R_A2_WAV,     /* AUDIO2 only: WAV PCM, mono, 24-bit, 48000, asset 11 */
  R_A2_FLAC,    /* AUDIO2 only: FLAC, stereo, 16-bit, 96000, asset 12 */
  R_A2_MP3_ONLY,/* AUDIO2 only MP3: new readers read it; old readers see none */
  R_BOTH_AGREE, /* AUDIO + AUDIO2 agreeing on MP3/44100/stereo/asset 13 */
  R_A2_ALAC_24, /* reserved codec 7 ALAC at a legal 24 bits */
  R_A2_VORBIS,  /* codec 6 Vorbis (lib-vorbis i16 profile) */
  R_A2_SHORT,   /* AUDIO2 payload 11 bytes */
  R_A2_LONG,    /* AUDIO2 payload 13 bytes */
  R_A2_CODEC0,  /* AUDIO2 codec 0 (NONE is not a valid AUDIO2 codec) */
  R_A2_CODEC8,  /* AUDIO2 codec 8 */
  R_A2_CH0,     /* AUDIO2 channels 0 */
  R_A2_CH3,     /* AUDIO2 channels 3 */
  R_A2_BITS_MP3,/* AUDIO2 MP3 with 8 bits (MP3 is 16 only) */
  R_A2_BITS_WAV,/* AUDIO2 WAV with 12 bits (not 8/16/24/32) */
  R_A2_BITS_FLAC,/* AUDIO2 FLAC with 32 bits (FLAC is 8/16/24) */
  R_A2_RATE0,   /* AUDIO2 at 0 Hz */
  R_A2_ASSET0,  /* AUDIO2 asset 0 (refused; legacy-only can mean none) */
  R_A2_ASSET_MISM,/* AUDIO2 asset 9, core audio_asset 7 */
  R_A2_DOUBLE,  /* two AUDIO2 frames on one record */
  R_BOTH_CH,    /* both present, channels disagree */
  R_BOTH_RATE,  /* both present, rate disagrees */
  R_BOTH_ASSET, /* both present, asset disagrees */
  R_BOTH_CODEC, /* both present, legacy MP3 vs AUDIO2 WAV disagree */
  R_BOTH_NONE,  /* both present, legacy NONE alongside AUDIO2 MP3 */
  R_BAD_A2_GOOD_AUDIO, /* valid AUDIO + malformed AUDIO2: no fallback */
  R_TAIL        /* frame claims 10 bytes, image ends inside them: BOUNDS */
};

#define NREC 40u

static void build_image(void) {
  uint32_t at = begin_image(NREC);
  uint32_t strings_off;
  uint32_t records_off;

  at = put_tables(at, &strings_off);
  records_off = at;

  /* 0: legacy AUDIO only, plus a LABEL frame AFTER AUDIO so the frame rule's
   * skip arithmetic has to land correctly to find it. */
  put_core(&at, 100, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_frame_header(&at, PICA_FRAME_LABEL, 4);
  put32(&at, 0);

  /* 1: legacy codec NONE, all zero, core 0. */
  put_core(&at, 101, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, PICA_AUDIO_CHANNELS_UNKNOWN, 0u, 0u);

  /* 2: legacy mono at 48 kHz. */
  put_core(&at, 102, 3, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_MONO, 48000u, 3u);

  /* 3: no frames at all. */
  put_core(&at, 103, 0, 0);

  /* 4: legacy payload one byte short. */
  put_core(&at, 104, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, 9);
  put8(&at, PICA_AUDIO_CODEC_MP3);
  put8(&at, PICA_AUDIO_CHANNELS_STEREO);
  put32(&at, 44100u);
  put8(&at, 7);
  put8(&at, 0);
  put8(&at, 0);

  /* 5: legacy payload one byte long. */
  put_core(&at, 105, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, 11);
  put8(&at, PICA_AUDIO_CODEC_MP3);
  put8(&at, PICA_AUDIO_CHANNELS_STEREO);
  put32(&at, 44100u);
  put32(&at, 7u);
  put8(&at, 0);

  /* 6: legacy AUDIO with codec 2 (frozen enum is only 0/1). */
  put_core(&at, 106, 7, 1);
  put_audio(&at, 2, PICA_AUDIO_CHANNELS_STEREO, 44100u, 7u);

  /* 7: legacy NONE carrying a sample rate. */
  put_core(&at, 107, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, 0, 44100u, 0u);

  /* 8: legacy NONE carrying a channel count. */
  put_core(&at, 108, 0, 1);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, PICA_AUDIO_CHANNELS_STEREO, 0u, 0u);

  /* 9: legacy MP3 at 0 Hz. */
  put_core(&at, 109, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 0u, 7u);

  /* 10: legacy MP3 with no channels. */
  put_core(&at, 110, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, 0, 44100u, 7u);

  /* 11: legacy MP3 with three channels. */
  put_core(&at, 111, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, 3, 44100u, 7u);

  /* 12: legacy frame names an asset the core does not. */
  put_core(&at, 112, 7, 1);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            9u);

  /* 13: two legacy AUDIO frames on one record. */
  put_core(&at, 113, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_MONO, 48000u, 7u);

  /* 14: AUDIO2-only WAV PCM, mono, 24-bit, 48 kHz, asset 11, LABEL after. */
  put_core(&at, 114, 11, 2);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_MONO, 24, 48000u,
             11u);
  put_frame_header(&at, PICA_FRAME_LABEL, 4);
  put32(&at, 0);

  /* 15: AUDIO2-only FLAC, stereo, 16-bit, 96 kHz, asset 12. */
  put_core(&at, 115, 12, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_STEREO, 16,
             96000u, 12u);

  /* 16: AUDIO2-only MP3 (no legacy AUDIO frame). */
  put_core(&at, 116, 14, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
             44100u, 14u);

  /* 17: both frames, agreeing on MP3/44100/stereo/asset 13. */
  put_core(&at, 117, 13, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            13u);
  put_audio2(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
             44100u, 13u);

  /* 18: reserved codec ALAC at a legal 24 bits. */
  put_core(&at, 118, 15, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_ALAC, PICA_AUDIO_CHANNELS_STEREO, 24,
             48000u, 15u);

  /* 19: Vorbis at its crate's i16 profile. */
  put_core(&at, 119, 16, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_VORBIS, PICA_AUDIO_CHANNELS_MONO, 16,
             22050u, 16u);

  /* 20: AUDIO2 payload one byte short (11 payload bytes on the wire). */
  put_core(&at, 120, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO2, 11);
  put16(&at, PICA_AUDIO_CODEC_WAV);
  put8(&at, PICA_AUDIO_CHANNELS_STEREO);
  put8(&at, 16);
  put32(&at, 44100u);
  put8(&at, 7);
  put8(&at, 0);
  put8(&at, 0);

  /* 21: AUDIO2 payload one byte long (13 payload bytes on the wire). */
  put_core(&at, 121, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO2, 13);
  put16(&at, PICA_AUDIO_CODEC_WAV);
  put8(&at, PICA_AUDIO_CHANNELS_STEREO);
  put8(&at, 16);
  put32(&at, 44100u);
  put32(&at, 7u);
  put8(&at, 0);

  /* 22: AUDIO2 codec 0 (NONE is not an AUDIO2 codec). */
  put_core(&at, 122, 7, 1);
  put_audio2(&at, 0, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u, 7u);

  /* 23: AUDIO2 codec 8 (one past ALAC). */
  put_core(&at, 123, 7, 1);
  put_audio2(&at, 8, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u, 7u);

  /* 24: AUDIO2 channels 0. */
  put_core(&at, 124, 7, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, 0, 16, 44100u, 7u);

  /* 25: AUDIO2 channels 3. */
  put_core(&at, 125, 7, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, 3, 16, 44100u, 7u);

  /* 26: AUDIO2 MP3 with 8 bits (MP3 is 16 only). */
  put_core(&at, 126, 7, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 8,
             44100u, 7u);

  /* 27: AUDIO2 WAV with 12 bits (not 8/16/24/32). */
  put_core(&at, 127, 7, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 12,
             44100u, 7u);

  /* 28: AUDIO2 FLAC with 32 bits (FLAC is 8/16/24). */
  put_core(&at, 128, 7, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_FLAC, PICA_AUDIO_CHANNELS_STEREO, 32,
             44100u, 7u);

  /* 29: AUDIO2 at 0 Hz. */
  put_core(&at, 129, 7, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16, 0u,
             7u);

  /* 30: AUDIO2 asset 0 (forbidden on AUDIO2 even when the core is 0). */
  put_core(&at, 130, 0, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16,
             44100u, 0u);

  /* 31: AUDIO2 asset differs from the core's. */
  put_core(&at, 131, 7, 1);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16,
             44100u, 9u);

  /* 32: two AUDIO2 frames on one record. */
  put_core(&at, 132, 7, 2);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16,
             44100u, 7u);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_MONO, 16,
             44100u, 7u);

  /* 33: both present, channels disagree. */
  put_core(&at, 133, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_audio2(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_MONO, 16, 44100u,
             7u);

  /* 34: both present, rate disagrees. */
  put_core(&at, 134, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_audio2(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
             48000u, 7u);

  /* 35: both present, asset disagrees (AUDIO2 names 8, core 7). */
  put_core(&at, 135, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_audio2(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
             44100u, 8u);

  /* 36: both present, codec disagrees (legacy MP3 vs AUDIO2 WAV). */
  put_core(&at, 136, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_audio2(&at, PICA_AUDIO_CODEC_WAV, PICA_AUDIO_CHANNELS_STEREO, 16,
             44100u, 7u);

  /* 37: both present, legacy NONE alongside AUDIO2 MP3. */
  put_core(&at, 137, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_NONE, PICA_AUDIO_CHANNELS_UNKNOWN, 0u, 7u);
  put_audio2(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 16,
             44100u, 7u);

  /* 38: valid legacy AUDIO plus malformed AUDIO2 (codec 8): no fallback. */
  put_core(&at, 138, 7, 2);
  put_audio(&at, PICA_AUDIO_CODEC_MP3, PICA_AUDIO_CHANNELS_STEREO, 44100u,
            7u);
  put_audio2(&at, 8, PICA_AUDIO_CHANNELS_STEREO, 16, 44100u, 7u);

  /* 39: last record claims a 10-byte legacy AUDIO payload the image lacks. */
  put_core(&at, 139, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO, PICA_AUDIO_PAYLOAD_SIZE);

  finish_image(strings_off, records_off, at);
}

/* A separate one-record image whose only AUDIO2 frame claims 12 payload bytes
 * the image does not hold, for the AUDIO2 BOUNDS path. */
static void build_audio2_tail_image(void) {
  uint32_t at = begin_image(1);
  uint32_t strings_off;
  uint32_t records_off;

  at = put_tables(at, &strings_off);
  records_off = at;
  put_core(&at, 141, 7, 1);
  put_frame_header(&at, PICA_FRAME_AUDIO2, PICA_AUDIO2_PAYLOAD_SIZE);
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
  uint8_t payload[PICA_AUDIO2_PAYLOAD_SIZE + 4];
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
  banner("wire: AUDIO and AUDIO2 are registered, 14 B + 16 B per record");
  CHECK(PICA_FRAME_AUDIO == 0x000A);
  CHECK(PICA_FRAME_AUDIO2 == 0x000B);
  CHECK(pica_frame_is_known(PICA_FRAME_AUDIO) == 1);
  CHECK(pica_frame_is_known(PICA_FRAME_AUDIO2) == 1);
  CHECK(pica_frame_is_known(0x0009) == 0);
  CHECK(PICA_AUDIO_PAYLOAD_SIZE == 10);
  CHECK(PICA_AUDIO_FRAME_SIZE == 4 + PICA_AUDIO_PAYLOAD_SIZE);
  CHECK(PICA_AUDIO_FRAME_SIZE == 14);
  CHECK(PICA_AUDIO2_PAYLOAD_SIZE == 12);
  CHECK(PICA_AUDIO2_FRAME_SIZE == 4 + PICA_AUDIO2_PAYLOAD_SIZE);
  CHECK(PICA_AUDIO2_FRAME_SIZE == 16);
  CHECK(PICA_AUDIO_CODEC_NONE == 0);
  CHECK(PICA_AUDIO_CODEC_MP3 == 1);
  CHECK(PICA_AUDIO_CODEC_WAV == 2);
  CHECK(PICA_AUDIO_CODEC_FLAC == 3);
  CHECK(PICA_AUDIO_CODEC_AAC == 4);
  CHECK(PICA_AUDIO_CODEC_OPUS == 5);
  CHECK(PICA_AUDIO_CODEC_VORBIS == 6);
  CHECK(PICA_AUDIO_CODEC_ALAC == 7);
  CHECK(PICA_AUDIO_CODEC_COUNT == 8);
  CHECK(PICA_AUDIO_DEFAULT_SAMPLE_RATE == 44100u);

  build_image();
  ram.len = g_len;
  CHECK(pica_open(&io, 0, &cat) == PICA_OK);
  CHECK(cat.record_count == NREC);
  CHECK(pica_record_at(&cat, R_A2_WAV, &rec) == PICA_OK);
  CHECK(pica_record_at(&cat, R_A2_FLAC, &rec) == PICA_OK);

  /* --- 1. OK legacy fallback: AUDIO-only packs still read --- */
  banner("fallback: legacy AUDIO MP3 reads as 16-bit, fields intact");
  CHECK(pica_record_at(&cat, R_GOOD, &rec) == PICA_OK);
  CHECK(rec.audio_asset == 7u);
  CHECK(rec.frame_count == 2); /* AUDIO then LABEL */
  poison(&a);
  rc = pica_audio_at(&cat, &rec, &a);
  CHECK(rc == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_MP3);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_STEREO);
  CHECK(a.bits_per_sample == PICA_AUDIO2_BITS_MP3);
  CHECK(a.bits_per_sample == 16);
  CHECK(a.sample_rate == 44100u); /* bare Hz, not kHz */
  CHECK(a.asset == 7u);

  banner("wire: the AUDIO payload byte order is codec, channels, rate u32, asset u32");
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

  /* --- 2. legacy values --- */
  banner("fallback: 48000 Hz mono and explicit NONE still read");
  CHECK(pica_record_at(&cat, R_MONO_48K, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_MP3);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_MONO);
  CHECK(a.bits_per_sample == 16);
  CHECK(a.sample_rate == 48000u);
  CHECK(a.asset == 3u);

  CHECK(pica_record_at(&cat, R_NONE, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_NONE);
  CHECK(a.channels == 0u);
  CHECK(a.bits_per_sample == 0u);
  CHECK(a.sample_rate == 0u);
  CHECK(a.asset == 0u);

  /* --- 3. MISSING: no audio frames at all --- */
  banner("refusal: no audio frame -> MISSING, not one byte written");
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

  /* --- 4. AUDIO2: preference, fields, wire order, AUDIO2-only records --- */
  banner("copy: AUDIO2-only WAV/24-bit/48k/mono fills the struct");
  CHECK(pica_record_at(&cat, R_A2_WAV, &rec) == PICA_OK);
  CHECK(rec.audio_asset == 11u);
  CHECK(rec.frame_count == 2); /* AUDIO2 then LABEL */
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_WAV);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_MONO);
  CHECK(a.bits_per_sample == 24);
  CHECK(a.sample_rate == 48000u);
  CHECK(a.asset == 11u);

  banner("wire: AUDIO2 payload is codec u16 LE, channels u8, bits u8, rate u32, asset u32");
  CHECK(pica_frame_at(&cat, &rec, 0, &f) == PICA_OK);
  CHECK(f.id == PICA_FRAME_AUDIO2);
  CHECK(f.size == PICA_AUDIO2_PAYLOAD_SIZE);
  memset(payload, SENTINEL, sizeof(payload));
  CHECK(pica_frame_bytes(&cat, &f, 0u, payload, PICA_AUDIO2_PAYLOAD_SIZE) ==
        PICA_OK);
  CHECK(payload[0] == 2 && payload[1] == 0);      /* WAV u16 LE */
  CHECK(payload[2] == 1);                         /* mono */
  CHECK(payload[3] == 24);                        /* bits_per_sample */
  CHECK(payload[4] == 0x80 && payload[5] == 0xBB &&
        payload[6] == 0 && payload[7] == 0);      /* 48000 = 0xBB80 LE */
  CHECK(payload[8] == 11 && payload[9] == 0 && payload[10] == 0 &&
        payload[11] == 0);                        /* asset u32 */
  CHECK(payload[PICA_AUDIO2_PAYLOAD_SIZE] == SENTINEL);

  banner("walk: a frame after AUDIO2 still resolves");
  {
    uint32_t sid = 0;
    CHECK(pica_label(&cat, &rec, &sid) == PICA_OK);
    CHECK(sid == 0);
  }

  banner("copy: AUDIO2-only FLAC/16-bit/96k/stereo");
  CHECK(pica_record_at(&cat, R_A2_FLAC, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_FLAC);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_STEREO);
  CHECK(a.bits_per_sample == 16);
  CHECK(a.sample_rate == 96000u);
  CHECK(a.asset == 12u);

  banner("copy: AUDIO2-only MP3 (no legacy AUDIO) is read by new readers");
  CHECK(pica_record_at(&cat, R_A2_MP3_ONLY, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_MP3);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_STEREO);
  CHECK(a.bits_per_sample == 16);
  CHECK(a.sample_rate == 44100u);
  CHECK(a.asset == 14u);

  banner("copy: both AUDIO and AUDIO2 agreeing on MP3/shared fields");
  CHECK(pica_record_at(&cat, R_BOTH_AGREE, &rec) == PICA_OK);
  CHECK(rec.frame_count == 2);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_MP3);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_STEREO);
  CHECK(a.bits_per_sample == 16);
  CHECK(a.sample_rate == 44100u);
  CHECK(a.asset == 13u);

  banner("copy: ALAC 24-bit and Vorbis 16-bit are legal AUDIO2 sets");
  CHECK(pica_record_at(&cat, R_A2_ALAC_24, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_ALAC);
  CHECK(a.bits_per_sample == 24);
  CHECK(a.sample_rate == 48000u);

  CHECK(pica_record_at(&cat, R_A2_VORBIS, &rec) == PICA_OK);
  poison(&a);
  CHECK(pica_audio_at(&cat, &rec, &a) == PICA_OK);
  CHECK(a.codec == PICA_AUDIO_CODEC_VORBIS);
  CHECK(a.channels == PICA_AUDIO_CHANNELS_MONO);
  CHECK(a.bits_per_sample == 16);
  CHECK(a.sample_rate == 22050u);

  /* --- 5. CRC: legacy and AUDIO2 self-disagreements --- */
  banner("refusal: malformed frames -> CRC, not one byte written");
  {
    static const struct {
      uint32_t rec_index;
      const char *why;
    } cases[] = {
      {R_SHORT, "legacy payload 9 bytes"},
      {R_LONG, "legacy payload 11 bytes"},
      {R_BADCODEC, "legacy codec 2 is not in the frozen enum"},
      {R_NONE_RATE, "legacy NONE carrying a rate"},
      {R_NONE_CHAN, "legacy NONE carrying channels"},
      {R_MP3_NO_RATE, "legacy MP3 at 0 Hz"},
      {R_MP3_NO_CHAN, "legacy MP3 with 0 channels"},
      {R_MP3_3CHAN, "legacy MP3 with 3 channels"},
      {R_ASSET_MISM, "legacy asset disagrees with the core"},
      {R_DOUBLE, "two AUDIO frames"},
      {R_A2_SHORT, "AUDIO2 payload 11 bytes"},
      {R_A2_LONG, "AUDIO2 payload 13 bytes"},
      {R_A2_CODEC0, "AUDIO2 codec 0"},
      {R_A2_CODEC8, "AUDIO2 codec 8"},
      {R_A2_CH0, "AUDIO2 channels 0"},
      {R_A2_CH3, "AUDIO2 channels 3"},
      {R_A2_BITS_MP3, "MP3 with 8 bits"},
      {R_A2_BITS_WAV, "WAV with 12 bits"},
      {R_A2_BITS_FLAC, "FLAC with 32 bits"},
      {R_A2_RATE0, "AUDIO2 at 0 Hz"},
      {R_A2_ASSET0, "AUDIO2 asset 0"},
      {R_A2_ASSET_MISM, "AUDIO2 asset disagrees with the core"},
      {R_A2_DOUBLE, "two AUDIO2 frames"},
      {R_BOTH_CH, "both present, channels disagree"},
      {R_BOTH_RATE, "both present, rate disagrees"},
      {R_BOTH_ASSET, "both present, asset disagrees"},
      {R_BOTH_CODEC, "both present, codec disagrees"},
      {R_BOTH_NONE, "legacy NONE alongside AUDIO2"},
      {R_BAD_A2_GOOD_AUDIO, "malformed AUDIO2 is not hidden by AUDIO"},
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

  /* --- 9. AUDIO2 BOUNDS in a separate one-record image --- */
  banner("refusal: AUDIO2 payload outside the image -> BOUNDS");
  build_audio2_tail_image();
  ram.len = g_len;
  {
    pica_cat_t cat2;
    CHECK(pica_open(&io, 0, &cat2) == PICA_OK);
    CHECK(pica_record_at(&cat2, 0, &rec) == PICA_OK);
    poison(&a);
    CHECK(pica_audio_at(&cat2, &rec, &a) == PICA_ERR_BOUNDS);
    CHECK(still_poisoned(&a));
  }

  if (g_fail == 0) {
    printf("PASS test_audio: %d checks\n", g_count);
    return 0;
  }
  printf("FAIL test_audio: %d/%d checks failed\n", g_fail, g_count);
  return 1;
}
