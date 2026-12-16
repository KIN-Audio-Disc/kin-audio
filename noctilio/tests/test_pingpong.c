/**
 * @file test_pingpong.c
 * @brief Stage 2a: host-driven two-track ping-pong with optional crossfade.
 *
 * Both WAV sources are built as bytes in memory and written to per-process
 * temp paths at run time (no committed binary fixtures). Path loading is
 * deliberate: only a seekable source can replay from frame 0, which is the
 * supported looping case documented in docs/PINGPONG.md.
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

#define PP_SR 48000u
#define PP_BUF 128u
#define PP_FRAMES 256u                       /* 2 render quanta */
#define PP_FADE_MS 1000u
#define PP_FADE_FRAMES (PP_SR * PP_FADE_MS / 1000u)
#define PP_CHUNKS 8u
#define PP_WAV_BYTES (64u + PP_FRAMES * 4u)

static noctilio_config_t make_cfg(void) {
    noctilio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = PP_SR;
    cfg.buffer_frames = (uint16_t)PP_BUF;
    cfg.max_tracks = 2u;
    return cfg;
}

/* ── Generated in-memory WAV fixtures ────────────────────────────────── */

static void put16(uint8_t *b, size_t *n, uint16_t v) {
    b[(*n)++] = (uint8_t)v;
    b[(*n)++] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *b, size_t *n, uint32_t v) {
    b[(*n)++] = (uint8_t)v;
    b[(*n)++] = (uint8_t)(v >> 8);
    b[(*n)++] = (uint8_t)(v >> 16);
    b[(*n)++] = (uint8_t)(v >> 24);
}

/* One constant-level S16 stereo WAV: cheap, exact, and easy to compare. */
static void build_wav(uint8_t *b, size_t *len, uint32_t frames, int16_t level) {
    size_t n = 0u;
    uint32_t data_bytes = frames * 4u;
    memcpy(b + n, "RIFF", 4); n += 4u;
    put32(b, &n, 36u + data_bytes);
    memcpy(b + n, "WAVE", 4); n += 4u;
    memcpy(b + n, "fmt ", 4); n += 4u;
    put32(b, &n, 16u);
    put16(b, &n, 1u);                          /* PCM */
    put16(b, &n, 2u);                          /* stereo */
    put32(b, &n, PP_SR);
    put32(b, &n, PP_SR * 4u);
    put16(b, &n, 4u);
    put16(b, &n, 16u);
    memcpy(b + n, "data", 4); n += 4u;
    put32(b, &n, data_bytes);
    for (uint32_t i = 0u; i < frames; i++) {
        put16(b, &n, (uint16_t)level);
        put16(b, &n, (uint16_t)level);
    }
    *len = n;
}

static void write_wav(const char *path, const uint8_t *bytes, size_t len) {
    FILE *f = fopen(path, "wb");
    assert(f);
    assert(fwrite(bytes, 1u, len, f) == len);
    assert(fclose(f) == 0);
}

static void setup_pair(char *p0, size_t cap0, const char *stem0,
                       char *p1, size_t cap1, const char *stem1) {
    uint8_t w0[PP_WAV_BYTES], w1[PP_WAV_BYTES];
    size_t n0 = 0u, n1 = 0u;
    noctilio_config_t cfg = make_cfg();

    build_wav(w0, &n0, PP_FRAMES, 12000);      /* track 0: + level */
    build_wav(w1, &n1, PP_FRAMES, -12000);     /* track 1: - level */
    noc_tmp_path(p0, cap0, stem0);
    noc_tmp_path(p1, cap1, stem1);
    write_wav(p0, w0, n0);
    write_wav(p1, w1, n1);

    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0u, p0) == NOCTILIO_OK);
    assert(noctilio_track_load(1u, p1) == NOCTILIO_OK);
}

static noctilio_pingpong_config_t make_pp(uint8_t start, uint32_t fade_ms) {
    noctilio_pingpong_config_t pp;
    memset(&pp, 0, sizeof(pp));
    pp.start_track = start;
    pp.fade_ms = fade_ms;
    pp.curve = NOCTILIO_CROSSFADE_LINEAR;
    return pp;
}

/* Render quanta until a transition is reported (or max_chunks runs out).
 * The rendered audio is left in `out` so a caller can compare replays. */
