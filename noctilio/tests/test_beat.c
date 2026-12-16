/**
 * @file test_beat.c
 * @brief Stage 1b beat tracker: generated fixtures, no binary files.
 *
 * Determinism is the point: every fixture is synthesised in this file, the
 * tracker lives in a caller-owned instance, and the same logical stream
 * must produce the same bytes whether it arrives in 128-frame or 4096-frame
 * pushes. Silence must stay unlocked; metronomes at 120/140 BPM and their
 * ±2% variants must settle to the right tempo.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR       48000u
#define HOP      NOCTILIO_BEAT_DEFAULT_FRAME_HOP
/* 4096 * 120 frames: a whole number of both 128-frame and 4096-frame
 * pushes, so the chunk-invariance test compares the same logical stream. */
#define NFRAMES  (4096u * 120u)
#define MAX_EVT  512u
#define PI       3.14159265358979323846f

#define PASS() printf("  PASS: %s\n", __func__)

typedef struct {
    float bpm;
    float amp;
    float off_amp;      /* 0 = plain metronome; >0 = syncopated offbeats */
    float width_frames;
    uint32_t drift_at;  /* 0 = constant tempo; else frame of a +2% step */
    float bpm_after;
} fixture_t;

typedef struct {
    noctilio_beat_instance_t inst;
    uint64_t frame[MAX_EVT];
    float    bpm[MAX_EVT];
    float    conf[MAX_EVT];
    float    phase[MAX_EVT];
    uint32_t n;
    noctilio_beat_t final;
} run_t;

static fixture_t metro(float bpm) {
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.bpm = bpm;
    f.amp = 0.9f;
    f.width_frames = 96.0f;  /* 2 ms Hann-shaped click */
    return f;
}

static float fixture_sample(uint32_t frame, const fixture_t *f) {
    float bpm = (f->drift_at != 0u && frame >= f->drift_at) ? f->bpm_after : f->bpm;
    float period = (float)SR * 60.0f / bpm;
    float x = (float)frame + 0.5f;
    float v = 0.0f;
    float p = fmodf(x, period);
    if (p < f->width_frames)
        v = f->amp * 0.5f * (1.0f - cosf((2.0f * PI * p) / f->width_frames));
    if (f->off_amp > 0.0f) {
        float q = fmodf(x + 0.5f * period, period);
        if (q < f->width_frames) {
            float o = f->off_amp * 0.5f * (1.0f - cosf((2.0f * PI * q) / f->width_frames));
            if (o > v)
                v = o;
        }
    }
    return v;
}

static void run_fixture(run_t *r, const fixture_t *f, uint32_t nframes, uint32_t chunk) {
    assert(nframes % chunk == 0u);
    assert(noctilio_beat_init(&r->inst, SR, HOP) == NOCTILIO_OK);
    r->n = 0u;
    static noctilio_stereo_f32_t buf[4096];
    for (uint32_t base = 0u; base < nframes; base += chunk) {
        uint32_t n = chunk;
        if (n > 4096u)
            n = 4096u;
        for (uint32_t i = 0u; i < n; i++) {
            float s = fixture_sample(base + i, f);
            buf[i].left = s;
            buf[i].right = s;
        }
        noctilio_beat_push(&r->inst, buf, n);
        noctilio_beat_t e;
        while (noctilio_beat_poll(&r->inst, &e)) {
            if (r->n < MAX_EVT) {
                r->frame[r->n] = e.beat_frame;
                r->bpm[r->n] = e.bpm;
                r->conf[r->n] = e.confidence;
                r->phase[r->n] = e.phase;
                r->n++;
            }
        }
    }
    noctilio_beat_state(&r->inst, &r->final);
}

