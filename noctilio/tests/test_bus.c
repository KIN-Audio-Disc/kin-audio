/**
 * @file test_bus.c
 * @brief Tests for the Noctilio master bus: API state, then audio.
 *
 * Consolidates the former test_bus.c (API-state setup) and
 * test_bus_audio.c (audio-level regression: limiter init/reconfigure,
 * exponential release, EQ shaping at 48 kHz and 192 kHz) with zero
 * assertions lost. State checks come first, audio checks second.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

#define PASS() printf("  PASS: %s\n", __func__)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ── Part 1: API state ────────────────────────────────────────────────── */

static void test_bus_set_get(void) {
    noctilio_bus_t bus;
    noctilio_bus_get(&bus);

    bus.gain_dB = -6.0f;
    bus.balance = -0.5f;
    bus.speed = 2.0f;
    noctilio_bus_set(&bus);

    noctilio_bus_t out;
    noctilio_bus_get(&out);
    assert(out.gain_dB == -6.0f);
    assert(out.balance == -0.5f);
    assert(out.speed == 2.0f);
    PASS();
}

static void test_bus_volume(void) {
    noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    noctilio_bus_set_volume(-6.0f);
    noctilio_bus_t bus;
    noctilio_bus_get(&bus);
    /* User-facing gain is dB: the set value round-trips exactly, so a
     * get -> read -> set_volume cycle preserves the value instead of
     * halving the bus (the old linear round-trip defect). */
    assert(bus.gain_dB == -6.0f);

    /* And the dB value drives the audio path: -6 dB ≈ 0.501 linear.
     * 0.5 DC sits below the -0.3 dB limiter threshold, so the limiter
     * passes it through and the output is pure master gain. */
    noctilio_stereo_f32_t buf[4] = {{0.5f, 0.5f}, {0.5f, 0.5f},
                                    {0.5f, 0.5f}, {0.5f, 0.5f}};
    noctilio_bus_set_balance(-1.0f); /* hard-left: read gain off .left */
    noctilio_bus_process(buf, 4);
    assert(buf[0].left > 0.24f);
    assert(buf[0].left < 0.26f);
    noctilio_shutdown();
    PASS();
}

static void test_bus_speed_pitch_linked(void) {
    noctilio_bus_set_speed_pitch_linked(true);

    noctilio_bus_set_speed(2.0f);
    noctilio_bus_t bus;
    noctilio_bus_get(&bus);
    /* 2x speed = +12 semitones */
    assert(bus.pitch_semitones > 11.9f);
    assert(bus.pitch_semitones < 12.1f);

    noctilio_bus_set_pitch(0.0f);
    noctilio_bus_get(&bus);
    /* 0 semitones = 1.0x speed */
    assert(bus.speed > 0.99f);
    assert(bus.speed < 1.01f);

    PASS();
}

static void test_bus_speed_pitch_independent(void) {
    noctilio_bus_set_speed_pitch_linked(false);

    noctilio_bus_set_speed(2.0f);
    noctilio_bus_t bus;
    noctilio_bus_get(&bus);
    /* Speed changed but pitch should stay at 0 */
    assert(bus.speed > 1.99f);
    assert(bus.pitch_semitones == 0.0f);

    PASS();
}

static void test_eq_preset(void) {
    noctilio_bus_eq_set_preset(0); /* FLAT */
    noctilio_bus_t bus;
    noctilio_bus_get(&bus);

    for (int i = 0; i < NOCTILIO_MAX_EQ_BANDS; i++) {
        assert(bus.eq[i].active == false);
    }

    noctilio_bus_eq_set_preset(1); /* WARM */
    noctilio_bus_get(&bus);
    assert(bus.eq[0].active == true); /* bass band active */
    assert(bus.eq[0].gain_dB > 0.0f); /* bass boosted */
    PASS();
}

/* ── Part 2: audio ──────────────────────────────────────────────────────
 * Unlike the state checks above, these drive actual samples through
 * noctilio_bus_process() and assert on the audio that comes out:
 *   - A2: the limiter must be initialised at engine init (0.5 in must not
 *         come out as 0.0), and limiter_set() must reconfigure on the fly.
 *   - A3: the EQ bands must actually change the spectrum (boost/cut), at
 *         both 48 kHz and 192 kHz (no hardcoded 48 kHz design rate).
 *   - A7: the limiter release must be an exponential one-pole toward 1.0,
 *         not a linear ramp. */

/* Master pan set hard-left so the left channel passes at unity and the
 * equal-power pan interior (which scales both channels by 0.7071 at centre)
 * does not obscure the numbers. Output = bus output on .left, 0 on .right. */
static void setup_bus_balance_left(void) {
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
}

