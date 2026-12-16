/**
 * @file test_track_pitch.c
 * @brief Audio-level tests for independent pitch in the render path.
 *
 * The streaming phase vocoder (src/dsp/pitch.c) is wired into the render
 * path: per-track before the tape resampler (pitch first, then rate),
 * unlinked bus pitch post-speed on the summed master. Every test here
 * FAILS against the pre-wire render path, which refused the request and so
 * made no shift audible.
 *
 * Contract under test:
 *  - track +7 on a 440 Hz sine shifts the dominant frequency to ~659 Hz
 *    (pitch changes pitch, duration does not);
 *  - pitch state persists across process calls: small calls concatenate
 *    bit-identically to large calls (streaming continuity);
 *  - load/seek/stop reset the vocoder phase (no smear across a seek);
 *  - pitch +7 with rate 2.0 gives BOTH effects (vocoder x1.498 AND tape
 *    x2.0 on frequency; doubled source consumption);
 *  - silence stays exactly silent with pitch engaged (no noise floor);
 *  - zero-mean input keeps zero mean (no DC injection); input DC offset
 *    is preserved;
 *  - position_frames is the PRE-LATENCY source cursor: it advances at
 *    output rate while the head of the stream is warmup (documented
 *    design decision, asserted here — silent drift would be a bug).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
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

static const uint32_t k_sr = 48000;
static const uint32_t k_buf = 256;
static const uint32_t k_tone_frames = 32768;
/* Per-process paths (see noc_test_tmp.h). Fixed /tmp names made two
 * overlapping gate runs read each other's half-written WAV: reproduced as
 * `noctilio_track_load(...) == NOCTILIO_OK` and as a pitch-band miss. */
static char k_tone[128];
static char k_sil[128];
static char k_dc[128];

static void write_tone_wav(const char *path, float freq, float amp, uint32_t frames) {
    noctilio_codec_ctx_t *enc;
    assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, k_sr, &enc) == NOCTILIO_OK);
    noctilio_stereo_f32_t *tone = (noctilio_stereo_f32_t *)malloc(frames * sizeof(*tone));
    assert(tone);
    for (uint32_t i = 0; i < frames; i++) {
        float t = (float)i / (float)k_sr;
        float s = amp * sinf(2.0f * (float)M_PI * freq * t);
        tone[i].left = s;
        tone[i].right = s;
    }
    assert(noctilio_encode_write(enc, tone, frames) == NOCTILIO_OK);
    noctilio_encode_close(enc);
    free(tone);
}

static void write_const_wav(const char *path, float dc, uint32_t frames) {
    noctilio_codec_ctx_t *enc;
    assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, k_sr, &enc) == NOCTILIO_OK);
    noctilio_stereo_f32_t *buf = (noctilio_stereo_f32_t *)malloc(frames * sizeof(*buf));
    assert(buf);
    for (uint32_t i = 0; i < frames; i++) {
        buf[i].left = dc;
        buf[i].right = dc;
    }
    assert(noctilio_encode_write(enc, buf, frames) == NOCTILIO_OK);
    noctilio_encode_close(enc);
    free(buf);
}

static noctilio_config_t make_cfg(uint32_t buf_frames) {
    noctilio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = k_sr;
    cfg.buffer_frames = (uint16_t)buf_frames;
    cfg.max_tracks = 2;
    return cfg;
}

static void setup_balance_left(void) {
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(1, -1.0f) == NOCTILIO_OK);
}

/* Upward zero-crossing rate over [a, b). Returns -1 if fewer than 2. */
static double zc_freq(const float *x, uint32_t a, uint32_t b) {
    uint32_t n = 0, i;
    for (i = a + 1; i < b; i++) {
        if (x[i - 1] <= 0.0f && x[i] > 0.0f)
            n++;
    }
    if (n < 2)
        return -1.0;
    return (double)n * (double)k_sr / (double)(b - a);
}

static double buf_mean_l(const noctilio_stereo_f32_t *buf, uint32_t a, uint32_t b) {
    double mean = 0.0;
    for (uint32_t i = a; i < b; i++)
        mean += (double)buf[i].left;
    return mean / (double)(b - a);
}

/* ── +7 shifts 440 Hz to ~659 Hz (and the position cursor is pre-latency) */

