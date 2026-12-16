/**
 * @file test_mp3_embedded.c
 * @brief Embedded MP3 decoder: fixture decode, golden PCM hash, named
 * refusals, and the no-heap / no-stdio shape of the device path.
 *
 * What this proves, in order:
 *
 *  1. FORMAT — opening tests/fixtures/tone-1s.mp3 reports the stream's own
 *     sample rate, channel count, layer, bitrate and MPEG frame size BEFORE
 *     a single frame is handed out, which is what a caller needs to program
 *     an I2S clock.
 *  2. DECODE + GOLDEN — the whole fixture decodes to interleaved S16 stereo
 *     and the PCM hashes to a committed golden (FNV-1a 64 over the sample
 *     VALUES in output order, so the pin does not depend on host endianness
 *     or on which chunk size the caller used).
 *  3. DETERMINISM — a second decode is byte-identical to the first, AND the
 *     output does not depend on the caller's chunk size (1152 vs 1000
 *     frames: 1000 is deliberately not a multiple of an MPEG frame, so the
 *     wrapper's partial-drain path is exercised).
 *  4. NAMED REFUSALS — a stream cut mid-frame stops with
 *     NOCTILIO_MP3_ERR_TRUNCATED; a stream that is not MPEG audio at all
 *     stops with NOCTILIO_MP3_ERR_STREAM. Neither emits silence or
 *     resynchronised garbage as if it were audio.
 *  5. NO HEAP, NO STDIO IN THE DEVICE PATH — the decoder instance and every
 *     buffer it writes are `static` (no malloc anywhere), and the only
 *     stdio in this file belongs to the HOST harness that feeds the read
 *     callback: the decoder itself is handed bytes, never a FILE *.
 *
 * The fixture is committed (tests/fixtures/tone-1s.mp3, 17,135 bytes): 1 s
 * of 44.1 kHz stereo, L = 440 Hz, R = 660 Hz, amplitude 0.5, encoded with
 * LAME 3.100 (`-b 128 -m s -q 2 --cbr --noreplaygain`). See
 * docs/MP3_EMBEDDED.md for the exact generation command.
 *
 * Regenerating the golden (ONLY when the decoder or the fixture
 * intentionally changes — regenerating to silence a mismatch you did not
 * intend is not a fix, it is how a regression gets committed):
 *
 *     NOCTILIO_MP3_REGEN_GOLDEN=1 ctest -R test_mp3_embedded -V
 *
 * then paste the printed hash into NOCTILIO_MP3_GOLDEN_FNV1A64 and commit it
 * together with whatever moved it.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

#ifndef NOCTILIO_MP3_FIXTURE_DIR
#error "NOCTILIO_MP3_FIXTURE_DIR must be defined by the build (tests/fixtures)"
#endif

#define FIXTURE_PATH NOCTILIO_MP3_FIXTURE_DIR "/tone-1s.mp3"

/* Committed pin: FNV-1a 64 over every decoded int16 in output order
 * (L,R,L,R,...). Decoded with the scalar minimp3 build, so this is a
 * property of the decoder, not of the host's ISA (third_party/README.md).
 *
 * PIN MOVED ONCE, DELIBERATELY (0xf9779507a4c3bcf2 -> 0x5c13e0ea27427c1d),
 * when the build started refusing multiply-add fusion (-ffp-contract=off,
 * CMakeLists.txt). minimp3 synthesises in float (mp3d_synth_pair,
 * mp3d_scale_pcm), so a compiler that fuses a*b+c into an FMA decodes the
 * same bytes to different int16: clang on aarch64 fused and produced
 * 0xf9779507a4c3bcf2, while x86-64 (no FMA without -mfma) and gcc-15 (no
 * fusion at -O0) both produced the value below. The old pin was therefore a
 * property of the compiler's contraction default, not of the decoder — it was
 * green on macOS and red on every Linux CI leg. The value below is the
 * contraction-free IEEE result: each multiply and add rounds on its own, so
 * it is the same number for clang/gcc, -O0/-O2, scalar/SSE/NEON, x86-64 and
 * arm64, which was measured, not assumed. The decoded PCM legitimately moved
 * when the definition of the arithmetic changed; it does not move with the
 * platform any more. */
