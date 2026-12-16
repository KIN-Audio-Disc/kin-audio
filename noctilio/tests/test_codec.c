/**
 * @file test_codec.c
 * @brief Tests for Noctilio codec layer: honest WAV parsing (I10).
 *
 * Drives a full one-second decode: every read chunk is checked for shape
 * (decoded count), sample-exactness against the encoded tone, non-silence,
 * and monotone position advance to EOF. Seek is covered SAMPLE-EXACTLY
 * (the old 44-byte WAV header offset defect is fixed: decode_seek adds the
 * data-chunk offset, so post-seek reads align with the source).
 *
 * Additional I10 fixtures: a 44.1 kHz mono WAV and a 22.05 kHz stereo WAV
 * with exact sample patterns, asserting the reported metadata (sample
 * rate, channels, frames, duration) and sample-exact seeks; malformed and
 * unsupported WAV variants (bad magic, truncation, missing data, IEEE
 * float, 24-bit, 3-channel) all return NOCTILIO_ERR_CODEC instead of
 * invented metadata; MP3/FLAC/Opus have no decoder and return
 * NOCTILIO_ERR_NOT_IMPLEMENTED, and Opus ENCODE is refused the same way
 * (negative control: no headerless PCM written to a .opus path).
 *
 * EOF is a named status: a short final read returns NOCTILIO_ERR_EOF with a
 * valid (possibly zero) frame count, while a full read stays NOCTILIO_OK
 * (test_decode_eof_status). Every full-decode loop below consumes that
 * partial count before treating EOF as the end of stream.
 */

#include "noctilio/noctilio.h"

#include "noc_test_tmp.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TEST_SR 48000u
#define TEST_FRAMES TEST_SR /* 1 second */
#define TEST_TONE_HZ 480.0f
/* Per-process paths (see noc_test_tmp.h): two overlapping gate runs used to
 * write and read the same /tmp files, which showed up as an unexplained
 * CODEC/NOT_FOUND failure. */
static char g_test_path[128];
#define TEST_PATH g_test_path
#define READ_CHUNK 256u

/* ── Minimal raw WAV writer (arbitrary rate/channels, optional junk) ────
 * Writes a 16-bit PCM RIFF file with an optional unknown chunk ahead of
 * fmt (proves the parser skips what it does not understand). */

static void wr_u16(FILE *fp, uint16_t v) {
  uint8_t b[2] = {(uint8_t)(v & 0xffu), (uint8_t)((v >> 8) & 0xffu)};
  assert(fwrite(b, 1, 2, fp) == 2);
}

static void wr_u32(FILE *fp, uint32_t v) {
  uint8_t b[4] = {(uint8_t)(v & 0xffu), (uint8_t)((v >> 8) & 0xffu),
                  (uint8_t)((v >> 16) & 0xffu), (uint8_t)((v >> 24) & 0xffu)};
  assert(fwrite(b, 1, 4, fp) == 4);
}

static void write_raw_wav(const char *path, uint32_t sr, uint16_t ch,
                           const int16_t *pcm, uint32_t frames, bool junk_first) {
  FILE *fp = fopen(path, "wb");
  assert(fp);
  uint32_t data_bytes = frames * (uint32_t)ch * 2u;
  uint32_t junk = junk_first ? 12u : 0u; /* "JUNK" + size + 4 payload bytes */
  /* sizes: 4 (WAVE) + junk + (8 + 16 fmt) + (8 + data) */
  uint32_t riff_size = 4u + junk + 24u + 8u + data_bytes;

  assert(fwrite("RIFF", 1, 4, fp) == 4);
  wr_u32(fp, riff_size);
  assert(fwrite("WAVE", 1, 4, fp) == 4);
  if (junk_first) {
    assert(fwrite("JUNK", 1, 4, fp) == 4);
    wr_u32(fp, 4u);
    assert(fwrite("pad!", 1, 4, fp) == 4);
  }
  assert(fwrite("fmt ", 1, 4, fp) == 4);
  wr_u32(fp, 16u);
  wr_u16(fp, 1u); /* PCM */
  wr_u16(fp, ch);
  wr_u32(fp, sr);
  wr_u32(fp, sr * (uint32_t)ch * 2u);
  wr_u16(fp, (uint16_t)(ch * 2u));
  wr_u16(fp, 16u);
  assert(fwrite("data", 1, 4, fp) == 4);
  wr_u32(fp, data_bytes);
  assert(fwrite(pcm, sizeof(int16_t), (size_t)frames * ch, fp) ==
                (size_t)frames * ch);
  fclose(fp);
}

static noctilio_stereo_f32_t *g_tone;

static void gen_tone(void) {
  uint32_t i;
  g_tone = (noctilio_stereo_f32_t *)malloc(
      TEST_FRAMES * sizeof(noctilio_stereo_f32_t));
  assert(g_tone);
  for (i = 0; i < TEST_FRAMES; i++) {
    float t = (float)i / (float)TEST_SR;
    float s = sinf(2.0f * (float)M_PI * TEST_TONE_HZ * t);
    g_tone[i].left = s;
    g_tone[i].right = s;
  }
}