static uint32_t play_until_switch(noctilio_stereo_f32_t *out, uint32_t max_chunks) {
    uint32_t chunks = 0u;
    for (uint32_t i = 0u; i < max_chunks; i++) {
        assert(noctilio_process(out + chunks * PP_BUF, PP_BUF) == NOCTILIO_OK);
        chunks++;
        if (noctilio_pingpong_tick() != 0u)
            break;
    }
    return chunks;
}

static noctilio_track_state_t state_of(uint8_t id) {
    noctilio_track_t s;
    assert(noctilio_track_get_state(id, &s) == NOCTILIO_OK);
    return s.state;
}

/* ── Fade OFF: a direct switch on EOF, no crossfade ─────────────────── */

static void test_fade_off_direct_switch(void) {
    char p0[128], p1[128];
    noctilio_stereo_f32_t out[PP_BUF * PP_CHUNKS];
    noctilio_pingpong_config_t pp = make_pp(0u, 0u);
    uint32_t chunks;

    setup_pair(p0, sizeof(p0), "pp_off0.wav", p1, sizeof(p1), "pp_off1.wav");

    assert(noctilio_pingpong_start(&pp) == NOCTILIO_OK);
    assert(noctilio_pingpong_active());
    assert(noctilio_pingpong_current_track() == 0u);
    assert(noctilio_track_position_frames(0u) == 0u);
    /* No render, no events: repeated ticks must do nothing. */
    for (uint32_t i = 0u; i < 3u; i++)
        assert(noctilio_pingpong_tick() == 0u);

    chunks = play_until_switch(out, PP_CHUNKS);
    assert(chunks >= 2u && chunks < PP_CHUNKS); /* short source reached EOF */
    assert(noctilio_pingpong_current_track() == 1u);
    assert(state_of(0u) == NOCTILIO_TRACK_STOPPED);
    assert(state_of(1u) == NOCTILIO_TRACK_PLAYING);
    /* The destination was rewound before it played. */
    assert(noctilio_track_position_frames(1u) < PP_FRAMES);
    /* Fade off never starts a crossfade. */
    assert(noctilio_crossfade_progress() == 1.0f);
    /* Drain again with no new render: one-shot. */
    assert(noctilio_pingpong_tick() == 0u);

    noctilio_pingpong_stop();
    assert(!noctilio_pingpong_active());
    noctilio_shutdown();
    remove(p0);
    remove(p1);
    PASS();
}

/* ── Two full alternations, each replaying from frame 0 ─────────────── */

static void test_two_alternations_replay_from_zero(void) {
    char p0[128], p1[128];
    noctilio_stereo_f32_t buf[PP_BUF * PP_CHUNKS];
    noctilio_stereo_f32_t t0_a[PP_BUF * PP_CHUNKS], t0_b[PP_BUF * PP_CHUNKS];
    noctilio_stereo_f32_t t1_a[PP_BUF * PP_CHUNKS], t1_b[PP_BUF * PP_CHUNKS];
    noctilio_pingpong_config_t pp = make_pp(0u, 0u);
    uint32_t n0a = 0u, n0b = 0u, n1a = 0u, n1b = 0u;
    const uint8_t seq[] = { 0u, 1u, 0u, 1u, 0u }; /* 4 transitions */

    setup_pair(p0, sizeof(p0), "pp_alt0.wav", p1, sizeof(p1), "pp_alt1.wav");
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_OK);

    for (uint32_t step = 0u; step < 4u; step++) {
        uint32_t chunks;
        assert(noctilio_pingpong_current_track() == seq[step]);
        chunks = play_until_switch(buf, PP_CHUNKS);
        assert(chunks >= 2u && chunks < PP_CHUNKS);
        assert(noctilio_pingpong_current_track() == seq[step + 1u]);
        assert(state_of(seq[step + 1u]) == NOCTILIO_TRACK_PLAYING);
        assert(noctilio_track_position_frames(seq[step + 1u]) < PP_FRAMES);
        assert(noctilio_pingpong_tick() == 0u); /* no double-trigger */

        if (step == 0u) { memcpy(t0_a, buf, chunks * PP_BUF * sizeof(*buf)); n0a = chunks; }
        if (step == 1u) { memcpy(t1_a, buf, chunks * PP_BUF * sizeof(*buf)); n1a = chunks; }
        if (step == 2u) { memcpy(t0_b, buf, chunks * PP_BUF * sizeof(*buf)); n0b = chunks; }
        if (step == 3u) { memcpy(t1_b, buf, chunks * PP_BUF * sizeof(*buf)); n1b = chunks; }
    }
    assert(noctilio_pingpong_current_track() == 0u);
    /* Same frames on the second pass through each slot: frame-0 replay. */
    assert(n0a == n0b && n1a == n1b);
    assert(memcmp(t0_a, t0_b, n0a * PP_BUF * sizeof(*t0_a)) == 0);
    assert(memcmp(t1_a, t1_b, n1a * PP_BUF * sizeof(*t1_a)) == 0);
    /* The two sources really are different audio. */
    assert(memcmp(t0_a, t1_a, n0a * PP_BUF * sizeof(*t0_a)) != 0);

    noctilio_pingpong_stop();
    noctilio_shutdown();
    remove(p0);
    remove(p1);
    PASS();
}

