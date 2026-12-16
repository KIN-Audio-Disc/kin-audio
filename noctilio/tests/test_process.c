/**
 * @file test_process.c
 * @brief Audio-level regression tests for the render entry point (A1).
 *
 * noctilio_process() must pull decoded PCM from every PLAYING/CROSSFADING
 * track, apply per-track volume/pan and the crossfade curve, sum to the
 * output, and run the master bus — producing actual sample values, verified
 * here against analytically computed expectations. Also covers silence when
 * uninitialised, chunked rendering, and end-of-stream behaviour.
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
static const uint32_t k_blocks = 4096; /* frames per generated file */

/* ── Helpers ──────────────────────────────────────────────────────────── */

static void write_tone_wav(const char *path, float freq, float amp_l, float amp_r,
                           uint32_t frames) {
    noctilio_codec_ctx_t *enc;
    assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, k_sr, &enc) == NOCTILIO_OK);

    noctilio_stereo_f32_t *tone = (noctilio_stereo_f32_t *)malloc(frames * sizeof(*tone));
    assert(tone);
    for (uint32_t i = 0; i < frames; i++) {
        float t = (float)i / (float)k_sr;
        tone[i].left = amp_l * sinf(2.0f * (float)M_PI * freq * t);
        tone[i].right = amp_r * sinf(2.0f * (float)M_PI * freq * t + 0.4f);
    }
    assert(noctilio_encode_write(enc, tone, frames) == NOCTILIO_OK);
    noctilio_encode_close(enc);
    free(tone);
}

static float tone_l(float freq, float amp_l, uint32_t frame) {
    float t = (float)frame / (float)k_sr;
    return amp_l * sinf(2.0f * (float)M_PI * freq * t);
}

/* Bus and track balance hard-left: per-track balance -1 keeps L at unity
 * (right zeroed), bus balance -1 likewise — the equal-power pan interior
 * is bypassed so expectations stay 1:1 with the decoded tone. */
static void setup_balance_left(void) {
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(1, -1.0f) == NOCTILIO_OK);
}

static noctilio_config_t make_cfg(void) {
    noctilio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = k_sr;
    cfg.buffer_frames = k_buf;
    cfg.max_tracks = 2;
    return cfg;
}

/* ── Crossfade idle/abort (folded in from the former test_crossfade.c) ──
 * test_process.c already drives real crossfades end to end (see
 * test_render_crossfade); these two explicit checks pin the idle progress
 * value and the abort-without-a-fade path so nothing is lost. */

static void test_crossfade_idle_and_abort(void) {
    /* 1.0 = complete/not active, with no engine state at all. */
    assert(noctilio_crossfade_progress() == 1.0f);

    noctilio_config_t cfg_idle = make_cfg();
    assert(noctilio_init(&cfg_idle) == NOCTILIO_OK);
    noctilio_crossfade_abort(); /* should not crash */
    assert(noctilio_crossfade_progress() == 1.0f);
    noctilio_shutdown();
    PASS();
}

/* ── A1: uninitialised engine returns silence ─────────────────────────── */

static void test_uninitialised_returns_silence(void) {
    noctilio_shutdown(); /* guarantee not initialised */
    assert(!noctilio_is_initialised());

    noctilio_stereo_f32_t out[64];
    for (int i = 0; i < 64; i++) {
        out[i].left = 1.0f;
        out[i].right = 1.0f;
    }
    noctilio_err_t err = noctilio_process(out, 64);
    assert(err == NOCTILIO_ERR_STATE);
    for (int i = 0; i < 64; i++) {
        assert(out[i].left == 0.0f);
        assert(out[i].right == 0.0f);
    }
    PASS();
}

/* ── I9: pause/resume error taxonomy ──────────────────────────────────
 * Pause on a slot with no source is NOT_FOUND (was OK); resume on a
 * track that is not paused is STATE (was OK); resume with no source at
 * all is STATE too (a stopped track is not paused). */

static void test_pause_resume_errors(void) {
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);

    /* Empty slots: pause -> NOT_FOUND, resume -> STATE. */
    assert(noctilio_track_pause(0) == NOCTILIO_ERR_NOT_FOUND);
    assert(noctilio_track_resume(0) == NOCTILIO_ERR_STATE);
    assert(noctilio_track_play(0) == NOCTILIO_ERR_NOT_FOUND);
    assert(noctilio_track_seek_ms(0, 100) == NOCTILIO_ERR_NOT_FOUND);

    noctilio_shutdown();
    PASS();
}