static void encode_fixture(void) {
  noctilio_codec_ctx_t *enc;
  noctilio_err_t err = noctilio_encode_open(TEST_PATH, NOCTILIO_CODEC_WAV,
                                            TEST_SR, &enc);
  assert(err == NOCTILIO_OK);
  err = noctilio_encode_write(enc, g_tone, TEST_FRAMES);
  assert(err == NOCTILIO_OK);
  noctilio_encode_close(enc);
}

/* Peak absolute sample in a chunk (non-silence check). */
static float chunk_peak(const noctilio_stereo_f32_t *buf, uint32_t n) {
  float peak = 0.0f;
  uint32_t i;
  for (i = 0; i < n; i++) {
    float a = fabsf(buf[i].left);
    float b = fabsf(buf[i].right);
    if (a > peak)
      peak = a;
    if (b > peak)
      peak = b;
  }
  return peak;
}

static void check_chunk_matches(const noctilio_stereo_f32_t *buf,
                                uint32_t offset, uint32_t n) {
  uint32_t i;
  for (i = 0; i < n; i++) {
    /* S16 roundtrip quantises to ~3e-5; 0.01 is generous but still
     * sample-meaningful. */
    assert(fabsf(buf[i].left - g_tone[offset + i].left) < 0.01f);
    assert(fabsf(buf[i].right - g_tone[offset + i].right) < 0.01f);
  }
}

static void test_wav_roundtrip(void) {
  noctilio_codec_ctx_t *dec;
  noctilio_meta_t meta;
  noctilio_err_t err = noctilio_decode_open(TEST_PATH, NOCTILIO_CODEC_WAV,
                                            &dec, &meta);
  assert(err == NOCTILIO_OK);
  assert(meta.sample_rate == TEST_SR);
  assert(meta.channels == 2);
  assert(meta.bit_depth == 16);
  assert(meta.frames == TEST_FRAMES);
  assert(meta.duration_ms == 1000u);

  /* Full decode: every chunk checked for shape, content, non-silence,
   * and monotone position advance; total must equal the encoded second. */
  {
    noctilio_stereo_f32_t buf[READ_CHUNK];
    uint32_t offset = 0;
    for (;;) {
      uint32_t decoded = 0;
      err = noctilio_decode_read(dec, buf, READ_CHUNK, &decoded);
      assert(err == NOCTILIO_OK || err == NOCTILIO_ERR_EOF);
      if (decoded == 0) {
        assert(err == NOCTILIO_ERR_EOF); /* zero frames at EOF is EOF */
        break;
      }
      assert(decoded <= READ_CHUNK);
      assert(offset + decoded <= TEST_FRAMES);
      check_chunk_matches(buf, offset, decoded);
      /* A 256-frame window always spans >2 periods of the 480 Hz tone
       * (period = 100 frames), so the peak must be near full scale. */
      assert(chunk_peak(buf, decoded) > 0.5f);
      /* Monotone advance: each read moves the stream forward. */
      assert(decoded > 0);
      offset += decoded;
      if (err == NOCTILIO_ERR_EOF)
        break; /* short final chunk: count was valid, stream is done */
    }
    assert(offset == TEST_FRAMES);
  }

  noctilio_decode_close(dec);

  /* First frame still matches (the original frame-0 assertion, kept). */
  {
    uint32_t decoded = 0;
    noctilio_stereo_f32_t buf[READ_CHUNK];
    assert(noctilio_decode_open(TEST_PATH, NOCTILIO_CODEC_WAV, &dec,
                                &meta) == NOCTILIO_OK);
    assert(noctilio_decode_read(dec, buf, READ_CHUNK, &decoded) ==
           NOCTILIO_OK);
    assert(decoded > 0);
    assert(fabsf(buf[0].left - g_tone[0].left) < 0.01f);
    assert(fabsf(buf[0].right - g_tone[0].right) < 0.01f);
    noctilio_decode_close(dec);
  }
  PASS();
}