static void test_pitch_shifts_frequency(void) {
    enum { OUT_N = 16384 };
    static noctilio_stereo_f32_t out[OUT_N];
    static float mono[OUT_N];
    write_tone_wav(k_tone, 440.0f, 0.5f, k_tone_frames);

    noctilio_config_t cfg = make_cfg(k_buf);
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);

    /* First chunk: the documented pre-latency cursor — position advances
     * at output rate (256 source frames consumed) while the head of the
     * stream is vocoder warmup (exactly silent). Pre-fix this call pair
     * was a refusal; post-fix the cursor leads the heard audio by the
     * latency, by design. */
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0) == k_buf);
    for (uint32_t i = 0; i < k_buf; i++)
        assert(out[i].left == 0.0f && out[i].right == 0.0f);

    for (uint32_t o = k_buf; o < OUT_N; o += k_buf)
        assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);

    for (uint32_t i = 0; i < OUT_N; i++)
        mono[i] = out[i].left;
    /* Steady region only: clear of warmup (latency 1282 at +7) and of any
     * start-up transient. */
    double f = zc_freq(mono, 4096, 12288);
    double want = 440.0 * pow(2.0, 7.0 / 12.0);
    printf("    track +7: want %.2f Hz, got %.2f Hz\n", want, f);
    assert(f > 0.0);
    /* 0.01 = 1%. Measured +7 error is 0.46% (656.25 vs 659.26 Hz), so the
     * gate sits ~2.2x above reality and a 2% drift — the old, 4x-looser
     * bound — can no longer ship green. */
    assert(fabs(f - want) / want < 0.01);
    /* Duration preserved: 16384 outputs consumed ~16384 inputs (pre-fix the
     * request was refused, so there was no shift at all). Holdback wobble
     * bounds the few. */
    {
        uint32_t pos = noctilio_track_position_frames(0);
        printf("    track +7: outputs=%u consumed=%u\n", OUT_N, pos);
        assert(pos >= OUT_N && pos <= OUT_N + 16u);
    }

    noctilio_shutdown();
    remove(k_tone);
    PASS();
}

/* ── streaming continuity: chunked == whole, bit-identical ───────────── */

static void test_pitch_streaming_continuity(void) {
    enum { OUT_N = 4096 };
    static noctilio_stereo_f32_t a[OUT_N], b[OUT_N];
    write_tone_wav(k_tone, 440.0f, 0.5f, k_tone_frames);

    /* Run A: 128-frame engine chunks. Run B: 1024-frame engine chunks.
     * Different internal feed sizes through the same persistent context
     * must deliver the identical stream (the pitch.c chunk-identity
     * guarantee, now asserted through the render path). */
    {
        noctilio_config_t cfg = make_cfg(128);
        assert(noctilio_init(&cfg) == NOCTILIO_OK);
        assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
        assert(noctilio_track_play(0) == NOCTILIO_OK);
        setup_balance_left();
        assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);
        for (uint32_t o = 0; o < OUT_N; o += 128)
            assert(noctilio_process(a + o, 128) == NOCTILIO_OK);
        uint32_t pa = noctilio_track_position_frames(0);
        noctilio_shutdown();

        cfg = make_cfg(1024);
        assert(noctilio_init(&cfg) == NOCTILIO_OK);
        assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
        assert(noctilio_track_play(0) == NOCTILIO_OK);
        setup_balance_left();
        assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);
        for (uint32_t o = 0; o < OUT_N; o += 1024)
            assert(noctilio_process(b + o, 1024) == NOCTILIO_OK);
        uint32_t pb = noctilio_track_position_frames(0);
        noctilio_shutdown();

        printf("    continuity lens: consumed-a=%u consumed-b=%u\n", pa, pb);
        assert(memcmp(a, b, sizeof(a)) == 0);
        assert(pa == pb);
    }
    remove(k_tone);
    PASS();
}

/* ── seek resets the vocoder phase: re-render is identical ───────────── */

static void test_pitch_seek_resets(void) {
    enum { N = 1024 };
    static noctilio_stereo_f32_t first[N], second[N], ref[N];
    write_tone_wav(k_tone, 440.0f, 0.5f, k_tone_frames);

    noctilio_config_t cfg = make_cfg(k_buf);
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);

    assert(noctilio_process(first, N) == NOCTILIO_OK);
    /* Seek back to the top: phase must reset, not smear. */
    assert(noctilio_track_seek_ms(0, 0) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0) == 0u);
    assert(noctilio_process(second, N) == NOCTILIO_OK);
    assert(memcmp(first, second, sizeof(first)) == 0);

    /* Reference: a fresh load renders the same stream. */
    noctilio_shutdown();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);
    assert(noctilio_process(ref, N) == NOCTILIO_OK);
    assert(memcmp(second, ref, sizeof(ref)) == 0);

    noctilio_shutdown();
    remove(k_tone);
    PASS();
}