static uint64_t fnv_step(uint64_t h, uint64_t v) {
    for (uint32_t b = 0u; b < 8u; b++) {
        h ^= (v >> (8u * b)) & 0xffu;
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t golden_hash(const run_t *r) {
    uint64_t h = 1469598103934665603ULL;
    for (uint32_t i = 0u; i < r->n; i++) {
        h = fnv_step(h, r->frame[i]);
        uint32_t bits;
        memcpy(&bits, &r->bpm[i], sizeof bits);
        h = fnv_step(h, bits);
    }
    uint32_t bits;
    memcpy(&bits, &r->final.bpm, sizeof bits);
    h = fnv_step(h, bits);
    return h;
}

/* ── contract / silence ───────────────────────────────────────────────── */

static void test_size_and_params(void) {
    assert(noctilio_beat_state_bytes() == NOCTILIO_BEAT_INSTANCE_BYTES);
    static noctilio_beat_instance_t inst;
    assert(noctilio_beat_init(&inst, SR, HOP) == NOCTILIO_OK);
    assert(noctilio_beat_init(NULL, SR, HOP) == NOCTILIO_ERR_PARAM);
    assert(noctilio_beat_init(&inst, 0u, HOP) == NOCTILIO_ERR_PARAM);
    assert(noctilio_beat_init(&inst, SR, 0u) == NOCTILIO_ERR_PARAM);
    assert(noctilio_beat_init(&inst, SR, SR / ((uint32_t)NOCTILIO_BEAT_MAX_HOP_RATE + 1u))
           == NOCTILIO_ERR_PARAM);  /* 514 hops/s > the supported 512 */
    noctilio_beat_t s;
    noctilio_beat_state(&inst, &s);
    assert(s.bpm == 0.0f && s.confidence == 0.0f && s.beat_frame == 0u);
    assert(!noctilio_beat_poll(&inst, &s));
    noctilio_beat_reset(&inst);
    noctilio_beat_state(&inst, &s);
    assert(s.bpm == 0.0f && s.confidence == 0.0f);
    printf("  instance bytes=%zu (static_assert proves the private state fits)\n",
           noctilio_beat_state_bytes());
    PASS();
}

static void test_silence(void) {
    run_t r;
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.bpm = 120.0f;
    f.amp = 0.0f;
    f.width_frames = 96.0f;
    run_fixture(&r, &f, NFRAMES, HOP);
    assert(r.n == 0u);
    assert(r.final.bpm == 0.0f);
    assert(r.final.confidence == 0.0f);
    assert(r.final.beat_frame == 0u);
    PASS();
}

/* ── tempo accuracy and event placement ──────────────────────────────── */

static void check_metronome(float bpm, const char *label) {
    fixture_t f = metro(bpm);
    run_t r;
    run_fixture(&r, &f, NFRAMES, HOP);

    float period = (float)SR * 60.0f / bpm;
    uint32_t settled = 0u;
    for (uint32_t i = 0u; i < r.n; i++) {
        if (r.frame[i] < 4u * (uint32_t)period)
            continue;
        float cycles = (float)r.frame[i] / period;
        float nearest = floorf(cycles + 0.5f);
        float err_frames = fabsf(cycles - nearest) * period;
        if (getenv("BEAT_DEBUG") != NULL || err_frames > 180.0f) { /* 3.75 ms at 48 kHz */
            printf("  %s: event %u at frame %llu, %.1f frames from a beat\n",
                   label, i, (unsigned long long)r.frame[i], err_frames);
        }
        assert(err_frames <= 180.0f);  /* 3.75 ms at 48 kHz */
        settled++;
    }
    printf("  %s: bpm=%.3f (target %.3f) conf=%.2f events=%u settled=%u hash=%016llx\n",
           label, r.final.bpm, bpm, r.final.confidence, r.n, settled,
           (unsigned long long)golden_hash(&r));
    assert(fabsf(r.final.bpm - bpm) <= 1.5f);
    assert(r.final.confidence >= 0.99f);
    assert(settled >= 8u);
    PASS();
}

static void test_120(void) { check_metronome(120.0f, "120bpm"); }
static void test_140(void) { check_metronome(140.0f, "140bpm"); }
static void test_122_4(void) { check_metronome(122.4f, "120+2pct"); }
static void test_117_6(void) { check_metronome(117.6f, "120-2pct"); }
static void test_142_8(void) { check_metronome(142.8f, "140+2pct"); }
static void test_137_2(void) { check_metronome(137.2f, "140-2pct"); }

static void test_step_drift(void) {
    fixture_t f = metro(120.0f);
    f.drift_at = SR * 5u;
    f.bpm_after = 122.4f;
    run_t r;
    run_fixture(&r, &f, NFRAMES, HOP);
    printf("  step drift: bpm=%.3f (target 122.400) conf=%.2f events=%u\n",
           r.final.bpm, r.final.confidence, r.n);
    assert(fabsf(r.final.bpm - 122.4f) <= 1.5f);
    assert(r.final.confidence >= 0.99f);
    PASS();
}

static void test_syncopated(void) {
    fixture_t f = metro(120.0f);
    f.off_amp = 0.45f;
    run_t r;
    run_fixture(&r, &f, NFRAMES, HOP);
    printf("  syncopated: bpm=%.3f (target 120) conf=%.2f events=%u\n",
           r.final.bpm, r.final.confidence, r.n);
    assert(fabsf(r.final.bpm - 120.0f) <= 2.5f);
    assert(r.final.confidence >= 0.99f);
    /* Offbeats must not double the beat count (20 beats in 10 s). */
    assert(r.n <= 28u);
    PASS();
}

/* ── chunk invariance ────────────────────────────────────────────────── */

static void test_chunk_invariance(void) {
    fixture_t f = metro(174.0f);
    run_t small, big;
    run_fixture(&small, &f, NFRAMES, HOP);
    run_fixture(&big, &f, NFRAMES, 4096u);
    assert(small.n == big.n && small.n > 8u);
    for (uint32_t i = 0u; i < small.n; i++) {
        assert(small.frame[i] == big.frame[i]);
        assert(memcmp(&small.bpm[i], &big.bpm[i], sizeof(float)) == 0);
        assert(memcmp(&small.conf[i], &big.conf[i], sizeof(float)) == 0);
        assert(memcmp(&small.phase[i], &big.phase[i], sizeof(float)) == 0);
    }
    assert(memcmp(&small.final, &big.final, sizeof(noctilio_beat_t)) == 0);
    printf("  %u events byte-identical across 128- and 4096-frame pushes; final hash=%016llx\n",
           small.n, (unsigned long long)golden_hash(&small));
    PASS();
}

/* ── pinned golden ───────────────────────────────────────────────────── */

/* FNV-1a over (beat_frame, bpm bits) for each event plus the final bpm.
 * Pinned from a clean run; a change here must be justified by an
 * intentional algorithm change, not by a compiler or host difference. */
#define GOLDEN_120_HASH 0xdd11cd20ccbe794aULL

static void test_golden(void) {
    fixture_t f = metro(120.0f);
    run_t r;
    run_fixture(&r, &f, NFRAMES, HOP);
    uint64_t h = golden_hash(&r);
    printf("  golden 120bpm hash=%016llx (events=%u)\n",
           (unsigned long long)h, r.n);
    assert(h == GOLDEN_120_HASH);
    PASS();
}

int main(void) {
    printf("test_beat: causal multi-band flux + comb/PLL beat tracker\n");
    test_size_and_params();
    test_silence();
    test_120();
    test_140();
    test_122_4();
    test_117_6();
    test_142_8();
    test_137_2();
    test_step_drift();
    test_syncopated();
    test_chunk_invariance();
    test_golden();
    printf("test_beat: all checks passed\n");
    return 0;
}