static void test_decode_seek(void) {
  /* Sample-exactness after seek: the data-chunk offset is honoured, so a
   * seek to frame k lands exactly on source frame k (pre-fix this was off
   * by the 44-byte header = 11 stereo frames). */
  noctilio_codec_ctx_t *dec;
  noctilio_meta_t meta;
  noctilio_stereo_f32_t buf[READ_CHUNK];
  uint32_t decoded = 0;

  assert(noctilio_decode_open(TEST_PATH, NOCTILIO_CODEC_WAV, &dec, &meta) ==
         NOCTILIO_OK);

  /* Seek back to the start of the stream: first frames match. */
  assert(noctilio_decode_seek(dec, 0) == NOCTILIO_OK);
  assert(noctilio_decode_read(dec, buf, READ_CHUNK, &decoded) ==
         NOCTILIO_OK);
  assert(decoded == READ_CHUNK);
  check_chunk_matches(buf, 0, decoded);

  /* Seek to mid-file: sample-exact, not just structural. */
  assert(noctilio_decode_seek(dec, TEST_FRAMES / 2u) == NOCTILIO_OK);
  assert(noctilio_decode_read(dec, buf, READ_CHUNK, &decoded) ==
         NOCTILIO_OK);
  assert(decoded == READ_CHUNK);
  check_chunk_matches(buf, TEST_FRAMES / 2u, decoded);

  /* An odd frame (not chunk-aligned) lands exactly too. */
  assert(noctilio_decode_seek(dec, 12345u) == NOCTILIO_OK);
  assert(noctilio_decode_read(dec, buf, READ_CHUNK, &decoded) ==
         NOCTILIO_OK);
  assert(decoded == READ_CHUNK);
  check_chunk_matches(buf, 12345u, decoded);

  /* After seeking near the end, the stream still terminates cleanly. */
  assert(noctilio_decode_seek(dec, TEST_FRAMES - 1u) == NOCTILIO_OK);
  {
    uint32_t total = 0;
    for (;;) {
      noctilio_err_t err = noctilio_decode_read(dec, buf, READ_CHUNK, &decoded);
      assert(err == NOCTILIO_OK || err == NOCTILIO_ERR_EOF);
      if (decoded == 0) {
        assert(err == NOCTILIO_ERR_EOF);
        break;
      }
      total += decoded;
      assert(total <= READ_CHUNK * 2u); /* must hit EOF promptly */
      if (err == NOCTILIO_ERR_EOF)
        break;
    }
    assert(total == 1u);
    assert(fabsf(buf[0].left - g_tone[TEST_FRAMES - 1u].left) < 0.01f);
  }

  /* Bad arguments are rejected, not crashed on. No open stream -> STATE. */
  assert(noctilio_decode_seek(NULL, 0) == NOCTILIO_ERR_STATE);

  noctilio_decode_close(dec);
  printf("  PASS: %s\n", __func__);
}

/* ── I10: 44.1 kHz mono fixture — exact pattern, exact metadata ──────── */

#define MONO_SR 44100u
#define MONO_FRAMES 5000u
static char g_mono_path[128];
#define MONO_PATH g_mono_path

static int16_t g_mono[MONO_FRAMES];

static void gen_mono_pattern(void) {
  /* Deterministic full-range pattern (not a sine: every frame differs, so
   * any misalignment is caught by exact comparison). */
  for (uint32_t i = 0; i < MONO_FRAMES; i++) {
    uint32_t v = (i * 7919u + 12345u) % 65536u;
    g_mono[i] = (int16_t)(v - 32768u);
  }
}

static float s16_to_f32(int16_t s) { return (float)s * (1.0f / 32768.0f); }

static void test_wav_44100_mono(void) {
  gen_mono_pattern();
  write_raw_wav(MONO_PATH, MONO_SR, 1u, g_mono, MONO_FRAMES, true);

  noctilio_codec_ctx_t *dec;
  noctilio_meta_t meta;
  assert(noctilio_decode_open(MONO_PATH, NOCTILIO_CODEC_WAV, &dec, &meta) ==
         NOCTILIO_OK);
  /* Truthful metadata: the old code hardwired 48000/stereo and zeroed the
   * rest. Pre-fix this fails on sample_rate, channels, and frames. */
  assert(meta.sample_rate == MONO_SR);
  assert(meta.channels == 1u);
  assert(meta.bit_depth == 16u);
  assert(meta.frames == MONO_FRAMES);
  assert(meta.duration_ms == (uint32_t)((uint64_t)MONO_FRAMES * 1000u / MONO_SR));

  /* Full decode is sample-EXACT (mono upmixed L=R), not tolerant. */
  {
    noctilio_stereo_f32_t buf[READ_CHUNK];
    uint32_t offset = 0;
    for (;;) {
      uint32_t decoded = 0;
      noctilio_err_t err = noctilio_decode_read(dec, buf, READ_CHUNK, &decoded);
      assert(err == NOCTILIO_OK || err == NOCTILIO_ERR_EOF);
      if (decoded == 0) {
        assert(err == NOCTILIO_ERR_EOF);
        break;
      }
      assert(offset + decoded <= MONO_FRAMES);
      for (uint32_t i = 0; i < decoded; i++) {
        float expect = s16_to_f32(g_mono[offset + i]);
        assert(buf[i].left == expect);
        assert(buf[i].right == expect);
      }
      offset += decoded;
      if (err == NOCTILIO_ERR_EOF)
        break;
    }
    assert(offset == MONO_FRAMES);
  }

  /* Seeks land sample-exactly, mid-file and at an odd frame. */
  {
    noctilio_stereo_f32_t buf[READ_CHUNK];
    uint32_t decoded = 0;
    assert(noctilio_decode_seek(dec, 2500u) == NOCTILIO_OK);
    assert(noctilio_decode_read(dec, buf, READ_CHUNK, &decoded) == NOCTILIO_OK);
    assert(decoded == READ_CHUNK);
    for (uint32_t i = 0; i < decoded; i++) {
      float expect = s16_to_f32(g_mono[2500u + i]);
      assert(buf[i].left == expect);
      assert(buf[i].right == expect);
    }
    assert(noctilio_decode_seek(dec, 4999u) == NOCTILIO_OK);
    assert(noctilio_decode_read(dec, buf, READ_CHUNK, &decoded) == NOCTILIO_OK);
    assert(decoded == 1u);
    assert(buf[0].left == s16_to_f32(g_mono[4999u]));
  }
  noctilio_decode_close(dec);

  /* Track layer inherits the truthful length (5000 frames, not the
   * duration-truncated 4983 the old metadata implied). */
  {
    noctilio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = MONO_SR;
    cfg.buffer_frames = 256;
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, MONO_PATH) == NOCTILIO_OK);
    assert(noctilio_track_length_frames(0) == MONO_FRAMES);
    noctilio_track_t s;
    assert(noctilio_track_get_state(0, &s) == NOCTILIO_OK);
    assert(s.sample_rate == MONO_SR);
    assert(s.channels == 1u);
    noctilio_shutdown();
  }

  remove(MONO_PATH);
  PASS();
}