/* ── pitch + rate are independent: +7 and 2.0x ────────────────────────── */

static void test_pitch_rate_independent(void) {
    enum { OUT_N = 8192 };
    static noctilio_stereo_f32_t out[OUT_N];
    static float mono[OUT_N];
    write_tone_wav(k_tone, 440.0f, 0.5f, k_tone_frames);

    noctilio_config_t cfg = make_cfg(k_buf);
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);
    assert(noctilio_track_set_rate(0, 2.0f) == NOCTILIO_OK);

    for (uint32_t o = 0; o < OUT_N; o += k_buf)
        assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);

    /* Both multiplications land: vocoder x1.498 then tape x2.0. */
    for (uint32_t i = 0; i < OUT_N; i++)
        mono[i] = out[i].left;
    double f = zc_freq(mono, 4096, OUT_N);
    double want = 440.0 * pow(2.0, 7.0 / 12.0) * 2.0;
    printf("    track +7 @2x: want %.2f Hz, got %.2f Hz\n", want, f);
    assert(f > 0.0);
    /* Same 1% band as the plain +7 case; measured 0.46% (1312.50 vs
     * 1318.51 Hz) — the shift composes with tape rate without losing
     * accuracy. */
    assert(fabs(f - want) / want < 0.01);

    /* ... and consumption doubled (tape), independent of the shift. */
    {
        uint32_t pos = noctilio_track_position_frames(0);
        printf("    track +7 @2x: outputs=%u consumed=%u\n", OUT_N, pos);
        assert(pos >= 2u * OUT_N && pos <= 2u * OUT_N + 32u);
    }

    noctilio_shutdown();
    remove(k_tone);
    PASS();
}

/* ── silence stays exactly silent with pitch engaged ──────────────────── */

static void test_pitch_silence_exact(void) {
    enum { OUT_N = 4096 };
    static noctilio_stereo_f32_t out[OUT_N];
    write_const_wav(k_sil, 0.0f, k_tone_frames);

    noctilio_config_t cfg = make_cfg(k_buf);
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_sil) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);

    for (uint32_t o = 0; o < OUT_N; o += k_buf)
        assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);
    for (uint32_t i = 0; i < OUT_N; i++)
        assert(out[i].left == 0.0f && out[i].right == 0.0f);

    /* Unlinked bus pitch on silence is exactly silent too. */
    noctilio_shutdown();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_sil) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_bus_set_speed_pitch_linked(false) == NOCTILIO_OK);
    assert(noctilio_bus_set_pitch(7.0f) == NOCTILIO_OK);
    for (uint32_t o = 0; o < OUT_N; o += k_buf)
        assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);
    for (uint32_t i = 0; i < OUT_N; i++)
        assert(out[i].left == 0.0f && out[i].right == 0.0f);

    noctilio_shutdown();
    remove(k_sil);
    PASS();
}

/* ── zero-mean stays zero-mean; input DC offset is preserved ──────────── */

static void test_pitch_dc_preserved(void) {
    enum { OUT_N = 16384 };
    static noctilio_stereo_f32_t out[OUT_N];
    double mean;
    write_tone_wav(k_tone, 440.0f, 0.9f, k_tone_frames);

    noctilio_config_t cfg = make_cfg(k_buf);
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);
    for (uint32_t o = 0; o < OUT_N; o += k_buf)
        assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);
    mean = buf_mean_l(out, 4096, OUT_N);
    printf("    track +7 zero-mean: mean %+.6f\n", mean);
    assert(fabs(mean) < 0.02);
    noctilio_shutdown();

    /* A 0.3 input DC offset passes through unshifted, not nulled. */
    write_const_wav(k_dc, 0.3f, k_tone_frames);
    /* Mix a tone on top so the vocoder has content to shift: rebuild the
     * file as tone + offset. */
    {
        noctilio_codec_ctx_t *enc;
        noctilio_stereo_f32_t *mix =
            (noctilio_stereo_f32_t *)malloc(k_tone_frames * sizeof(*mix));
        assert(mix);
        for (uint32_t i = 0; i < k_tone_frames; i++) {
            float t = (float)i / (float)k_sr;
            float s = 0.5f * sinf(2.0f * (float)M_PI * 440.0f * t) + 0.3f;
            mix[i].left = s;
            mix[i].right = s;
        }
        assert(noctilio_encode_open(k_dc, NOCTILIO_CODEC_WAV, k_sr, &enc) == NOCTILIO_OK);
        assert(noctilio_encode_write(enc, mix, k_tone_frames) == NOCTILIO_OK);
        noctilio_encode_close(enc);
        free(mix);
    }
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_dc) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_track_set_pitch(0, -7.0f) == NOCTILIO_OK);
    for (uint32_t o = 0; o < OUT_N; o += k_buf)
        assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);
    mean = buf_mean_l(out, 4096, OUT_N);
    printf("    track -7 DC-offset: mean %+.6f (want ~0.3)\n", mean);
    assert(fabs(mean - 0.3) < 0.05);

    noctilio_shutdown();
    remove(k_tone);
    remove(k_dc);
    PASS();
}