#define NOCTILIO_MP3_GOLDEN_FNV1A64 0x5c13e0ea27427c1dull

/* Fixture facts, asserted (not assumed) below. */
#define FIXTURE_BYTES      17135u
#define FIXTURE_RATE       44100u
#define FIXTURE_CHANNELS   2u
#define FIXTURE_LAYER      3u
#define FIXTURE_BITRATE    128u
#define FIXTURE_FRAME_SAMPLES 1152u
/* One second at 44.1 kHz plus LAME's encoder delay/padding. */
#define FIXTURE_FRAMES_MIN 41000u
#define FIXTURE_FRAMES_MAX 48000u

/* Caller-owned storage, exactly as a device task would declare it: the
 * decoder instance and both PCM buffers are static. Nothing here is
 * malloc'd, and the decoder is never given a chance to. */
#define OUT_FRAMES 1152u /* one MPEG frame at 44.1 kHz: a plausible I2S ring */
#define CAPTURE_FRAMES 65536u

static noctilio_mp3_instance_t g_inst;
static noctilio_stereo_s16_t g_out[OUT_FRAMES];
static int16_t g_pcm[CAPTURE_FRAMES * 2u]; /* pass A, for the memcmp of pass B */
static uint8_t g_junk[4096];

/* ── Byte source: a host file, read through the callback ──────────────── */

typedef struct {
    FILE    *fp;
    uint32_t served;
    uint32_t limit; /* 0 = no limit; else stop after this many bytes */
} file_src_t;

static uint32_t file_read(void *user, uint8_t *dst, uint32_t capacity) {
    file_src_t *src = (file_src_t *)user;
    size_t want = capacity;

    if (src->limit != 0u) {
        if (src->served >= src->limit)
            return 0u; /* end of stream: the file is "cut" here */
        if (want > (size_t)(src->limit - src->served))
            want = (size_t)(src->limit - src->served);
    }

    size_t got = fread(dst, 1, want, src->fp);
    src->served += (uint32_t)got;
    return (uint32_t)got;
}

/* ── Byte source: no file at all (proves the callback is the transport) ─ */

typedef struct {
    const uint8_t *bytes;
    uint32_t       len;
    uint32_t       pos;
} mem_src_t;

static uint32_t mem_read(void *user, uint8_t *dst, uint32_t capacity) {
    mem_src_t *src = (mem_src_t *)user;
    uint32_t n = src->len - src->pos;
    if (n > capacity)
        n = capacity;
    if (n > 0u) {
        memcpy(dst, src->bytes + src->pos, (size_t)n);
        src->pos += n;
    }
    return n;
}

/* ── PCM hash: FNV-1a 64 over sample VALUES (endian-independent) ──────── */

#define FNV_PRIME 1099511628211ull

static uint64_t hash_frames(uint64_t h, const noctilio_stereo_s16_t *frames, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        uint16_t l = (uint16_t)frames[i].left;
        uint16_t r = (uint16_t)frames[i].right;
        h = (h ^ (uint64_t)l) * FNV_PRIME;
        h = (h ^ (uint64_t)r) * FNV_PRIME;
    }
    return h;
}

static int g_regen = 0;

static void check_golden(uint64_t h) {
    if (g_regen) {
        printf("  REGEN: NOCTILIO_MP3_GOLDEN_FNV1A64 = 0x%016llx\n",
               (unsigned long long)h);
        return;
    }
    if (h != NOCTILIO_MP3_GOLDEN_FNV1A64) {
        printf("  FAIL: PCM hash 0x%016llx != golden 0x%016llx\n",
               (unsigned long long)h,
               (unsigned long long)NOCTILIO_MP3_GOLDEN_FNV1A64);
        printf("        If (and only if) the decoder or the fixture changed on "
               "purpose, regenerate with NOCTILIO_MP3_REGEN_GOLDEN=1.\n");
    }
    assert(h == NOCTILIO_MP3_GOLDEN_FNV1A64);
}

/* ── Decode driver ────────────────────────────────────────────────────── */

typedef struct {
    uint32_t frames;   /* stereo frames decoded */
    uint64_t hash;
    uint32_t status;   /* final status, cast to int for the transcript */
} decode_result_t;