/* ── I10: 22.05 kHz stereo fixture ────────────────────────────────────── */

#define STEREO22_SR 22050u
#define STEREO22_FRAMES 3000u
static char g_stereo22_path[128];
#define STEREO22_PATH g_stereo22_path

static int16_t g_st22[STEREO22_FRAMES * 2u];

static void test_wav_22050_stereo(void) {
  for (uint32_t i = 0; i < STEREO22_FRAMES; i++) {
    g_st22[2u * i] = (int16_t)(((i * 104729u) % 65536u) - 32768u);
    g_st22[2u * i + 1u] = (int16_t)(((i * 1299709u + 7u) % 65536u) - 32768u);
  }
  write_raw_wav(STEREO22_PATH, STEREO22_SR, 2u, g_st22, STEREO22_FRAMES, false);

  noctilio_codec_ctx_t *dec;
  noctilio_meta_t meta;
  assert(noctilio_decode_open(STEREO22_PATH, NOCTILIO_CODEC_WAV, &dec, &meta) ==
         NOCTILIO_OK);
  assert(meta.sample_rate == STEREO22_SR);
  assert(meta.channels == 2u);
  assert(meta.bit_depth == 16u);
  assert(meta.frames == STEREO22_FRAMES);
  assert(meta.duration_ms == (uint32_t)((uint64_t)STEREO22_FRAMES * 1000u / STEREO22_SR));

  {
    noctilio_stereo_f32_t buf[READ_CHUNK];
    uint32_t offset = 0;
    for (;;) {
      uint32_t decoded = 0;
      noctilio_err_t err = noctilio_decode_read(dec, buf, READ_CHUNK, &decoded);
      assert(err == NOCTILIO_OK || err == NOCTILIO_ERR_EOF);
      if (decoded == 0) {
        assert(err == NOCTILIO_ERR_EOF);
        break;
      }
      assert(offset + decoded <= STEREO22_FRAMES);
      for (uint32_t i = 0; i < decoded; i++) {
        assert(buf[i].left == s16_to_f32(g_st22[2u * (offset + i)]));
        assert(buf[i].right == s16_to_f32(g_st22[2u * (offset + i) + 1u]));
      }
      offset += decoded;
      if (err == NOCTILIO_ERR_EOF)
        break;
    }
    assert(offset == STEREO22_FRAMES);
  }

  assert(noctilio_decode_seek(dec, 1001u) == NOCTILIO_OK);
  {
    noctilio_stereo_f32_t buf[READ_CHUNK];
    uint32_t decoded = 0;
    assert(noctilio_decode_read(dec, buf, READ_CHUNK, &decoded) == NOCTILIO_OK);
    assert(decoded == READ_CHUNK);
    for (uint32_t i = 0; i < decoded; i++) {
      assert(buf[i].left == s16_to_f32(g_st22[2u * (1001u + i)]));
      assert(buf[i].right == s16_to_f32(g_st22[2u * (1001u + i) + 1u]));
    }
  }
  noctilio_decode_close(dec);
  remove(STEREO22_PATH);
  PASS();
}

/* ── I10: malformed / unsupported files fail loudly ───────────────────── */

static void write_bytes(const char *path, const uint8_t *b, size_t n) {
  FILE *fp = fopen(path, "wb");
  assert(fp);
  assert(fwrite(b, 1, n, fp) == n);
  fclose(fp);
}

