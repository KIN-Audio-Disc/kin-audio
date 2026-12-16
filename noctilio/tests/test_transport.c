/**
 * @file test_transport.c
 * @brief Albatross golden transitions (docs/ALBATROSS.md).
 *
 * This is not a table paraphrase checked by a grep. Every legal edge and its
 * named no-ops execute against the shipped public header. The vectors mirror
 * KIN-CONNECT/docs/PLAYBACK.md; if one side changes, this binary is where the
 * mismatch must become visible.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio_transport.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define PASS() printf("  PASS: %s\n", __func__)

static noctilio_track_key_t key(void) {
    noctilio_track_key_t k = {42u, 3u};
    return k;
}

static noctilio_transport_state_t at(uint8_t status, int64_t position,
                                     int64_t duration) {
    noctilio_transport_state_t s = noctilio_transport_init();
    s.status = status;
    s.has_track = 1u;
    s.track = key();
    s.position_ms = position;
    s.duration_ms = duration;
    return s;
}

static void same(noctilio_transport_state_t a, noctilio_transport_state_t b) {
    assert(a.status == b.status);
    assert(a.has_track == b.has_track);
    assert(a.error == b.error);
    assert(a.track.release_id == b.track.release_id);
    assert(a.track.track_no == b.track.track_no);
    assert(a.position_ms == b.position_ms);
    assert(a.duration_ms == b.duration_ms);
}

static void test_init(void) {
    const noctilio_transport_state_t s = noctilio_transport_init();
    assert(s.status == NOCTILIO_TRANSPORT_IDLE);
    assert(s.has_track == 0u);
    assert(s.error == 0u);
    assert(s.position_ms == 0);
    assert(s.duration_ms == NOCTILIO_TRANSPORT_UNKNOWN_MS);
    assert(!noctilio_transport_is_playing(&s));
    assert(!noctilio_transport_has_track(&s));
    PASS();
}

static void test_loading(void) {
    const noctilio_transport_state_t s =
        noctilio_transport_load(noctilio_transport_init(), key(), 100);
    const noctilio_transport_state_t p = noctilio_transport_play(s);
    assert(p.status == NOCTILIO_TRANSPORT_PLAYING);
    assert(p.position_ms == 0);
    same(s, noctilio_transport_pause(s));
    same(s, noctilio_transport_tick(s, 10));

    const noctilio_transport_state_t seek = noctilio_transport_seek(s, 20);
    assert(seek.status == NOCTILIO_TRANSPORT_PAUSED);
    assert(seek.position_ms == 20);

    const noctilio_transport_state_t end = noctilio_transport_seek(s, 100);
    assert(end.status == NOCTILIO_TRANSPORT_ENDED);
    assert(end.position_ms == 100);

    const noctilio_transport_state_t stopped = noctilio_transport_stop(s);
    assert(stopped.status == NOCTILIO_TRANSPORT_IDLE);
    assert(!noctilio_transport_has_track(&stopped));
    PASS();
}

static void test_playing(void) {
    const noctilio_transport_state_t s =
        at(NOCTILIO_TRANSPORT_PLAYING, 20, 100);
    same(s, noctilio_transport_play(s));
    assert(noctilio_transport_pause(s).status == NOCTILIO_TRANSPORT_PAUSED);
    assert(noctilio_transport_stop(s).status == NOCTILIO_TRANSPORT_IDLE);

    const noctilio_transport_state_t ticked = noctilio_transport_tick(s, 10);
    assert(ticked.status == NOCTILIO_TRANSPORT_PLAYING);
    assert(ticked.position_ms == 30);

    const noctilio_transport_state_t ended = noctilio_transport_tick(s, 80);
    assert(ended.status == NOCTILIO_TRANSPORT_ENDED);
    assert(ended.position_ms == 100);

    const noctilio_transport_state_t seeked = noctilio_transport_seek(s, 50);
    assert(seeked.status == NOCTILIO_TRANSPORT_PLAYING);
    assert(seeked.position_ms == 50);
    assert(noctilio_transport_seek(s, 100).status == NOCTILIO_TRANSPORT_ENDED);
    PASS();
}

static void test_paused(void) {
    const noctilio_transport_state_t s = at(NOCTILIO_TRANSPORT_PAUSED, 20, 100);
    assert(noctilio_transport_play(s).status == NOCTILIO_TRANSPORT_PLAYING);
    same(s, noctilio_transport_pause(s));
    assert(noctilio_transport_stop(s).status == NOCTILIO_TRANSPORT_IDLE);
    same(s, noctilio_transport_tick(s, 10));
    assert(noctilio_transport_seek(s, 50).status == NOCTILIO_TRANSPORT_PAUSED);
    PASS();
}

static void test_ended(void) {
    const noctilio_transport_state_t s = at(NOCTILIO_TRANSPORT_ENDED, 100, 100);
    const noctilio_transport_state_t replay = noctilio_transport_play(s);
    assert(replay.status == NOCTILIO_TRANSPORT_PLAYING);
    assert(replay.position_ms == 0);
    same(s, noctilio_transport_pause(s));
    assert(noctilio_transport_stop(s).status == NOCTILIO_TRANSPORT_IDLE);
    same(s, noctilio_transport_tick(s, 10));
    assert(noctilio_transport_seek(s, 40).status == NOCTILIO_TRANSPORT_PAUSED);
    assert(noctilio_transport_seek(s, 100).status == NOCTILIO_TRANSPORT_ENDED);
    PASS();
}

static void test_unavailable(void) {
    const noctilio_transport_state_t s = at(NOCTILIO_TRANSPORT_UNAVAILABLE, 0, -1);
    same(s, noctilio_transport_play(s));
    same(s, noctilio_transport_pause(s));
    same(s, noctilio_transport_tick(s, 10));
    same(s, noctilio_transport_seek(s, 10));
    assert(noctilio_transport_stop(s).status == NOCTILIO_TRANSPORT_IDLE);

    const noctilio_transport_state_t bad =
        noctilio_transport_unavailable(noctilio_transport_init(), 7u);
    assert(bad.status == NOCTILIO_TRANSPORT_UNAVAILABLE);
    assert(bad.error == 7u);
    PASS();
}

static void test_idle_is_total(void) {
    const noctilio_transport_state_t s = noctilio_transport_init();
    same(s, noctilio_transport_play(s));
    same(s, noctilio_transport_pause(s));
    same(s, noctilio_transport_stop(s));
    same(s, noctilio_transport_tick(s, 10));
    same(s, noctilio_transport_seek(s, 10));
    PASS();
}

static void test_duration_report(void) {
    const noctilio_transport_state_t ended = at(NOCTILIO_TRANSPORT_ENDED, 100, 100);
    const noctilio_transport_state_t longer =
        noctilio_transport_report_duration(ended, 200);
    assert(longer.status == NOCTILIO_TRANSPORT_PAUSED);
    assert(longer.position_ms == 100);

    const noctilio_transport_state_t playing = at(NOCTILIO_TRANSPORT_PLAYING, 50, 100);
    const noctilio_transport_state_t shorter =
        noctilio_transport_report_duration(playing, 40);
    assert(shorter.status == NOCTILIO_TRANSPORT_ENDED);
    assert(shorter.position_ms == 40);

    const noctilio_transport_state_t unknown =
        noctilio_transport_report_duration(playing, NOCTILIO_TRANSPORT_UNKNOWN_MS);
    assert(unknown.duration_ms == NOCTILIO_TRANSPORT_UNKNOWN_MS);
    PASS();
}

static void test_pure_and_unknown(void) {
    const noctilio_transport_state_t s =
        noctilio_transport_load(noctilio_transport_init(), key(), -2);
    assert(s.duration_ms == NOCTILIO_TRANSPORT_UNKNOWN_MS);
    assert(s.status == NOCTILIO_TRANSPORT_LOADING);
    assert(s.track.release_id == 42u);
    assert(s.track.track_no == 3u);

    const noctilio_transport_state_t next = noctilio_transport_play(s);
    assert(next.status == NOCTILIO_TRANSPORT_PLAYING);
    assert(s.status == NOCTILIO_TRANSPORT_LOADING);
    assert(noctilio_transport_tick(next, 1000).duration_ms ==
           NOCTILIO_TRANSPORT_UNKNOWN_MS);
    PASS();
}

int main(void) {
    test_init();
    test_loading();
    test_playing();
    test_paused();
    test_ended();
    test_unavailable();
    test_idle_is_total();
    test_duration_report();
    test_pure_and_unknown();
    printf("test_transport: all golden vectors passed\n");
    return 0;
}