/* ── 1000 ms fade: starts on EOF, DONE promotes the destination ─────── */

static void test_fade_start_and_complete(void) {
    char p0[128], p1[128];
    noctilio_stereo_f32_t out[PP_BUF * PP_CHUNKS];
    noctilio_pingpong_config_t pp = make_pp(0u, PP_FADE_MS);
    uint32_t transitions = 0u;
    uint32_t chunks;
    bool done = false;

    setup_pair(p0, sizeof(p0), "pp_fade0.wav", p1, sizeof(p1), "pp_fade1.wav");
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_OK);

    /* EOF of the source starts the fade, but does NOT promote the
     * destination yet: current stays 0 until CROSSFADE_DONE. */
    chunks = play_until_switch(out, PP_CHUNKS);
    assert(chunks >= 2u && chunks < PP_CHUNKS);
    assert(noctilio_pingpong_current_track() == 0u);
    assert(noctilio_pingpong_tick() == 0u); /* no events since last tick */
    assert(noctilio_crossfade_progress() < 1.0f);

    /* The short destination hits EOF during the fade. It is not the
     * current source, so those bits are drained and ignored. */
    for (uint32_t i = 0u; i < 4u; i++) {
        assert(noctilio_process(out, PP_BUF) == NOCTILIO_OK);
        assert(noctilio_pingpong_tick() == 0u);
        assert(noctilio_pingpong_current_track() == 0u);
    }
    {
        float p = noctilio_crossfade_progress();
        assert(p > 0.0f && p < 1.0f);
    }

    for (uint32_t i = 0u; i < PP_FADE_FRAMES / PP_BUF + 8u; i++) {
        assert(noctilio_process(out, PP_BUF) == NOCTILIO_OK);
        uint32_t n = noctilio_pingpong_tick();
        if (n != 0u) {
            assert(n == 1u);
            transitions += n;
            assert(noctilio_pingpong_current_track() == 1u);
            done = true;
            break;
        }
        assert(noctilio_pingpong_current_track() == 0u);
    }
    assert(done);
    assert(transitions == 1u); /* only DONE, the start was counted earlier */
    assert(noctilio_crossfade_progress() == 1.0f);
    assert(noctilio_pingpong_tick() == 0u);

    noctilio_pingpong_stop();
    noctilio_shutdown();
    remove(p0);
    remove(p1);
    PASS();
}

/* ── Refusals, the exact maximum, stop and shutdown reset ───────────── */

static void test_config_validation_and_lifecycle(void) {
    char p0[128], p1[128];
    noctilio_pingpong_config_t pp = make_pp(0u, 0u);

    setup_pair(p0, sizeof(p0), "pp_cfg0.wav", p1, sizeof(p1), "pp_cfg1.wav");
    noctilio_pingpong_stop();
    assert(!noctilio_pingpong_active());
    assert(noctilio_pingpong_current_track() == 0u);

    assert(noctilio_pingpong_start(NULL) == NOCTILIO_ERR_PARAM);
    pp.start_track = 2u; /* id >= NOCTILIO_MAX_TRACKS */
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_ERR_PARAM);
    pp.start_track = 255u;
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_ERR_PARAM);
    pp.start_track = 0u;
    pp.fade_ms = 10001u;
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_ERR_PARAM);
    pp.fade_ms = 10000u;
    pp.curve = (noctilio_crossfade_curve_t)99;
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_ERR_PARAM);
    assert(!noctilio_pingpong_active()); /* a refusal leaves it inactive */

    /* Exactly 10000 ms is accepted (we do not wait for it to finish). */
    pp.curve = NOCTILIO_CROSSFADE_LINEAR;
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_OK);
    assert(noctilio_pingpong_active());
    assert(noctilio_pingpong_current_track() == 0u);
    for (uint32_t i = 0u; i < 3u; i++)
        assert(noctilio_pingpong_tick() == 0u);

    noctilio_pingpong_stop();
    assert(!noctilio_pingpong_active());
    assert(noctilio_pingpong_current_track() == 0u);

    /* The engine's shutdown hook resets the controller too. */
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_OK);
    assert(noctilio_pingpong_active());
    noctilio_shutdown();
    assert(!noctilio_pingpong_active());
    assert(noctilio_pingpong_current_track() == 0u);
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_ERR_STATE);
    assert(!noctilio_pingpong_active());

    remove(p0);
    remove(p1);
    PASS();
}

