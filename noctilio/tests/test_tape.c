/**
 * @file test_tape.c
 * @brief Audio-level tests for tape speed: track rate and bus speed (I1).
 *
 * These are the tests the audit said were missing: every one of them FAILS
 * against the pre-fix render path, which decoded PCM and applied only
 * volume/balance — set_rate(0.5) returned OK and played at 1.0x.
 *
 * Contract under test: rate = playback speed multiplier (0.25..4.0). Tape
 * semantics — speed and pitch move together. Output stays the requested
 * frame count; the decoder consumes proportionally more/fewer input
 * frames. Independent pitch shift is separate from rate and IS implemented
 * (the streaming phase vocoder, wired in Phase 7/7b; see test_track_pitch.c
 * for its render-path contract). `set_pitch` returns OK and shifts pitch
 * without changing duration.
 *
 * The EVIDENCE test (test_tape_evidence_print) prints consumed-frame
 * counts and output RMS at 0.5x/1.0x/2.0x so the effect is visible in the
 * CTest log. A claim of "wired" without that output is not acceptable.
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
static const uint32_t k_tone_frames = 16384;
static char k_path[128];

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

static float tone_l(float freq, float amp, uint32_t frame) {
    return amp * sinf(2.0f * (float)M_PI * freq * (float)frame / (float)k_sr);
}

static noctilio_config_t make_cfg(void) {
    noctilio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = k_sr;
    cfg.buffer_frames = k_buf;
    cfg.max_tracks = 2;
    return cfg;
}

static double rms_left(const noctilio_stereo_f32_t *buf, uint32_t n) {
    double acc = 0.0;
    for (uint32_t i = 0; i < n; i++)
        acc += (double)buf[i].left * (double)buf[i].left;
    return sqrt(acc / (double)n);
}

/* ── rate 2.0 consumes input twice as fast (and taps the even frames) ── */

static void test_rate_two_consumes_twice(void) {
    write_tone_wav(k_path, 440.0f, 0.5f, k_tone_frames);
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);

    assert(noctilio_track_set_rate(0, 2.0f) == NOCTILIO_OK);

    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);

    /* Twice the input for the same output count. Pre-fix: 256. */
    assert(noctilio_track_position_frames(0) == 2u * k_buf);

    /* Integer taps: out[k] is exactly the source frame 2k (S16 quant). */
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(440.0f, 0.5f, 2u * i)) < 0.02f);
        assert(fabsf(out[i].right) < 0.02f);
    }

    /* Second buffer continues the stream, still at 2x. */
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0) == 4u * k_buf);
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(440.0f, 0.5f, 2u * (k_buf + i))) < 0.02f);
    }

    noctilio_shutdown();
    remove(k_path);
    PASS();
}

/* ── rate 0.5 consumes input half as fast (linear-interp taps) ────────── */

static void test_rate_half_consumes_half(void) {
    write_tone_wav(k_path, 440.0f, 0.5f, k_tone_frames);
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);

    assert(noctilio_track_set_rate(0, 0.5f) == NOCTILIO_OK);

    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);

    /* Half the input for the same output count. Pre-fix: 256. */
    assert(noctilio_track_position_frames(0) == k_buf / 2u);

    /* Fractional taps: out[k] interpolates source frames k/2. */
    for (uint32_t i = 0; i < k_buf; i++) {
        uint32_t lo = i / 2u;
        float frac = (i & 1u) ? 0.5f : 0.0f;
        float expected =
            (1.0f - frac) * tone_l(440.0f, 0.5f, lo) + frac * tone_l(440.0f, 0.5f, lo + 1u);
        assert(fabsf(out[i].left - expected) < 0.02f);
    }

    noctilio_shutdown();
    remove(k_path);
    PASS();
}

/* ── rate 1.0 is the direct path: tone-exact, position 1:1 ───────────── */

static void test_rate_one_is_direct(void) {
    write_tone_wav(k_path, 440.0f, 0.5f, k_tone_frames);
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);

    assert(noctilio_track_set_rate(0, 1.0f) == NOCTILIO_OK);

    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0) == k_buf);
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(440.0f, 0.5f, i)) < 0.02f);
        assert(fabsf(out[i].right) < 0.02f);
    }

    noctilio_shutdown();
    remove(k_path);
    PASS();
}

/* ── seek resets the tape phase: no smear across the boundary ────────── */