static void test_wav_malformed(void) {
  noctilio_codec_ctx_t *dec = NULL;
  noctilio_meta_t meta;
  char p[128];
  noc_tmp_path(p, sizeof(p), "codec_bad.wav");

  /* Not RIFF at all. */
  {
    const uint8_t b[] = "NOPE-NOT-A-WAVE-FILE................";
    write_bytes(p, b, sizeof(b));
    assert(noctilio_decode_open(p, NOCTILIO_CODEC_WAV, &dec, &meta) ==
           NOCTILIO_ERR_CODEC);
  }
  /* Truncated mid-header. */
  {
    const uint8_t b[] = "RIFF\x10\x00\x00\x00WAVEfmt ";
    write_bytes(p, b, sizeof(b));
    assert(noctilio_decode_open(p, NOCTILIO_CODEC_WAV, &dec, &meta) ==
           NOCTILIO_ERR_CODEC);
  }
  /* RIFF+fmt but no data chunk. */
  {
    FILE *fp = fopen(p, "wb");
    assert(fp);
    assert(fwrite("RIFF", 1, 4, fp) == 4);
    wr_u32(fp, 28u);
    assert(fwrite("WAVE", 1, 4, fp) == 4);
    assert(fwrite("fmt ", 1, 4, fp) == 4);
    wr_u32(fp, 16u);
    wr_u16(fp, 1u);
    wr_u16(fp, 2u);
    wr_u32(fp, 48000u);
    wr_u32(fp, 48000u * 4u);
    wr_u16(fp, 4u);
    wr_u16(fp, 16u);
    fclose(fp);
    assert(noctilio_decode_open(p, NOCTILIO_CODEC_WAV, &dec, &meta) ==
           NOCTILIO_ERR_CODEC);
  }
  /* IEEE float (format 3), 24-bit PCM, and 3 channels: all unsupported. */
  {
    int16_t pcm[8] = {0};
    /* Build a valid 16-bit stereo file, then patch one fmt field. */
    write_raw_wav(p, 48000u, 2u, pcm, 4u, false);
    FILE *fp = fopen(p, "r+b");
    assert(fp);
    /* fmt body starts at byte 20: format tag at +0, channels at +2,
     * bits per sample at +14. */
    assert(fseek(fp, 20, SEEK_SET) == 0);
    wr_u16(fp, 3u); /* IEEE float */
    fclose(fp);
    assert(noctilio_decode_open(p, NOCTILIO_CODEC_WAV, &dec, &meta) ==
           NOCTILIO_ERR_CODEC);

    fp = fopen(p, "r+b");
    assert(fp);
    assert(fseek(fp, 20, SEEK_SET) == 0);
    wr_u16(fp, 1u); /* back to PCM */
    assert(fseek(fp, 34, SEEK_SET) == 0);
    wr_u16(fp, 24u); /* 24-bit */
    fclose(fp);
    assert(noctilio_decode_open(p, NOCTILIO_CODEC_WAV, &dec, &meta) ==
           NOCTILIO_ERR_CODEC);

    fp = fopen(p, "r+b");
    assert(fp);
    assert(fseek(fp, 34, SEEK_SET) == 0);
    wr_u16(fp, 16u); /* back to 16-bit */
    assert(fseek(fp, 22, SEEK_SET) == 0);
    wr_u16(fp, 3u); /* 3 channels */
    fclose(fp);
    assert(noctilio_decode_open(p, NOCTILIO_CODEC_WAV, &dec, &meta) ==
           NOCTILIO_ERR_CODEC);
  }

  remove(p);
  PASS();
}

/* ── I10: declared-but-undecodable codecs say NOT_IMPLEMENTED ─────────── */

static void test_lossy_not_implemented(void) {
  noctilio_codec_ctx_t *dec = NULL;
  noctilio_meta_t meta;
  static const char *exts[] = {"mp3", "flac", "opus"};
  char path[64];
  for (unsigned k = 0; k < 3; k++) {
    snprintf(path, sizeof(path), "/tmp/noc_codec_dummy_%ld.%s", (long)getpid(),
             exts[k]);
    FILE *fp = fopen(path, "wb");
    assert(fp);
    assert(fwrite("dummy", 1, 5, fp) == 5);
    fclose(fp);
    /* Auto-detected from the extension: no decoder in this library. */
    assert(noctilio_decode_open(path, NOCTILIO_CODEC_NONE, &dec, &meta) ==
           NOCTILIO_ERR_NOT_IMPLEMENTED);
    /* Explicit type on a real WAV is equally unimplemented. */
    assert(noctilio_decode_open(TEST_PATH, k == 0 ? NOCTILIO_CODEC_MP3
                               : k == 1           ? NOCTILIO_CODEC_FLAC
                                                  : NOCTILIO_CODEC_OPUS,
                               &dec, &meta) == NOCTILIO_ERR_NOT_IMPLEMENTED);
    remove(path);
  }
  /* Missing files are still IO errors, whatever the extension. */
  assert(noctilio_decode_open("/tmp/noctilio_no_such_file.mp3", NOCTILIO_CODEC_NONE,
                              &dec, &meta) == NOCTILIO_ERR_IO);
  PASS();
}

/* ── I11: Opus encode is REFUSED, never silently written as PCM ───────── */

/* Negative control: a caller asking for Opus must get a documented error.
 * Before the fix this opened "successfully" and wrote raw S16 PCM into the
 * .opus path with no container, so this asserts both the refusal AND that
 * no file was created. */