/**
 * Decode the whole stream in `chunk`-frame reads.
 * When `capture` is non-NULL the PCM is copied there (pass A); when it is
 * non-NULL and `compare` is set, every chunk is memcmp'd against it (pass B).
 */
static decode_result_t decode_all(noctilio_mp3_read_fn read, void *user, uint32_t chunk,
                                  int16_t *capture, int compare) {
    decode_result_t res;
    memset(&res, 0, sizeof(res));
    res.hash = 1469598103934665603ull; /* FNV offset basis */

    noctilio_mp3_info_t info;
    memset(&info, 0, sizeof(info));

    noctilio_mp3_status_t st = noctilio_mp3_open(&g_inst, read, user, &info);
    res.status = (uint32_t)st;
    if (st != NOCTILIO_MP3_OK)
        return res;

    assert(info.sample_rate == FIXTURE_RATE);
    assert(info.channels == FIXTURE_CHANNELS);

    for (;;) {
        uint32_t decoded = 0;
        st = noctilio_mp3_read(&g_inst, g_out, chunk, &decoded);
        if (decoded > 0u) {
            if (capture != NULL) {
                assert(res.frames + decoded <= CAPTURE_FRAMES);
                if (compare) {
                    /* Byte-identical to pass A, chunk for chunk. */
                    assert(memcmp(capture + (size_t)res.frames * 2u, g_out,
                                  (size_t)decoded * sizeof(noctilio_stereo_s16_t)) == 0);
                } else {
                    memcpy(capture + (size_t)res.frames * 2u, g_out,
                           (size_t)decoded * sizeof(noctilio_stereo_s16_t));
                }
            }
            res.hash = hash_frames(res.hash, g_out, decoded);
            res.frames += decoded;
        }
        if (st != NOCTILIO_MP3_OK) {
            res.status = (uint32_t)st;
            break;
        }
        if (decoded == 0u)
            break; /* clean end of stream */
    }

    noctilio_mp3_close(&g_inst);
    return res;
}

/* ── Tests ────────────────────────────────────────────────────────────── */

/** Opening reports the stream format before any frame is handed out. */
static void test_open_reports_format(void) {
    file_src_t src;
    memset(&src, 0, sizeof(src));
    src.fp = fopen(FIXTURE_PATH, "rb");
    assert(src.fp != NULL);

    noctilio_mp3_info_t info;
    memset(&info, 0, sizeof(info));

    noctilio_mp3_status_t st = noctilio_mp3_open(&g_inst, file_read, &src, &info);
    assert(st == NOCTILIO_MP3_OK);
    assert(info.sample_rate == FIXTURE_RATE);
    assert(info.channels == FIXTURE_CHANNELS);
    assert(info.layer == FIXTURE_LAYER);
    assert(info.bitrate_kbps == FIXTURE_BITRATE);
    assert(info.frame_samples == FIXTURE_FRAME_SAMPLES);
    assert(info.frames == 0u); /* nothing handed out yet */

    /* The format is also readable back from the instance. */
    noctilio_mp3_info_t again;
    memset(&again, 0, sizeof(again));
    assert(noctilio_mp3_get_info(&g_inst, &again) == NOCTILIO_MP3_OK);
    assert(again.sample_rate == info.sample_rate);
    assert(again.channels == info.channels);

    noctilio_mp3_close(&g_inst);
    fclose(src.fp);

    printf("  format: rate=%u channels=%u layer=%u bitrate=%u frame_samples=%u\n",
           info.sample_rate, info.channels, info.layer, info.bitrate_kbps,
           info.frame_samples);
    PASS();
}