static void test_seek_resets_phase(void) {
    write_tone_wav(k_path, 440.0f, 0.5f, k_tone_frames);
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
    assert(noctilio_track_set_rate(0, 0.5f) == NOCTILIO_OK);

    /* 255 outputs at 0.5x: consumes ceil(127.5) = 128 input frames,
     * leaving a 0.5 fractional phase. Pre-fix the seek below keeps that
     * phase and the re-render taps from 0.5; post-fix it taps from 0. */
    enum { N = 255 };
    noctilio_stereo_f32_t first[N], second[N];
    assert(noctilio_process(first, N) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0) == 128u);

    /* Fresh reference from the top must match (sanity: deterministic). */
    assert(noctilio_track_seek_ms(0, 0) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0) == 0u);
    assert(noctilio_process(second, N) == NOCTILIO_OK);
    assert(memcmp(first, second, sizeof(first)) == 0);

    /* Mid-stream seek: render, seek back into the middle, re-render the
     * same span — the stream across the boundary is continuous. */
    assert(noctilio_process(first, N) == NOCTILIO_OK); /* stream on */
    /* Source frame 127.5 consumed -> seek to 1000 source frames (exact ms
     * at 48 kHz: 1000 frames = 20.8333ms is NOT exact; use 4800 = 100ms). */
    assert(noctilio_track_seek_ms(0, 100) == NOCTILIO_OK); /* = frame 4800 */
    assert(noctilio_track_position_frames(0) == 4800u);
    assert(noctilio_process(second, N) == NOCTILIO_OK);
    /* Reference: fresh load, seek to the same frame, render. */
    assert(noctilio_track_stop(0) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_seek_ms(0, 100) == NOCTILIO_OK);
    assert(noctilio_track_set_rate(0, 0.5f) == NOCTILIO_OK);
    assert(noctilio_process(first, N) == NOCTILIO_OK);
    assert(memcmp(first, second, sizeof(first)) == 0);

    noctilio_shutdown();
    remove(k_path);
    PASS();
}

/* ── independent pitch is WIRED (setter contract) ───────────────────────
 *
 * Track and unlinked-bus pitch now accept shifts through the persistent
 * phase-vocoder contexts (clamped to the verified +-12 range). Audio
 * behaviour is gated in test_track_pitch.c; here the setter contract:
 * bad ids, non-finite input, clamping, and linked-tape preservation. */

static void test_pitch_param_validation(void) {
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);

    assert(noctilio_track_set_pitch(5, 12.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_track_set_pitch(0, 1.0f / 0.0f) == NOCTILIO_ERR_PARAM); /* Inf */
    assert(noctilio_track_set_pitch(0, 0.0f / 0.0f) == NOCTILIO_ERR_PARAM); /* NaN */

    /* Zero is a no-op that succeeds. */
    assert(noctilio_track_set_pitch(0, 0.0f) == NOCTILIO_OK);

    /* Non-zero is accepted and stored (this used to return
     * NOCTILIO_ERR_PARAM before Phase 7; it is real now). */
    assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);
    noctilio_track_t s;
    assert(noctilio_track_get_state(0, &s) == NOCTILIO_OK);
    assert(s.pitch_semitones == 7.0f);

    /* Past the verified range clamps to +-12 (no mush past it). */
    assert(noctilio_track_set_pitch(0, 24.0f) == NOCTILIO_OK);
    assert(noctilio_track_get_state(0, &s) == NOCTILIO_OK);
    assert(s.pitch_semitones == 12.0f);
    assert(noctilio_track_set_pitch(0, -24.0f) == NOCTILIO_OK);
    assert(noctilio_track_get_state(0, &s) == NOCTILIO_OK);
    assert(s.pitch_semitones == -12.0f);
    assert(noctilio_track_set_pitch(0, 0.0f) == NOCTILIO_OK);

    /* Bus: unlinked non-zero pitch is wired too. */
    assert(noctilio_bus_set_speed_pitch_linked(false) == NOCTILIO_OK);
    assert(noctilio_bus_set_pitch(1.0f / 0.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_bus_set_pitch(7.0f) == NOCTILIO_OK);
    noctilio_bus_t b;
    assert(noctilio_bus_get(&b) == NOCTILIO_OK);
    assert(b.pitch_semitones == 7.0f);
    assert(noctilio_bus_set_pitch(24.0f) == NOCTILIO_OK);
    assert(noctilio_bus_get(&b) == NOCTILIO_OK);
    assert(b.pitch_semitones == 12.0f);
    assert(noctilio_bus_set_pitch(0.0f) == NOCTILIO_OK);

    /* Whole-struct install with unlinked non-zero pitch succeeds now. */
    b.pitch_semitones = 5.0f;
    assert(noctilio_bus_set(&b) == NOCTILIO_OK);
    noctilio_bus_t b2;
    assert(noctilio_bus_get(&b2) == NOCTILIO_OK);
    assert(b2.pitch_semitones == 5.0f);
    /* ... and clamps past the verified range. */
    b.pitch_semitones = 20.0f;
    assert(noctilio_bus_set(&b) == NOCTILIO_OK);
    assert(noctilio_bus_get(&b2) == NOCTILIO_OK);
    assert(b2.pitch_semitones == 12.0f);
    assert(noctilio_bus_set_pitch(0.0f) == NOCTILIO_OK);

    /* Linked pitch still derives tape speed (existing behaviour, kept). */
    assert(noctilio_bus_set_speed_pitch_linked(true) == NOCTILIO_OK);
    assert(noctilio_bus_set_pitch(12.0f) == NOCTILIO_OK);
    assert(noctilio_bus_get(&b2) == NOCTILIO_OK);
    assert(b2.speed > 1.99f && b2.speed < 2.01f);

    noctilio_shutdown();
    PASS();
}