/* ── Stage 2b: beat-phase-aligned hand-offs ──────────────────────────── */
/*
 * Two 120 BPM click tracks are generated into WAV files just like the
 * stage-2a fixtures, but long enough (8 s) for the causal beat trackers to
 * lock (~4 s) before the 500 ms lookahead window. The HOST feeds each
 * caller-owned instance from its own click stream while rendering — the
 * controller never calls noctilio_beat_push().
 *
 * The two instances are local to each test (16 KiB of host stack), never
 * engine statics: test_size_budget.cmake gates device static RAM and the
 * compile-time assertions below pin the sizes we rely on.
 */
#define PA_SR          48000u
#define PA_SECONDS     8u
#define PA_FRAMES      (PA_SR * PA_SECONDS)
#define PA_WINDOW_MS   500u
#define PA_WINDOW_FRAMES (PA_SR * PA_WINDOW_MS / 1000u)
#define PA_WIDTH       96.0f
#define PA_AMP         0.9f
#define PA_CHUNKS      (PA_FRAMES / PP_BUF)

_Static_assert(sizeof(noctilio_pingpong_alignment_t) <= 32u,
               "alignment config must stay a small value struct");
_Static_assert(NOCTILIO_BEAT_INSTANCE_BYTES == 8192u,
               "beat instances are caller-owned; no engine static instance");

typedef struct {
    noctilio_beat_instance_t beat0, beat1;
    uint8_t *wav0, *wav1;
    char path0[128], path1[128];
    uint32_t cursor0, cursor1;
    float bpm0, bpm1, offset0, offset1;
} align_ctx_t;

static const float PA_PI = 3.14159265358979323846f;

static float pa_click(float x, float period, float offset) {
    float p = fmodf(x + offset, period);
    if (p < PA_WIDTH)
        return PA_AMP * 0.5f * (1.0f - cosf((2.0f * PA_PI * p) / PA_WIDTH));
    return 0.0f;
}

static uint8_t *pa_click_wav(float bpm, float offset, size_t *len) {
    uint8_t *b = (uint8_t *)malloc(64u + (size_t)PA_FRAMES * 4u);
    size_t n = 0u;
    uint32_t data_bytes = PA_FRAMES * 4u;
    assert(b);
    memcpy(b + n, "RIFF", 4); n += 4u;
    put32(b, &n, 36u + data_bytes);
    memcpy(b + n, "WAVE", 4); n += 4u;
    memcpy(b + n, "fmt ", 4); n += 4u;
    put32(b, &n, 16u);
    put16(b, &n, 1u);
    put16(b, &n, 2u);
    put32(b, &n, PA_SR);
    put32(b, &n, PA_SR * 4u);
    put16(b, &n, 4u);
    put16(b, &n, 16u);
    memcpy(b + n, "data", 4); n += 4u;
    put32(b, &n, data_bytes);
    float period = (float)PA_SR * 60.0f / bpm;
    for (uint32_t i = 0u; i < PA_FRAMES; i++) {
        int16_t s = (int16_t)(pa_click((float)i + 0.5f, period, offset) * 30000.0f);
        put16(b, &n, (uint16_t)s);
        put16(b, &n, (uint16_t)s);
    }
    *len = n;
    return b;
}