/* ── A1: single track renders the decoded PCM ─────────────────────────── */

static void test_render_single_track(void) {
    char path[128];
    noc_tmp_path(path, sizeof(path), "proc_track0.wav");
    write_tone_wav(path, 440.0f, 0.5f, 0.25f, k_blocks);

    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();

    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);

    /* 0 dB, balance -1: out.left = decoded tone, right channel silent. */
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(440.0f, 0.5f, i)) < 0.02f);
        assert(fabsf(out[i].right) < 0.02f);
    }

    /* Track position advanced by exactly one buffer. */
    assert(noctilio_track_position_frames(0) == k_buf);

    noctilio_shutdown();
    remove(path);
    PASS();
}

/* ── A1: per-track volume is applied ──────────────────────────────────── */

static void test_render_volume(void) {
    char path[128];
    noc_tmp_path(path, sizeof(path), "proc_vol.wav");
    write_tone_wav(path, 440.0f, 0.5f, 0.25f, k_blocks);

    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();

    /* -6 dB ≈ 0.5012 linear */
    assert(noctilio_track_set_volume(0, -6.0f) == NOCTILIO_OK);

    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);

    for (uint32_t i = 0; i < k_buf; i++) {
        float expected = 0.50119f * tone_l(440.0f, 0.5f, i);
        assert(fabsf(out[i].left - expected) < 0.02f);
    }

    noctilio_shutdown();
    remove(path);
    PASS();
}

/* ── A1: paused tracks render silence; two tracks sum ─────────────────── */

static void test_render_two_tracks_sum(void) {
    char p0[128], p1[128];
    noc_tmp_path(p0, sizeof(p0), "proc_sum0.wav");
    noc_tmp_path(p1, sizeof(p1), "proc_sum1.wav");
    write_tone_wav(p0, 440.0f, 0.5f, 0.25f, k_blocks);
    write_tone_wav(p1, 220.0f, 0.3f, 0.1f, k_blocks);

    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, p0) == NOCTILIO_OK);
    assert(noctilio_track_load(1, p1) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_play(1) == NOCTILIO_OK);
    setup_balance_left();

    /* Track 1 paused: only track 0 renders. */
    assert(noctilio_track_pause(1) == NOCTILIO_OK);
    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(440.0f, 0.5f, i)) < 0.02f);
    }

    /* Both playing: the mix is the sample-accurate sum. Track 0 sits at
     * frame 256 (consumed while track 1 was paused); track 1 starts from its
     * own frame 0. */
    assert(noctilio_track_resume(1) == NOCTILIO_OK);
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    for (uint32_t i = 0; i < k_buf; i++) {
        float expected = tone_l(440.0f, 0.5f, k_buf + i) + tone_l(220.0f, 0.3f, i);
        assert(fabsf(out[i].left - expected) < 0.02f);
    }

    noctilio_shutdown();
    remove(p0);
    remove(p1);
    PASS();
}

/* ── A1: crossfade curves fade in/out and complete ────────────────────── */