/* ── bus speed is real: track material advances at the bus rate ───────── */

static void test_bus_speed_real(void) {
    write_tone_wav(k_path, 440.0f, 0.5f, k_tone_frames);
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);

    /* Bus 2.0x: the same N outputs consume 2N track frames. */
    assert(noctilio_bus_set_speed(2.0f) == NOCTILIO_OK);
    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0) == 2u * k_buf);
    /* Integer bus taps: out[k] is track frame 2k = source frame 2k. */
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(440.0f, 0.5f, 2u * i)) < 0.03f);
    }

    /* Bus 0.5x after re-init: N outputs consume N/2 track frames. */
    noctilio_shutdown();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, k_path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_speed(0.5f) == NOCTILIO_OK);
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_track_position_frames(0) == k_buf / 2u);
    for (uint32_t i = 0; i < k_buf; i++) {
        uint32_t lo = i / 2u;
        float frac = (i & 1u) ? 0.5f : 0.0f;
        float expected =
            (1.0f - frac) * tone_l(440.0f, 0.5f, lo) + frac * tone_l(440.0f, 0.5f, lo + 1u);
        assert(fabsf(out[i].left - expected) < 0.03f);
    }

    noctilio_shutdown();
    remove(k_path);
    PASS();
}

/* ── EVIDENCE: printed consumed counts + RMS at 0.5x/1.0x/2.0x ──────── */

static void test_tape_evidence_print(void) {
    write_tone_wav(k_path, 440.0f, 0.5f, k_tone_frames);
    static const float rates[] = {0.5f, 1.0f, 2.0f};
    enum { OUT_N = 2048 };
    static noctilio_stereo_f32_t out[OUT_N];

    for (unsigned r = 0; r < 3; r++) {
        noctilio_config_t cfg = make_cfg();
        assert(noctilio_init(&cfg) == NOCTILIO_OK);
        assert(noctilio_track_load(0, k_path) == NOCTILIO_OK);
        assert(noctilio_track_play(0) == NOCTILIO_OK);
        assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
        assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
        assert(noctilio_track_set_rate(0, rates[r]) == NOCTILIO_OK);

        /* 2048 outputs in 256-frame calls. */
        for (uint32_t o = 0; o < OUT_N; o += k_buf)
            assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);

        uint32_t consumed = noctilio_track_position_frames(0);
        printf("    rate %.1f: outputs=%u consumed=%u rms=%.4f\n", rates[r], OUT_N, consumed,
               rms_left(out, OUT_N));

        /* The effect is real: consumption scales with rate. */
        if (rates[r] == 0.5f)
            assert(consumed == OUT_N / 2u);
        else if (rates[r] == 1.0f)
            assert(consumed == OUT_N);
        else
            assert(consumed == 2u * OUT_N);
        noctilio_shutdown();
    }

    /* Bus-speed evidence at 2.0x (track rate 1.0). */
    {
        noctilio_config_t cfg = make_cfg();
        assert(noctilio_init(&cfg) == NOCTILIO_OK);
        assert(noctilio_track_load(0, k_path) == NOCTILIO_OK);
        assert(noctilio_track_play(0) == NOCTILIO_OK);
        assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
        assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
        assert(noctilio_bus_set_speed(2.0f) == NOCTILIO_OK);
        for (uint32_t o = 0; o < OUT_N; o += k_buf)
            assert(noctilio_process(out + o, k_buf) == NOCTILIO_OK);
        uint32_t consumed = noctilio_track_position_frames(0);
        printf("    bus 2.0x: outputs=%u consumed=%u rms=%.4f\n", OUT_N, consumed,
               rms_left(out, OUT_N));
        assert(consumed == 2u * OUT_N);
        noctilio_shutdown();
    }
    remove(k_path);
    PASS();
}

int main(void) {
    printf("test_tape:\n");
    noc_tmp_path(k_path, sizeof(k_path), "tape_tone.wav");
    test_rate_two_consumes_twice();
    test_rate_half_consumes_half();
    test_rate_one_is_direct();
    test_seek_resets_phase();
    test_pitch_param_validation();
    test_bus_speed_real();
    test_tape_evidence_print();
    printf("  All passed.\n");
    return 0;
}