/** The whole fixture decodes, and its PCM is pinned by a committed hash. */
static void test_decode_and_golden(void) {
    file_src_t src;
    memset(&src, 0, sizeof(src));
    src.fp = fopen(FIXTURE_PATH, "rb");
    assert(src.fp != NULL);

    decode_result_t a = decode_all(file_read, &src, OUT_FRAMES, g_pcm, 0);
    fclose(src.fp);

    assert(a.status == (uint32_t)NOCTILIO_MP3_OK);
    assert(a.frames >= FIXTURE_FRAMES_MIN);
    assert(a.frames <= FIXTURE_FRAMES_MAX);

    /* Not silence: the fixture is a tone. */
    uint32_t nonzero = 0;
    for (uint32_t i = 0; i < a.frames * 2u; i++) {
        if (g_pcm[i] != 0)
            nonzero++;
    }
    assert(nonzero > a.frames); /* far more than half the samples */

    check_golden(a.hash);

    printf("  decoded: frames=%u rate=%u channels=%u pcm_fnv1a64=0x%016llx\n",
           a.frames, FIXTURE_RATE, FIXTURE_CHANNELS, (unsigned long long)a.hash);
    PASS();
}

/** Same fixture, second decode: byte-identical, and chunking-independent. */
static void test_determinism(void) {
    file_src_t src_a, src_b;

    memset(&src_a, 0, sizeof(src_a));
    src_a.fp = fopen(FIXTURE_PATH, "rb");
    assert(src_a.fp != NULL);
    decode_result_t a = decode_all(file_read, &src_a, OUT_FRAMES, g_pcm, 0);
    fclose(src_a.fp);

    /* Second pass: same chunk size, compared byte for byte against pass A
     * (compare == 1 also re-asserts every chunk against the capture). */
    memset(&src_b, 0, sizeof(src_b));
    src_b.fp = fopen(FIXTURE_PATH, "rb");
    assert(src_b.fp != NULL);
    decode_result_t b = decode_all(file_read, &src_b, OUT_FRAMES, g_pcm, 1);
    fclose(src_b.fp);

    assert(a.status == (uint32_t)NOCTILIO_MP3_OK);
    assert(b.status == (uint32_t)NOCTILIO_MP3_OK);
    assert(a.frames == b.frames);
    assert(a.hash == b.hash);

    /* Third pass: a chunk size that is NOT a multiple of an MPEG frame, so
     * the wrapper has to carry a partially drained frame across calls. The
     * PCM must not change: chunking is a caller convenience, not part of the
     * stream's meaning. */
    file_src_t src_c;
    memset(&src_c, 0, sizeof(src_c));
    src_c.fp = fopen(FIXTURE_PATH, "rb");
    assert(src_c.fp != NULL);
    decode_result_t c = decode_all(file_read, &src_c, 1000u, g_pcm, 1);
    fclose(src_c.fp);

    assert(c.status == (uint32_t)NOCTILIO_MP3_OK);
    assert(c.frames == a.frames);
    assert(c.hash == a.hash);

    printf("  determinism: two decodes identical; chunk 1152 == chunk 1000 "
           "(frames=%u hash=0x%016llx)\n",
           a.frames, (unsigned long long)a.hash);
    PASS();
}

/** A stream cut mid-frame STOPS with a named status, after valid frames. */
static void test_truncated_stops_named(void) {
    file_src_t src;
    memset(&src, 0, sizeof(src));
    src.fp = fopen(FIXTURE_PATH, "rb");
    assert(src.fp != NULL);
    /* Cut the stream 200 bytes before its end. An MPEG-1 Layer III frame at
     * 128 kbps / 44.1 kHz is 417 or 418 bytes, so removing fewer bytes than
     * one frame is guaranteed to leave a frame cut in half — not a stream
     * that happens to stop on a boundary. */
    src.limit = FIXTURE_BYTES - 200u;
    assert(FIXTURE_BYTES - src.limit < 417u);

    decode_result_t r = decode_all(file_read, &src, OUT_FRAMES, NULL, 0);
    fclose(src.fp);

    assert(r.status == (uint32_t)NOCTILIO_MP3_ERR_TRUNCATED);
    assert(r.frames > 0u); /* the complete frames before the cut are real */

    printf("  truncated: status=%u (%s) after frames=%u — stopped, no silence "
           "invented\n",
           r.status, "NOCTILIO_MP3_ERR_TRUNCATED", r.frames);
    PASS();
}