static void pa_setup(align_ctx_t *c, float bpm0, float bpm1,
                     float offset0, float offset1) {
    noctilio_config_t cfg = make_cfg();
    size_t n0 = 0u, n1 = 0u;
    memset(c, 0, sizeof(*c));
    c->bpm0 = bpm0; c->bpm1 = bpm1;
    c->offset0 = offset0; c->offset1 = offset1;
    c->wav0 = pa_click_wav(bpm0, offset0, &n0);
    c->wav1 = pa_click_wav(bpm1, offset1, &n1);
    noc_tmp_path(c->path0, sizeof(c->path0), "pp_align0.wav");
    noc_tmp_path(c->path1, sizeof(c->path1), "pp_align1.wav");
    write_wav(c->path0, c->wav0, n0);
    write_wav(c->path1, c->wav1, n1);
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0u, c->path0) == NOCTILIO_OK);
    assert(noctilio_track_load(1u, c->path1) == NOCTILIO_OK);
    assert(noctilio_beat_init(&c->beat0, PA_SR, NOCTILIO_BEAT_DEFAULT_FRAME_HOP)
           == NOCTILIO_OK);
    assert(noctilio_beat_init(&c->beat1, PA_SR, NOCTILIO_BEAT_DEFAULT_FRAME_HOP)
           == NOCTILIO_OK);
}

static void pa_teardown(align_ctx_t *c) {
    assert(noctilio_pingpong_set_beat(0u, NULL) == NOCTILIO_OK);
    assert(noctilio_pingpong_set_beat(1u, NULL) == NOCTILIO_OK);
    noctilio_pingpong_stop();
    noctilio_shutdown();
    remove(c->path0);
    remove(c->path1);
    free(c->wav0);
    free(c->wav1);
}

/* One render quantum: host feeds each instance from ITS OWN source, then
 * renders and ticks. `feed1 == false` models a tracker that was never
 * fed, i.e. confidence 0 (the low-confidence fallback case). */
static uint32_t pa_step(align_ctx_t *c, bool feed1) {
    noctilio_stereo_f32_t out[PP_BUF], f0[PP_BUF], f1[PP_BUF];
    float p0 = (float)PA_SR * 60.0f / c->bpm0;
    float p1 = (float)PA_SR * 60.0f / c->bpm1;
    for (uint32_t i = 0u; i < PP_BUF; i++) {
        float s = pa_click((float)(c->cursor0 + i) + 0.5f, p0, c->offset0);
        f0[i].left = s; f0[i].right = s;
        if (feed1) {
            s = pa_click((float)(c->cursor1 + i) + 0.5f, p1, c->offset1);
            f1[i].left = s; f1[i].right = s;
        }
    }
    noctilio_beat_push(&c->beat0, f0, PP_BUF);
    c->cursor0 += PP_BUF;
    if (feed1) {
        noctilio_beat_push(&c->beat1, f1, PP_BUF);
        c->cursor1 += PP_BUF;
    }
    assert(noctilio_process(out, PP_BUF) == NOCTILIO_OK);
    return noctilio_pingpong_tick();
}

static noctilio_pingpong_alignment_t pa_cfg(bool enabled, float min_conf,
                                            float bpm_tol) {
    noctilio_pingpong_alignment_t a;
    memset(&a, 0, sizeof(a));
    a.enabled = enabled;
    a.sample_rate = PA_SR;
    a.window_ms = PA_WINDOW_MS;
    a.phase_tolerance = 0.08f;       /* 0.08 beat = 40 ms at 120 BPM */
    a.min_confidence = min_conf;
    a.bpm_tolerance = bpm_tol;
    return a;
}

static void pa_attach(align_ctx_t *c, noctilio_pingpong_alignment_t a,
                      uint32_t fade_ms) {
    noctilio_pingpong_config_t pp = make_pp(0u, fade_ms);
    assert(noctilio_pingpong_set_alignment(&a) == NOCTILIO_OK);
    assert(noctilio_pingpong_set_beat(0u, &c->beat0) == NOCTILIO_OK);
    assert(noctilio_pingpong_set_beat(1u, &c->beat1) == NOCTILIO_OK);
    assert(noctilio_pingpong_start(&pp) == NOCTILIO_OK);
}