static double rms_tail(const noctilio_stereo_f32_t *buf, uint32_t start, uint32_t end) {
    double acc = 0.0;
    for (uint32_t i = start; i < end; i++) {
        acc += (double)buf[i].left * (double)buf[i].left;
        acc += (double)buf[i].right * (double)buf[i].right;
    }
    uint32_t n = (end - start) * 2;
    return sqrt(acc / (double)n);
}

/* ── A2: limiter must never silence the signal by default ─────────────── */

static void test_limiter_not_silent_after_init(void) {
    noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    setup_bus_balance_left();

    /* A2 reproducer: 0.5 amplitude sine — used to come out as 0.0 because
     * the limiter threshold was never initialised (threshold 0 -> gain 0). */
    noctilio_stereo_f32_t buf[256];
    for (int i = 0; i < 256; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = 0.5f * sinf(2.0f * (float)M_PI * 440.0f * t);
        buf[i].right = buf[i].left;
    }

    noctilio_bus_process(buf, 256);

    float peak = 0.0f;
    for (int i = 0; i < 256; i++) {
        float a = buf[i].left < 0.0f ? -buf[i].left : buf[i].left;
        if (a > peak)
            peak = a;
    }
    /* Below the -0.3 dB threshold the limiter must pass the signal through
     * untouched (peak would be 0.0 with the A2 bug). */
    assert(peak > 0.40f);
    assert(peak < 0.55f);

    /* A loud sine must be clamped (but NOT silenced): threshold -0.3 dB =
     * 0.966 -> peak ≈ 0.966 on the left channel (pan hard left). */
    for (int i = 0; i < 256; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = sinf(2.0f * (float)M_PI * 440.0f * t);
        buf[i].right = buf[i].left;
    }
    noctilio_bus_process(buf, 256);
    peak = 0.0f;
    for (int i = 0; i < 256; i++) {
        float a = buf[i].left < 0.0f ? -buf[i].left : buf[i].left;
        if (a > peak)
            peak = a;
    }
    assert(peak > 0.90f && peak < 0.98f); /* ≈ sin peak 1.0 * 0.966 */

    noctilio_shutdown();
    PASS();
}

/* ── A2: limiter_set() must reconfigure threshold on the fly ───────────── */

static void test_limiter_set_reconfigures(void) {
    noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    setup_bus_balance_left();

    assert(noctilio_bus_limiter_set(-6.0f, 0.1f) == NOCTILIO_OK);
    /* -6 dB threshold = 0.5012 linear */

    noctilio_stereo_f32_t buf[64];
    for (int i = 0; i < 64; i++) {
        buf[i].left = 0.6f; /* DC above the new threshold */
        buf[i].right = 0.6f;
    }
    noctilio_bus_process(buf, 64);

    for (int i = 0; i < 64; i++) {
        /* Clamped to the -6 dB threshold, not silent, not passthrough. */
        assert(fabsf(buf[i].left - 0.5012f) < 0.02f);
    }

    noctilio_shutdown();
    PASS();
}

/* ── A7: exponential one-pole release, not a linear ramp ──────────────── */

static void test_limiter_exponential_release(void) {
    noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    setup_bus_balance_left();

    enum { LOUD = 256, QUIET = 256 };
    noctilio_stereo_f32_t buf[LOUD + QUIET];
    for (int i = 0; i < LOUD; i++) { /* DC 1.0 -> limiter engages */
        buf[i].left = 1.0f;
        buf[i].right = 1.0f;
    }
    for (int i = 0; i < QUIET; i++) { /* DC 0.5 -> release phase */
        buf[LOUD + i].left = 0.5f;
        buf[LOUD + i].right = 0.5f;
    }

    noctilio_bus_process(buf, LOUD + QUIET);

    /* Engaged phase: envelope ≈ threshold(-0.3 dB) = 0.9660 (attack is
     * instant on every sample above threshold). */
    assert(fabsf(buf[128].left - 0.9660f) < 0.02f);

    /* Release phase: one-pole exponential toward 1.0.
     * c = 1 - exp(-1/(48000*0.1));  e_j = 1 - 0.034*(1-c)^(j+1). */
    float c = 1.0f - expf(-1.0f / (48000.0f * 0.1f));
    for (int j = 0; j < QUIET; j++) {
        float expected = 0.5f * (1.0f - 0.034f * powf(1.0f - c, (float)(j + 1)));
        assert(fabsf(buf[LOUD + j].left - expected) < 0.005f);
    }

    /* Discriminator at the end of the window: exponential ≈ 0.4839, the old
     * linear ramp would have reached 1.0 and output 0.5. */
    assert(buf[LOUD + QUIET - 1].left < 0.495f);
    assert(buf[LOUD + QUIET - 1].left > 0.475f);

    noctilio_shutdown();
    PASS();
}

/* ── A3: EQ must actually shape the audio ─────────────────────────────── */