static void test_encode_opus_refused(void) {
  noctilio_codec_ctx_t *enc = NULL;
  char path[64];
  snprintf(path, sizeof(path), "/tmp/noc_codec_opus_refused_%ld.opus",
           (long)getpid());
  remove(path);
  assert(noctilio_encode_open(path, NOCTILIO_CODEC_OPUS, TEST_SR, &enc) ==
         NOCTILIO_ERR_NOT_IMPLEMENTED);
  assert(enc == NULL);
  FILE *fp = fopen(path, "rb");
  assert(fp == NULL); /* refused before fopen: no headerless PCM on disk */
  if (fp) fclose(fp);
  PASS();
}

/* ── EOF status: a short final read hands back its frames ────────────── */

#define EOF_FRAMES 5u
static char g_eof_path[128];
#define EOF_PATH g_eof_path

static void test_decode_eof_status(void) {
  static int16_t pcm[EOF_FRAMES * 2u];
  noctilio_codec_ctx_t *dec = NULL;
  noctilio_meta_t meta;
  noctilio_stereo_f32_t buf[16];
  uint32_t decoded = 0;

  for (uint32_t i = 0; i < EOF_FRAMES; i++) {
    pcm[2u * i]     = (int16_t)(1000 + (int)i * 1000);
    pcm[2u * i + 1] = (int16_t)(-1000 - (int)i * 1000);
  }
  write_raw_wav(EOF_PATH, TEST_SR, 2u, pcm, EOF_FRAMES, false);
  /* Declare 20 frames while only 5 are on disk — a genuinely short final
   * read. No JUNK chunk, fmt body at 20..35, so the data size sits at 40. */
  {
    FILE *fp = fopen(EOF_PATH, "r+b");
    assert(fp);
    assert(fseek(fp, 40, SEEK_SET) == 0);
    wr_u32(fp, 20u * 2u * 2u); /* 20 stereo S16 frames, declared */
    fclose(fp);
  }

  assert(noctilio_decode_open(EOF_PATH, NOCTILIO_CODEC_WAV, &dec, &meta) ==
         NOCTILIO_OK);
  assert(meta.frames == 20u); /* declared length, reported honestly */

  /* (b) a full read stays NOCTILIO_OK with the exact requested count. */
  assert(noctilio_decode_read(dec, buf, 3u, &decoded) == NOCTILIO_OK);
  assert(decoded == 3u);
  for (uint32_t i = 0; i < decoded; i++) {
    assert(buf[i].left == s16_to_f32(pcm[2u * i]));
    assert(buf[i].right == s16_to_f32(pcm[2u * i + 1u]));
  }

  /* (a) short final read: NOCTILIO_ERR_EOF, but every available frame is
   * written and counted (2 physical frames remain after the first read). */
  decoded = 0;
  assert(noctilio_decode_read(dec, buf, 10u, &decoded) == NOCTILIO_ERR_EOF);
  assert(decoded == EOF_FRAMES - 3u);
  for (uint32_t i = 0; i < decoded; i++) {
    assert(buf[i].left == s16_to_f32(pcm[2u * (3u + i)]));
    assert(buf[i].right == s16_to_f32(pcm[2u * (3u + i) + 1u]));
  }

  /* Already at the end: EOF with a zero count is still EOF, not OK. */
  decoded = 99u;
  assert(noctilio_decode_read(dec, buf, 10u, &decoded) == NOCTILIO_ERR_EOF);
  assert(decoded == 0u);

  noctilio_decode_close(dec);
  remove(EOF_PATH);
  PASS();
}

/* ── Per-decoder format query: same metadata, inert cursor ──────────── */

static void test_decode_get_format(void) {
  noctilio_codec_ctx_t *dec = NULL, *enc = NULL;
  noctilio_meta_t from_open, from_getter;
  noctilio_stereo_f32_t buf[16];
  uint32_t decoded = 0;
  char enc_path[128];

  assert(noctilio_decode_open(TEST_PATH, NOCTILIO_CODEC_WAV, &dec,
                              &from_open) == NOCTILIO_OK);

  /* (a) getter reports exactly what open reported (all fields, including
   * the zeroed ones), and repeated queries agree. */
  assert(noctilio_decode_get_format(dec, &from_getter) == NOCTILIO_OK);
  assert(memcmp(&from_open, &from_getter, sizeof(from_open)) == 0);
  assert(from_getter.sample_rate == TEST_SR);
  assert(from_getter.channels == 2u);
  assert(from_getter.bit_depth == 16u);
  assert(from_getter.frames == TEST_FRAMES);
  assert(from_getter.duration_ms == 1000u);
  assert(noctilio_decode_get_format(dec, &from_getter) == NOCTILIO_OK);
  assert(memcmp(&from_open, &from_getter, sizeof(from_open)) == 0);

  /* (b) querying did not consume a frame: the next read starts at frame 0. */
  assert(noctilio_decode_read(dec, buf, 16u, &decoded) == NOCTILIO_OK);
  assert(decoded == 16u);
  check_chunk_matches(buf, 0u, decoded);

  /* (c) NULL arguments are a parameter error, not a state error. */
  assert(noctilio_decode_get_format(NULL, &from_getter) == NOCTILIO_ERR_PARAM);
  assert(noctilio_decode_get_format(dec, NULL) == NOCTILIO_ERR_PARAM);
  assert(noctilio_decode_get_format(NULL, NULL) == NOCTILIO_ERR_PARAM);
  noctilio_decode_close(dec);

  /* An encoder context is not an open decoder: no fabricated format. */
  noc_tmp_path(enc_path, sizeof(enc_path), "codec_format_encode.wav");
  assert(noctilio_encode_open(enc_path, NOCTILIO_CODEC_WAV, TEST_SR,
                              &enc) == NOCTILIO_OK);
  assert(noctilio_decode_get_format(enc, &from_getter) == NOCTILIO_ERR_STATE);
  noctilio_encode_close(enc);
  remove(enc_path);
  PASS();
}