static void test_render_crossfade(void) {
    char p0[128], p1[128];
    noc_tmp_path(p0, sizeof(p0), "proc_xf0.wav");
    noc_tmp_path(p1, sizeof(p1), "proc_xf1.wav");
    /* Files long enough that neither track hits EOF during the test. */
    const uint32_t long_blocks = 16384;
    write_tone_wav(p0, 440.0f, 0.5f, 0.25f, long_blocks);
    write_tone_wav(p1, 220.0f, 0.3f, 0.1f, long_blocks);

    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, p0) == NOCTILIO_OK);
    assert(noctilio_track_load(1, p1) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();

    assert(noctilio_crossfade_start(0, 1, 100 /* ms */, NOCTILIO_CROSSFADE_LINEAR) == NOCTILIO_OK);

    const uint32_t xfade_frames = (uint32_t)((uint64_t)k_sr * 100u / 1000u);
    noctilio_stereo_f32_t out[k_buf];

    /* First buffer: progress = 0 -> only the from-track. */
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(440.0f, 0.5f, i)) < 0.02f);
    }

    /* Halfway (2400 frames): out = (1-p)*A + p*B, p = 0.5. */
    uint32_t calls = (2400u / k_buf); /* 9 full buffers -> 2304 frames */
    for (uint32_t c = 0; c < calls; c++) {
        assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    }
    float p = (float)(calls * k_buf) / (float)xfade_frames;
    /* 9 DMA buffers = 2304 of 4800 frames — near, not exactly, halfway. */
    assert(p > 0.45f && p < 0.55f);
    for (uint32_t i = 0; i < k_buf; i++) {
        uint32_t frame = calls * k_buf + i;
        float expected = (1.0f - p) * tone_l(440.0f, 0.5f, frame) + p * tone_l(220.0f, 0.3f, frame);
        assert(fabsf(out[i].left - expected) < 0.02f);
    }

    /* Fade the rest of the way: the crossfade must complete, track 0 stops
     * and the output becomes track 1 alone, xfade state cleared. */
    uint32_t remaining_calls = (xfade_frames - calls * k_buf + k_buf - 1) / k_buf + 2;
    for (uint32_t c = 0; c < remaining_calls; c++) {
        assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    }
    assert(noctilio_crossfade_progress() == 1.0f);
    noctilio_track_t s0, s1;
    assert(noctilio_track_get_state(0, &s0) == NOCTILIO_OK);
    assert(noctilio_track_get_state(1, &s1) == NOCTILIO_OK);
    assert(s0.state == NOCTILIO_TRACK_STOPPED);
    assert(s1.state == NOCTILIO_TRACK_PLAYING);

    /* After the fade, track 1 renders alone from its own current position. */
    uint32_t pos1 = noctilio_track_position_frames(1);
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(220.0f, 0.3f, pos1 + i)) < 0.02f);
    }

    noctilio_shutdown();
    remove(p0);
    remove(p1);
    PASS();
}

/* ── A1: one render call spanning several DMA chunks ──────────────────── */

static void test_render_multiblock_request(void) {
    char path[128];
    noc_tmp_path(path, sizeof(path), "proc_multi.wav");
    write_tone_wav(path, 440.0f, 0.5f, 0.25f, k_blocks);

    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();

    /* Request 3x the DMA buffer in one call (buffer_frames = 256). */
    noctilio_stereo_f32_t out[3 * k_buf];
    assert(noctilio_process(out, 3 * k_buf) == NOCTILIO_OK);

    for (uint32_t i = 0; i < 3 * k_buf; i++) {
        assert(fabsf(out[i].left - tone_l(440.0f, 0.5f, i)) < 0.02f);
    }
    assert(noctilio_track_position_frames(0) == 3 * k_buf);

    noctilio_shutdown();
    remove(path);
    PASS();
}

/* ── A1: end of stream stops the track and silences the output ────────── */

static void test_render_end_of_stream(void) {
    char path[128];
    noc_tmp_path(path, sizeof(path), "proc_eof.wav");
    write_tone_wav(path, 440.0f, 0.5f, 0.25f, k_blocks);

    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    setup_balance_left();

    /* The file is k_blocks = 4096 frames = 16 DMA buffers. Drain it, then
     * one more call hits EOF and one more renders pure silence. */
    noctilio_stereo_f32_t out[k_buf];
    for (uint32_t c = 0; c < (k_blocks / k_buf); c++) {
        assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    }
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK); /* hits EOF */

    noctilio_track_t s;
    assert(noctilio_track_get_state(0, &s) == NOCTILIO_OK);
    assert(s.state == NOCTILIO_TRACK_STOPPED);

    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    for (uint32_t i = 0; i < k_buf; i++) {
        assert(out[i].left == 0.0f);
        assert(out[i].right == 0.0f);
    }

    noctilio_shutdown();
    remove(path);
    PASS();
}

int main(void) {
    printf("test_process:\n");
    test_crossfade_idle_and_abort();
    test_uninitialised_returns_silence();
    test_pause_resume_errors();
    test_render_single_track();
    test_render_volume();
    test_render_two_tracks_sum();
    test_render_crossfade();
    test_render_multiblock_request();
    test_render_end_of_stream();
    printf("  All passed.\n");
    return 0;
}