static void test_eq_flat_passthrough(void) {
    noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    setup_bus_balance_left();

    noctilio_stereo_f32_t buf[1024];
    for (int i = 0; i < 1024; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = 0.5f * sinf(2.0f * (float)M_PI * 1000.0f * t);
        buf[i].right = buf[i].left;
    }
    noctilio_bus_process(buf, 1024);

    /* With no EQ bands active the cascade must pass audio through uncolored.
     * sin amp 0.5 -> RMS 0.3536 on L; pan hard-left zeroes R; measured over
     * L+R that is 0.25. */
    double rms = rms_tail(buf, 768, 1024);
    assert(rms > 0.23 && rms < 0.27);

    noctilio_shutdown();
    PASS();
}

static void test_eq_boost_and_cut_audio(void) {
    noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    setup_bus_balance_left();

    noctilio_stereo_f32_t buf[1024];
    for (int i = 0; i < 1024; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = 0.1f * sinf(2.0f * (float)M_PI * 1000.0f * t);
        buf[i].right = buf[i].left;
    }

    /* Baseline (flat) — same 0.1 amplitude as the boosted/cut runs so the
     * ratio is pure EQ gain (and stays below the limiter threshold). */
    noctilio_bus_process(buf, 1024);
    double rms_flat = rms_tail(buf, 768, 1024);

    /* +12 dB peaking band at 1 kHz must BOOST the 1 kHz sine ≈ 4x. */
    assert(noctilio_bus_eq_set_band(2, 1000.0f, 12.0f, 1.0f) == NOCTILIO_OK);
    for (int i = 0; i < 1024; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = 0.1f * sinf(2.0f * (float)M_PI * 1000.0f * t);
        buf[i].right = buf[i].left;
    }
    noctilio_bus_process(buf, 1024);
    double rms_boost = rms_tail(buf, 768, 1024);
    double ratio_boost = rms_boost / rms_flat;
    assert(ratio_boost > 3.0);
    assert(ratio_boost < 4.7);

    /* Changing the band to -12 dB must re-design and CUT instead. */
    assert(noctilio_bus_eq_set_band(2, 1000.0f, -12.0f, 1.0f) == NOCTILIO_OK);
    for (int i = 0; i < 1024; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = 0.1f * sinf(2.0f * (float)M_PI * 1000.0f * t);
        buf[i].right = buf[i].left;
    }
    noctilio_bus_process(buf, 1024);
    double rms_cut = rms_tail(buf, 768, 1024);
    double ratio_cut = rms_cut / rms_flat;
    assert(ratio_cut > 0.10);
    assert(ratio_cut < 0.42);

    noctilio_shutdown();
    PASS();
}

static void test_eq_designs_against_192k(void) {
    /* A 40 kHz band is above 0.499*48 kHz but valid at 192 kHz. A design
     * hardcoded to 48 kHz would clamp the band away from 40 kHz and fail to
     * boost a 40 kHz tone — the fix designs against the configured rate. */
    noctilio_config_t cfg = {.sample_rate = 192000, .buffer_frames = 512};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    setup_bus_balance_left();

    /* 40 kHz tone, low amplitude so the +12 dB boost (peak 0.4) stays under
     * the limiter threshold and the EQ response is measured cleanly. */
    noctilio_stereo_f32_t buf[2048];
    for (int i = 0; i < 2048; i++) {
        float t = (float)i / 192000.0f;
        buf[i].left = 0.1f * sinf(2.0f * (float)M_PI * 40000.0f * t);
        buf[i].right = buf[i].left;
    }

    noctilio_bus_process(buf, 2048);
    double rms_flat = rms_tail(buf, 1536, 2048);

    assert(noctilio_bus_eq_set_band(2, 40000.0f, 12.0f, 1.0f) == NOCTILIO_OK);
    for (int i = 0; i < 2048; i++) {
        float t = (float)i / 192000.0f;
        buf[i].left = 0.1f * sinf(2.0f * (float)M_PI * 40000.0f * t);
        buf[i].right = buf[i].left;
    }
    noctilio_bus_process(buf, 2048);
    double rms_boost = rms_tail(buf, 1536, 2048);
    double ratio = rms_boost / rms_flat;
    assert(ratio > 2.5);
    assert(ratio < 4.8);

    noctilio_shutdown();
    PASS();
}

int main(void) {
    printf("test_bus:\n");
    test_bus_set_get();
    test_bus_volume();
    test_bus_speed_pitch_linked();
    test_bus_speed_pitch_independent();
    test_eq_preset();
    test_limiter_not_silent_after_init();
    test_limiter_set_reconfigures();
    test_limiter_exponential_release();
    test_eq_flat_passthrough();
    test_eq_boost_and_cut_audio();
    test_eq_designs_against_192k();
    printf("  All passed.\n");
    return 0;
}