static void test_alignment_config_validation(void) {
    noctilio_pingpong_alignment_t a = pa_cfg(true, 0.9f, 1.0f);
    bool aligned = true;
    float pd = 1.0f, bd = 1.0f;

    assert(noctilio_pingpong_set_alignment(NULL) == NOCTILIO_ERR_PARAM);
    a.sample_rate = 0u;
    assert(noctilio_pingpong_set_alignment(&a) == NOCTILIO_ERR_PARAM);
    a = pa_cfg(true, 0.9f, 1.0f);
    a.window_ms = 0u;
    assert(noctilio_pingpong_set_alignment(&a) == NOCTILIO_ERR_PARAM);
    a = pa_cfg(true, 0.9f, 1.0f);
    a.phase_tolerance = 0.51f;
    assert(noctilio_pingpong_set_alignment(&a) == NOCTILIO_ERR_PARAM);
    a = pa_cfg(true, 0.9f, 1.0f);
    a.phase_tolerance = -0.01f;
    assert(noctilio_pingpong_set_alignment(&a) == NOCTILIO_ERR_PARAM);
    a = pa_cfg(true, 0.9f, 1.0f);
    a.min_confidence = 1.01f;
    assert(noctilio_pingpong_set_alignment(&a) == NOCTILIO_ERR_PARAM);
    a = pa_cfg(true, 0.9f, 1.0f);
    a.bpm_tolerance = -1.0f;
    assert(noctilio_pingpong_set_alignment(&a) == NOCTILIO_ERR_PARAM);
    a = pa_cfg(true, 0.9f, 1.0f);
    assert(noctilio_pingpong_set_alignment(&a) == NOCTILIO_OK);
    assert(noctilio_pingpong_set_beat(2u, NULL) == NOCTILIO_ERR_PARAM);
    assert(noctilio_pingpong_set_beat(0u, NULL) == NOCTILIO_OK);
    noctilio_pingpong_alignment_status(&aligned, &pd, &bd);
    assert(!aligned && pd == 0.0f && bd == 0.0f);
    noctilio_pingpong_alignment_status(NULL, NULL, NULL); /* all NULL is OK */
    printf("  alignment cfg=%zu bytes; instance=%zu bytes (caller-owned)\n",
           sizeof(noctilio_pingpong_alignment_t), sizeof(noctilio_beat_instance_t));
    PASS();
}

static void test_aligned_handoff_before_eof(void) {
    align_ctx_t c;
    bool saw_aligned = false, started = false, done = false;
    float last_pd = 0.0f, last_bd = 0.0f;
    uint32_t start_chunk = 0u, start_pos = 0u;

    pa_setup(&c, 120.0f, 120.0f, 0.0f, 480.0f); /* 480 frames = 0.02 beat */
    pa_attach(&c, pa_cfg(true, 0.9f, 1.0f), PP_FADE_MS);

    for (uint32_t i = 0u; i < PA_CHUNKS + PP_FADE_FRAMES / PP_BUF + 8u; i++) {
        uint32_t pos = noctilio_track_position_frames(0u);
        uint32_t len = noctilio_track_length_frames(0u);
        bool aligned = false;
        float pd = 0.0f, bd = 0.0f;
        noctilio_pingpong_alignment_status(&aligned, &pd, &bd);
        if (aligned) {
            saw_aligned = true;
            last_pd = pd;
            last_bd = bd;
        }
        if (!started && pos >= len) {
            printf("  EOF reached at chunk %u before alignment\n", i);
            assert(0);
        }
        uint32_t n = pa_step(&c, true);
        if (n != 0u && !started) {
            bool fired_aligned = false;
            float fired_pd = 0.0f, fired_bd = 0.0f;
            noctilio_pingpong_alignment_status(&fired_aligned, &fired_pd,
                                               &fired_bd);
            if (fired_aligned) {
                saw_aligned = true;
                last_pd = fired_pd;
                last_bd = fired_bd;
            }
            started = true;
            start_chunk = i;
            start_pos = pos;
            assert(n == 1u);
            assert(saw_aligned);
            assert(pos < len && (len - pos) <= PA_WINDOW_FRAMES + PP_BUF);
            assert(noctilio_pingpong_current_track() == 0u); /* fade pending */
            assert(noctilio_crossfade_progress() < 1.0f);
            assert(state_of(0u) == NOCTILIO_TRACK_CROSSFADING);
            assert(state_of(1u) == NOCTILIO_TRACK_PLAYING);
            assert(noctilio_pingpong_tick() == 0u);           /* one-shot */
        } else if (n != 0u && started) {
            assert(n == 1u);
            assert(noctilio_pingpong_current_track() == 1u); /* DONE */
            assert(noctilio_crossfade_progress() == 1.0f);
            done = true;
            break;
        }
    }
    assert(started && done);
    printf("  aligned fade at chunk %u, frame %u/%u; phase_delta=%.4f "
           "bpm_delta=%.3f (limits 0.08 / 1.0)\n",
           start_chunk, start_pos, PA_FRAMES, last_pd, last_bd);
    assert(last_pd <= 0.08f && last_bd <= 1.0f);

    pa_teardown(&c);
    PASS();
}