/* ── Caller-owned source decode: in-memory WAV, deliberately short reads ──
 * No binary fixture and no file: the WAV is assembled byte by byte in a
 * static buffer, then fed through a callback that returns at most 3 bytes
 * per call. The instance is static storage owned by this test; close must
 * end the decode without freeing or invalidating it. */

#define SRC_FRAMES 11u
static noctilio_codec_instance_t g_src_instance;

typedef struct {
  const uint8_t *data;
  size_t len;
  size_t pos;
  uint32_t max_chunk;
  uint32_t calls;
  bool violate;
} mem_source_t;

static uint32_t mem_source_read(void *user, uint8_t *dst, uint32_t capacity) {
  mem_source_t *s = (mem_source_t *)user;
  uint32_t n;
  s->calls++;
  if (s->violate)
    return capacity + 1u; /* contract violation, not data */
  n = capacity < s->max_chunk ? capacity : s->max_chunk;
  if ((size_t)n > s->len - s->pos)
    n = (uint32_t)(s->len - s->pos);
  memcpy(dst, s->data + s->pos, n);
  s->pos += n;
  return n;
}

static void mem_put_u16(uint8_t *b, size_t *n, uint16_t v) {
  b[(*n)++] = (uint8_t)(v & 0xffu);
  b[(*n)++] = (uint8_t)(v >> 8);
}

static void mem_put_u32(uint8_t *b, size_t *n, uint32_t v) {
  b[(*n)++] = (uint8_t)(v & 0xffu);
  b[(*n)++] = (uint8_t)((v >> 8) & 0xffu);
  b[(*n)++] = (uint8_t)((v >> 16) & 0xffu);
  b[(*n)++] = (uint8_t)(v >> 24);
}

static void mem_put_tag(uint8_t *b, size_t *n, const char *tag) {
  memcpy(b + *n, tag, 4);
  *n += 4u;
}

static int16_t src_pcm(uint32_t frame, unsigned ch) {
  /* ch 0 = left, ch 1 = right; distinct patterns so a swapped pair fails. */
  uint32_t v = frame * 997u + 1u + ch * 33301u;
  return (int16_t)(uint16_t)v;
}

static size_t build_source_wav(uint8_t *b, uint32_t declared_frames) {
  size_t n = 0u;
  uint32_t data_bytes = declared_frames * 4u; /* stereo S16 */
  mem_put_tag(b, &n, "RIFF");
  mem_put_u32(b, &n, 36u + data_bytes);
  mem_put_tag(b, &n, "WAVE");
  mem_put_tag(b, &n, "fmt ");
  mem_put_u32(b, &n, 16u);
  mem_put_u16(b, &n, 1u); /* PCM */
  mem_put_u16(b, &n, 2u); /* stereo */
  mem_put_u32(b, &n, TEST_SR);
  mem_put_u32(b, &n, TEST_SR * 4u);
  mem_put_u16(b, &n, 4u);
  mem_put_u16(b, &n, 16u);
  mem_put_tag(b, &n, "data");
  mem_put_u32(b, &n, data_bytes);
  for (uint32_t i = 0; i < SRC_FRAMES; i++) {
    mem_put_u16(b, &n, (uint16_t)src_pcm(i, 0));
    mem_put_u16(b, &n, (uint16_t)src_pcm(i, 1));
  }
  return n;
}

static void check_source_frames(const noctilio_stereo_f32_t *buf,
                                uint32_t first, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    assert(buf[i].left == s16_to_f32(src_pcm(first + i, 0)));
    assert(buf[i].right == s16_to_f32(src_pcm(first + i, 1)));
  }
}

