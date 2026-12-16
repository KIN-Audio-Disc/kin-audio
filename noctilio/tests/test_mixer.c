/**
 * @file test_mixer.c
 * @brief Tests for Noctilio mixer lifecycle.
 */

#include "noctilio/noctilio.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

static void test_init_shutdown(void) {
    noctilio_config_t cfg = {
        .sample_rate = 48000,
        .buffer_frames = 128,
        .max_tracks = 2,
    };

    assert(!noctilio_is_initialised());

    noctilio_err_t err = noctilio_init(&cfg);
    assert(err == NOCTILIO_OK);
    assert(noctilio_is_initialised());

    noctilio_shutdown();
    assert(!noctilio_is_initialised());
    PASS();
}

static void test_init_defaults(void) {
    noctilio_config_t cfg = {
        .sample_rate = 48000,
        .buffer_frames = 128,
    };

    noctilio_init(&cfg);

    noctilio_bus_t bus;
    noctilio_bus_get(&bus);

    assert(bus.gain_dB == 0.0f);
    assert(bus.balance == 0.0f);
    assert(bus.speed == 1.0f);
    assert(bus.pitch_semitones == 0.0f);
    assert(bus.speed_pitch_linked == true);

    noctilio_shutdown();
    PASS();
}

static void test_track_params(void) {
    noctilio_config_t cfg = { .sample_rate = 48000, .buffer_frames = 128 };
    noctilio_init(&cfg);

    /* Volume clamping */
    noctilio_track_set_volume(0, -70.0f);
    noctilio_track_t state;
    noctilio_track_get_state(0, &state);
    assert(state.volume_dB == -60.0f); /* clamped */

    noctilio_track_set_volume(0, 10.0f);
    noctilio_track_get_state(0, &state);
    assert(state.volume_dB == 6.0f); /* clamped */

    /* Balance clamping */
    noctilio_track_set_balance(0, -2.0f);
    noctilio_track_get_state(0, &state);
    assert(state.balance == -1.0f);

    noctilio_track_set_rate(0, 10.0f);
    noctilio_track_get_state(0, &state);
    assert(state.rate == 4.0f);

    noctilio_shutdown();
    PASS();
}

static void test_invalid_params(void) {
    noctilio_config_t cfg = { .sample_rate = 48000, .buffer_frames = 128 };
    noctilio_init(&cfg);

    assert(noctilio_track_set_volume(5, 0.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_track_set_balance(5, 0.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_track_set_rate(5, 1.0f) == NOCTILIO_ERR_PARAM);

    noctilio_shutdown();
    PASS();
}

/* ── I9: lifecycle error taxonomy ─────────────────────────────────────
 * Pins the mapping: bad ids stay ERR_PARAM; engine-not-initialised and
 * wrong-state calls return ERR_STATE; slots with no loaded source return
 * ERR_NOT_FOUND. */

static void test_lifecycle_errors(void) {
    noctilio_shutdown(); /* guarantee not initialised */
    assert(!noctilio_is_initialised());

    /* Engine not initialised -> STATE (was PARAM). */
    assert(noctilio_track_load(0, "/tmp/noctilio_does_not_exist.wav") ==
           NOCTILIO_ERR_STATE);
    assert(noctilio_track_play(0) == NOCTILIO_ERR_STATE);
    assert(noctilio_track_pause(0) == NOCTILIO_ERR_STATE);
    assert(noctilio_track_resume(0) == NOCTILIO_ERR_STATE);
    assert(noctilio_track_seek_ms(0, 0) == NOCTILIO_ERR_STATE);

    noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);

    /* Slots with no loaded source -> NOT_FOUND (was PARAM, except pause
     * which wrongly returned OK). */
    assert(noctilio_track_play(0) == NOCTILIO_ERR_NOT_FOUND);
    assert(noctilio_track_pause(0) == NOCTILIO_ERR_NOT_FOUND);
    assert(noctilio_track_seek_ms(0, 0) == NOCTILIO_ERR_NOT_FOUND);

    /* Resume on a track that is not paused -> STATE (was OK). */
    assert(noctilio_track_resume(0) == NOCTILIO_ERR_STATE);
    assert(noctilio_track_resume(5) == NOCTILIO_ERR_PARAM); /* bad id */

    /* Genuine bad arguments keep PARAM. */
    assert(noctilio_track_play(5) == NOCTILIO_ERR_PARAM);
    assert(noctilio_track_pause(5) == NOCTILIO_ERR_PARAM);
    assert(noctilio_track_seek_ms(5, 0) == NOCTILIO_ERR_PARAM);
    assert(noctilio_track_load(5, "/tmp/x.wav") == NOCTILIO_ERR_PARAM);

    noctilio_shutdown();
    PASS();
}

/* ── I6: track state is a copyable value ───────────────────────────────
 * The open codec handle no longer lives in the public struct, so a
 * returned snapshot can be copied and two reads return equal values. */

static void test_track_state_is_value(void) {
    noctilio_config_t cfg = {.sample_rate = 48000, .buffer_frames = 128};
    assert(noctilio_init(&cfg) == NOCTILIO_OK);

    noctilio_track_set_volume(0, -3.0f);
    noctilio_track_set_balance(0, 0.5f);

    noctilio_track_t a, b;
    assert(noctilio_track_get_state(0, &a) == NOCTILIO_OK);
    assert(noctilio_track_get_state(0, &b) == NOCTILIO_OK);

    /* Two reads return equal values, field by field. */
    assert(a.state == b.state);
    assert(a.codec == b.codec);
    assert(a.sample_rate == b.sample_rate);
    assert(a.channels == b.channels);
    assert(a.length_frames == b.length_frames);
    assert(a.position_frames == b.position_frames);
    assert(a.volume_dB == b.volume_dB);
    assert(a.balance == b.balance);
    assert(a.rate == b.rate);
    assert(a.pitch_semitones == b.pitch_semitones);

    /* A returned snapshot survives as an independent copy. */
    noctilio_track_t copy = a;
    assert(copy.volume_dB == -3.0f);
    assert(copy.balance == 0.5f);
    noctilio_track_set_volume(0, 0.0f);
    assert(copy.volume_dB == -3.0f); /* copy unaffected by later writes */

    noctilio_shutdown();
    PASS();
}

int main(void) {
    printf("test_mixer:\n");
    test_init_shutdown();
    test_init_defaults();
    test_track_params();
    test_invalid_params();
    test_lifecycle_errors();
    test_track_state_is_value();
    printf("  All passed.\n");
    return 0;
}