/* enabled=false or an un-fed (confidence 0) tracker: the original EOF
 * switch must still happen, and only at the end of the source. */
static void check_eof_fallback(const char *label, bool enabled, bool feed1) {
    align_ctx_t c;
    uint32_t pos = 0u, len = 0u;
    bool switched = false;

    pa_setup(&c, 120.0f, 120.0f, 0.0f, 480.0f);
    pa_attach(&c, pa_cfg(enabled, 0.9f, 1.0f), 0u);
    for (uint32_t i = 0u; i < PA_CHUNKS + 4u; i++) {
        bool aligned = false;
        float pd = 0.0f, bd = 0.0f;
        noctilio_pingpong_alignment_status(&aligned, &pd, &bd);
        assert(!aligned);
        pos = noctilio_track_position_frames(0u);
        len = noctilio_track_length_frames(0u);
        if (pa_step(&c, feed1) != 0u) {
            switched = true;
            break;
        }
    }
    assert(switched);
    assert(pos + 2u * PP_BUF >= len);  /* at EOF, not inside the window */
    assert(noctilio_pingpong_current_track() == 1u);
    assert(state_of(0u) == NOCTILIO_TRACK_STOPPED);
    assert(state_of(1u) == NOCTILIO_TRACK_PLAYING);
    printf("  %s: switched at frame %u/%u (window starts %u)\n",
           label, pos, len, len - PA_WINDOW_FRAMES);

    pa_teardown(&c);
    PASS();
}

static void test_alignment_disabled_fallback(void) {
    check_eof_fallback("disabled", false, true);
}

static void test_low_confidence_fallback(void) {
    check_eof_fallback("low confidence", true, false);
}

static void test_incompatible_bpm_fallback(void) {
    align_ctx_t c;
    uint32_t pos = 0u, len = 0u;
    float max_bd = 0.0f;
    bool switched = false;

    pa_setup(&c, 120.0f, 140.0f, 0.0f, 0.0f);
    pa_attach(&c, pa_cfg(true, 0.9f, 1.0f), 0u);
    for (uint32_t i = 0u; i < PA_CHUNKS + 4u; i++) {
        bool aligned = false;
        float pd = 0.0f, bd = 0.0f;
        noctilio_pingpong_alignment_status(&aligned, &pd, &bd);
        assert(!aligned);
        if (bd > max_bd)
            max_bd = bd;
        pos = noctilio_track_position_frames(0u);
        len = noctilio_track_length_frames(0u);
        if (pa_step(&c, true) != 0u) {
            switched = true;
            break;
        }
    }
    assert(switched);
    assert(max_bd > 5.0f);             /* 120 vs 140 BPM never meets 1.0 */
    assert(pos + 2u * PP_BUF >= len);
    assert(noctilio_pingpong_current_track() == 1u);
    printf("  incompatible BPMs: max delta %.1f, switched at frame %u/%u\n",
           max_bd, pos, len);

    pa_teardown(&c);
    PASS();
}

static void test_no_new_static_beat_ram(void) {
    assert(sizeof(noctilio_pingpong_alignment_t) <= 32u);
    assert(sizeof(noctilio_beat_instance_t) == NOCTILIO_BEAT_INSTANCE_BYTES);
    /* The engine is not given an instance: the tests above keep theirs on
     * the host stack. The device static-RAM sum is gated by CTest's
     * test_size_budget (see docs/BEAT_TRACKING.md / tests/noc_budget.cmake). */
    printf("  no engine-owned beat instance: config %zu B, instances stay "
           "caller-owned (8,192 B each)\n", sizeof(noctilio_pingpong_alignment_t));
    PASS();
}

int main(void) {
    printf("noctilio ping-pong tests\n");
    test_fade_off_direct_switch();
    test_two_alternations_replay_from_zero();
    test_fade_start_and_complete();
    test_config_validation_and_lifecycle();
    test_alignment_config_validation();
    test_aligned_handoff_before_eof();
    test_alignment_disabled_fallback();
    test_low_confidence_fallback();
    test_incompatible_bpm_fallback();
    test_no_new_static_beat_ram();
    printf("all ping-pong tests passed\n");
    return 0;
}