static void test_source_decode(void) {
  /* Declare 6 frames more than the buffer actually holds: a short final
   * read then exercises EOF-with-valid-count on the source path. */
  uint8_t wav[64u + SRC_FRAMES * 4u];
  size_t len = build_source_wav(wav, SRC_FRAMES + 6u);
  noctilio_meta_t meta, queried;
  noctilio_stereo_f32_t buf[8];
  uint32_t decoded;
  noctilio_codec_ctx_t *ctx;
  mem_source_t src;

  memset(&g_src_instance, 0xa5, sizeof(g_src_instance));
  src.data = wav; src.len = len; src.pos = 0u;
  src.max_chunk = 3u; src.calls = 0u; src.violate = false;
  assert(noctilio_decode_open_source(&g_src_instance, mem_source_read, &src,
                                     &meta) == NOCTILIO_OK);
  /* The header parse alone needed several short callback calls. */
  assert(src.calls > 4u);
  assert(meta.sample_rate == TEST_SR);
  assert(meta.channels == 2u);
  assert(meta.bit_depth == 16u);
  assert(meta.frames == SRC_FRAMES + 6u); /* declared, reported honestly */
  assert(meta.duration_ms == (SRC_FRAMES + 6u) * 1000u / TEST_SR);

  ctx = (noctilio_codec_ctx_t *)g_src_instance.bytes;
  assert(noctilio_decode_get_format(ctx, &queried) == NOCTILIO_OK);
  assert(memcmp(&meta, &queried, sizeof(meta)) == 0);

  decoded = 99u;
  assert(noctilio_decode_read(ctx, buf, 4u, &decoded) == NOCTILIO_OK);
  assert(decoded == 4u);
  check_source_frames(buf, 0u, decoded);

  /* Final read is short: EOF with a VALID partial count, then a clean
   * zero-count EOF — exactly the path decoder's status contract. */
  decoded = 0u;
  assert(noctilio_decode_read(ctx, buf, 8u, &decoded) == NOCTILIO_ERR_EOF);
  assert(decoded == SRC_FRAMES - 4u);
  check_source_frames(buf, 4u, decoded);
  decoded = 99u;
  assert(noctilio_decode_read(ctx, buf, 8u, &decoded) == NOCTILIO_ERR_EOF);
  assert(decoded == 0u);

  /* Forward-only: no seek callback is invented for a byte source. */
  assert(noctilio_decode_seek(ctx, 0u) == NOCTILIO_ERR_NOT_IMPLEMENTED);
  /* The format query never moves the cursor and still agrees with open. */
  assert(noctilio_decode_get_format(ctx, &queried) == NOCTILIO_OK);
  assert(memcmp(&meta, &queried, sizeof(meta)) == 0);

  noctilio_decode_close(ctx);
  /* Caller memory is still ours after close (also an ASan use-after-free
   * check): the instance is writable and readable, not a dangling pointer. */
  for (size_t k = 0; k < sizeof(g_src_instance.bytes); k++)
    g_src_instance.bytes[k] = (uint8_t)(k * 7u);
  for (size_t k = 0; k < sizeof(g_src_instance.bytes); k++)
    assert(g_src_instance.bytes[k] == (uint8_t)(k * 7u));

  /* A callback that reports more bytes than capacity is IO, not data. */
  {
    mem_source_t bad = src;
    bad.pos = 0u; bad.calls = 0u; bad.violate = true;
    memset(&g_src_instance, 0, sizeof(g_src_instance));
    assert(noctilio_decode_open_source(&g_src_instance, mem_source_read, &bad,
                                       NULL) == NOCTILIO_ERR_IO);
  }
  /* MP3 bytes are NOT routed here: this API is WAV S16 only. */
  {
    static const uint8_t mp3[] = "ID3\x03\x00\x00\x00\x00\x00\x00";
    mem_source_t bad = src;
    bad.data = mp3; bad.len = sizeof(mp3) - 1u; bad.pos = 0u;
    bad.violate = false;
    memset(&g_src_instance, 0, sizeof(g_src_instance));
    assert(noctilio_decode_open_source(&g_src_instance, mem_source_read, &bad,
                                       NULL) == NOCTILIO_ERR_CODEC);
  }
  assert(noctilio_decode_open_source(NULL, mem_source_read, &src, NULL) ==
         NOCTILIO_ERR_PARAM);
  assert(noctilio_decode_open_source(&g_src_instance, NULL, &src, NULL) ==
         NOCTILIO_ERR_PARAM);
  PASS();
}

int main(void) {
  printf("test_codec:\n");
  noc_tmp_path(g_test_path, sizeof(g_test_path), "codec_output.wav");
  noc_tmp_path(g_mono_path, sizeof(g_mono_path), "codec_441_mono.wav");
  noc_tmp_path(g_stereo22_path, sizeof(g_stereo22_path), "codec_22050_stereo.wav");
  noc_tmp_path(g_eof_path, sizeof(g_eof_path), "codec_eof.wav");
  gen_tone();
  encode_fixture();
  test_wav_roundtrip();
  test_decode_get_format();
  test_decode_seek();
  test_wav_44100_mono();
  test_wav_22050_stereo();
  test_decode_eof_status();
  test_source_decode();
  test_wav_malformed();
  test_lossy_not_implemented();
  test_encode_opus_refused();
  free(g_tone);
  remove(TEST_PATH);
  printf("  All passed.\n");
  return 0;
}