/** A stream that is not MPEG audio at all STOPS with a named status. */
static void test_corrupt_stream_named(void) {
    /* 0xA5 cannot start an MPEG frame header (byte 0 must be 0xFF), so this
     * is provably frame-free, not merely unlikely. No file involved: the
     * bytes are served from a static array through the same callback API. */
    memset(g_junk, 0xA5, sizeof(g_junk));

    mem_src_t src;
    memset(&src, 0, sizeof(src));
    src.bytes = g_junk;
    src.len = (uint32_t)sizeof(g_junk);

    noctilio_mp3_info_t info;
    memset(&info, 0, sizeof(info));
    noctilio_mp3_status_t st = noctilio_mp3_open(&g_inst, mem_read, &src, &info);
    noctilio_mp3_close(&g_inst);

    assert(st == NOCTILIO_MP3_ERR_STREAM);

    printf("  corrupt: status=%u (%s) — no frame, no invented audio\n",
           (uint32_t)st, "NOCTILIO_MP3_ERR_STREAM");
    PASS();
}

/** Parameter and lifecycle guards: named errors, never a crash. */
static void test_guards(void) {
    file_src_t src;
    memset(&src, 0, sizeof(src));
    src.fp = fopen(FIXTURE_PATH, "rb");
    assert(src.fp != NULL);

    assert(noctilio_mp3_open(NULL, file_read, &src, NULL) == NOCTILIO_MP3_ERR_PARAM);
    assert(noctilio_mp3_open(&g_inst, NULL, &src, NULL) == NOCTILIO_MP3_ERR_PARAM);

    /* Never opened: read and get_info must refuse by name, not run. */
    memset(&g_inst, 0, sizeof(g_inst));
    uint32_t decoded = 12345u;
    assert(noctilio_mp3_read(&g_inst, g_out, OUT_FRAMES, &decoded) ==
           NOCTILIO_MP3_ERR_INSTANCE);
    noctilio_mp3_info_t info;
    assert(noctilio_mp3_get_info(&g_inst, &info) == NOCTILIO_MP3_ERR_INSTANCE);

    assert(noctilio_mp3_open(&g_inst, file_read, &src, &info) == NOCTILIO_MP3_OK);

    assert(noctilio_mp3_read(NULL, g_out, 1u, &decoded) == NOCTILIO_MP3_ERR_PARAM);
    assert(noctilio_mp3_read(&g_inst, NULL, 1u, &decoded) == NOCTILIO_MP3_ERR_PARAM);
    assert(noctilio_mp3_read(&g_inst, g_out, 0u, &decoded) == NOCTILIO_MP3_ERR_PARAM);
    assert(noctilio_mp3_read(&g_inst, g_out, 1u, NULL) == NOCTILIO_MP3_ERR_PARAM);

    /* Close, then read: the instance is inert, not stale. */
    noctilio_mp3_close(&g_inst);
    assert(noctilio_mp3_read(&g_inst, g_out, 1u, &decoded) ==
           NOCTILIO_MP3_ERR_INSTANCE);
    noctilio_mp3_close(NULL); /* must be safe */

    fclose(src.fp);
    PASS();
}

/** The public instance is a static-sized blob, and no vendor type leaks. */
static void test_instance_shape(void) {
    /* The API's whole memory contract: one static object, known size and
     * alignment, no allocation. */
    _Static_assert(sizeof(noctilio_mp3_instance_t) == NOCTILIO_MP3_INSTANCE_BYTES,
                   "instance size must equal NOCTILIO_MP3_INSTANCE_BYTES");
    assert(sizeof(noctilio_mp3_instance_t) == 16384u);
    printf("  instance: %u bytes, static (no malloc anywhere in this file)\n",
           (unsigned)sizeof(noctilio_mp3_instance_t));
    PASS();
}

int main(void) {
    const char *regen = getenv("NOCTILIO_MP3_REGEN_GOLDEN");
    g_regen = (regen != NULL && regen[0] != '0');

    printf("test_mp3_embedded: fixture=%s (%u bytes)\n", FIXTURE_PATH, FIXTURE_BYTES);
    if (g_regen)
        printf("  NOCTILIO_MP3_REGEN_GOLDEN set: the golden hash is NOT asserted\n");

    test_instance_shape();
    test_open_reports_format();
    test_guards();
    test_corrupt_stream_named();
    test_decode_and_golden();
    test_determinism();
    test_truncated_stops_named();

    printf("test_mp3_embedded: all checks passed\n");
    return 0;
}