/* ── unlinked bus pitch shifts the summed master ──────────────────────── */

static void test_bus_pitch_shifts_master(void) {
    enum { OUT_N = 16384 };
    static noctilio_stereo_f32_t out[OUT_N];
    static float mono[OUT_N];
    write_tone_wav(k_tone, 440.0f, 0.5f, k_tone_frames);

    noctilio_config_t cfg = make_cfg(k_buf);
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();
    assert(noctilio_bus_set_speed_pitch_linked(false) == NOCTILIO_OK);
    assert(noctilio_bus_set_pitch(7.0f) == NOCTILIO_OK);

    for (uint32_t o = 0; o < OUT_N; o += k_buf)
        assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);

    for (uint32_t i = 0; i < OUT_N; i++)
        mono[i] = out[i].left;
    double f = zc_freq(mono, 4096, 12288);
    double want = 440.0 * pow(2.0, 7.0 / 12.0);
    printf("    bus +7: want %.2f Hz, got %.2f Hz\n", want, f);
    assert(f > 0.0);
    /* 1% band, measured 0.46% — the unlinked bus vocoder is as accurate as
     * the per-track one. */
    assert(fabs(f - want) / want < 0.01);

    noctilio_shutdown();
    remove(k_tone);
    PASS();
}

/* ── bus pitch streaming continuity across engine chunk sizes ─────────── */

static void test_bus_pitch_streaming_continuity(void) {
    enum { OUT_N = 4096 };
    static noctilio_stereo_f32_t a[OUT_N], b[OUT_N];
    write_tone_wav(k_tone, 440.0f, 0.5f, k_tone_frames);

    {
        noctilio_config_t cfg = make_cfg(128);
        assert(noctilio_init(&cfg) == NOCTILIO_OK);
        assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
        assert(noctilio_track_play(0) == NOCTILIO_OK);
        setup_balance_left();
        assert(noctilio_bus_set_speed_pitch_linked(false) == NOCTILIO_OK);
        assert(noctilio_bus_set_pitch(7.0f) == NOCTILIO_OK);
        for (uint32_t o = 0; o < OUT_N; o += 128)
            assert(noctilio_process(a + o, 128) == NOCTILIO_OK);
        noctilio_shutdown();

        cfg = make_cfg(1024);
        assert(noctilio_init(&cfg) == NOCTILIO_OK);
        assert(noctilio_track_load(0, k_tone) == NOCTILIO_OK);
        assert(noctilio_track_play(0) == NOCTILIO_OK);
        setup_balance_left();
        assert(noctilio_bus_set_speed_pitch_linked(false) == NOCTILIO_OK);
        assert(noctilio_bus_set_pitch(7.0f) == NOCTILIO_OK);
        for (uint32_t o = 0; o < OUT_N; o += 1024)
            assert(noctilio_process(b + o, 1024) == NOCTILIO_OK);
        noctilio_shutdown();

        assert(memcmp(a, b, sizeof(a)) == 0);
    }
    remove(k_tone);
    PASS();
}

int main(void) {
    printf("test_track_pitch:\n");
    noc_tmp_path(k_tone, sizeof(k_tone), "track_pitch_tone.wav");
    noc_tmp_path(k_sil, sizeof(k_sil), "track_pitch_sil.wav");
    noc_tmp_path(k_dc, sizeof(k_dc), "track_pitch_dc.wav");
    test_pitch_shifts_frequency();
    test_pitch_streaming_continuity();
    test_pitch_seek_resets();
    test_pitch_rate_independent();
    test_pitch_silence_exact();
    test_pitch_dc_preserved();
    test_bus_pitch_shifts_master();
    test_bus_pitch_streaming_continuity();
    printf("  All passed.\n");
    return 0;
}
