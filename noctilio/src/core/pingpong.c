/**
 * @file pingpong.c
 * @brief Host-driven ping-pong controller over the two-track mixer.
 *
 * Deliberately tiny and control-path only: no allocation, no callbacks, no
 * clock, no engine-state changes. All audio work stays in the existing
 * track/crossfade/mixer path; this file only observes the sticky event mask
 * and issues the same public calls a host would issue by hand. It is
 * therefore safe to compile into the wasm build (no file I/O, no threads).
 *
 * The controller keeps just enough state to be one-shot: which slot is the
 * source, the active config, and whether a fade is awaiting DONE. Events
 * are drained once per tick, so a second tick without a new render sees
 * nothing and cannot double-trigger a transition. For beat-aligned hand-offs
 * it only BORROWS two caller-owned beat instances; it never allocates one,
 * never pushes PCM into one and never advances the engine's clock.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include <math.h>

/* Controller state. Kept here, outside the engine singleton, so the public
 * API needs no new internal field. noctilio_shutdown() calls
 * noctilio_pingpong_stop() explicitly (engine.c), which is the shutdown
 * hook that prevents a stale current/pending-fade across a re-init. */
static bool s_active;
static uint8_t s_current;
static bool s_fade_pending;
static noctilio_pingpong_config_t s_cfg;

/* Alignment state. All-zero s_align means the original EOF-only behaviour.
 * s_beats are BORROWED caller-owned instances, never engine-owned storage:
 * no 8 KiB beat instance is added here (device RAM headroom is ~17 KiB).
 * s_align_fired latches one hand-off until the replacement source is back
 * outside the lookahead window, so repeated ticks cannot double-trigger. */
static noctilio_pingpong_alignment_t s_align;
static noctilio_beat_instance_t *s_beats[NOCTILIO_MAX_TRACKS];
static bool s_align_fired;
static bool s_reported_aligned;
static float s_reported_phase_delta;
static float s_reported_bpm_delta;

static void noc_alignment_reset(void) {
    s_align_fired = false;
    s_reported_aligned = false;
    s_reported_phase_delta = 0.0f;
    s_reported_bpm_delta = 0.0f;
}

static void noc_pingpong_reset(void) {
    s_active = false;
    s_current = 0u;
    s_fade_pending = false;
    noc_alignment_reset();
}

static uint64_t noc_window_frames(void) {
    return (uint64_t)s_align.sample_rate * (uint64_t)s_align.window_ms / 1000u;
}

noctilio_err_t noctilio_pingpong_set_alignment(
    const noctilio_pingpong_alignment_t *cfg) {
    if (!cfg || cfg->sample_rate == 0u || cfg->window_ms == 0u ||
        cfg->phase_tolerance < 0.0f || cfg->phase_tolerance > 0.5f ||
        cfg->min_confidence < 0.0f || cfg->min_confidence > 1.0f ||
        cfg->bpm_tolerance < 0.0f ||
        !isfinite(cfg->phase_tolerance) || !isfinite(cfg->min_confidence) ||
        !isfinite(cfg->bpm_tolerance))
        return NOCTILIO_ERR_PARAM;

    s_align = *cfg;
    noc_alignment_reset();
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_pingpong_set_beat(uint8_t track,
                                          noctilio_beat_instance_t *instance) {
    if (track >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    if (s_beats[track] != instance)
        noc_alignment_reset();
    s_beats[track] = instance;
    return NOCTILIO_OK;
}

void noctilio_pingpong_alignment_status(bool *aligned, float *phase_delta,
                                        float *bpm_delta) {
    if (aligned)
        *aligned = s_reported_aligned;
    if (phase_delta)
        *phase_delta = s_reported_phase_delta;
    if (bpm_delta)
        *bpm_delta = s_reported_bpm_delta;
}

static void noc_clear_alignment_status(void) {
    s_reported_aligned = false;
    s_reported_phase_delta = 0.0f;
    s_reported_bpm_delta = 0.0f;
}

/* Non-draining read of both trackers. True only when the current source is
 * inside the lookahead window and all four gates pass. The deltas are
 * published regardless of the window so a host can see why it did not
 * switch (e.g. a tempo mismatch while still far from EOF). */
static bool noc_alignment_ready(void) {
    noc_clear_alignment_status();
    if (!s_align.enabled || !s_beats[0u] || !s_beats[1u])
        return false;

    noctilio_beat_t a, b;
    noctilio_beat_state(s_beats[0u], &a);
    noctilio_beat_state(s_beats[1u], &b);

    float d = fabsf(a.phase - b.phase);
    d = fminf(d, 1.0f - d);           /* wrapped distance, 0..0.5 */
    s_reported_phase_delta = d;
    s_reported_bpm_delta = fabsf(a.bpm - b.bpm);

    if (a.confidence < s_align.min_confidence ||
        b.confidence < s_align.min_confidence ||
        !(a.bpm > 0.0f) || !(b.bpm > 0.0f) ||
        s_reported_bpm_delta > s_align.bpm_tolerance ||
        d > s_align.phase_tolerance)
        return false;

    uint32_t pos = noctilio_track_position_frames(s_current);
    uint32_t len = noctilio_track_length_frames(s_current);
    if (pos >= len)                   /* EOF already: too late to align */
        return false;
    uint64_t window = noc_window_frames();
    if (window == 0u || (uint64_t)(len - pos) > window)
        return false;

    s_reported_aligned = true;
    return true;
}

/* The one hand-off used by BOTH paths: rewind the destination, then cut or
 * crossfade exactly as the original EOF path did. */
static bool noc_handoff(void) {
    uint8_t other = (uint8_t)(s_current ^ 1u);
    (void)noctilio_track_stop(other);
    if (s_cfg.fade_ms == 0u) {
        /* "Off": direct switch, no crossfade at all. */
        if (noctilio_track_play(other) == NOCTILIO_OK) {
            s_current = other;
            return true;
        }
    } else {
        noctilio_err_t err = noctilio_crossfade_start(
            s_current, other, s_cfg.fade_ms, s_cfg.curve);
        if (err == NOCTILIO_OK) {
            /* The source stays `s_current` until DONE: the fade's
             * destination is audible but not yet promoted. */
            s_fade_pending = true;
            return true;
        } else if (noctilio_track_play(other) == NOCTILIO_OK) {
            /* A failed fade start must not strand the engine with a
             * stopped source and no pending DONE. */
            s_current = other;
            return true;
        }
    }
    return false;
}

/* Release the one-shot latch once the new source is safely outside the
 * lookahead window; a fade's DONE releases it directly in tick(). */
static void noc_release_alignment_latch(void) {
    if (!s_align_fired || s_fade_pending)
        return;
    uint32_t pos = noctilio_track_position_frames(s_current);
    uint32_t len = noctilio_track_length_frames(s_current);
    if (len > pos && (uint64_t)(len - pos) > noc_window_frames())
        s_align_fired = false;
}

noctilio_err_t noctilio_pingpong_start(const noctilio_pingpong_config_t *cfg) {
    if (!cfg)
        return NOCTILIO_ERR_PARAM;
    if (!noctilio_is_initialised())
        return NOCTILIO_ERR_STATE;
    if (cfg->start_track >= NOCTILIO_MAX_TRACKS ||
        cfg->fade_ms > NOCTILIO_PINGPONG_MAX_FADE_MS ||
        cfg->curve > NOCTILIO_CROSSFADE_EXPONENTIAL)
        return NOCTILIO_ERR_PARAM;

    /* A restart must not inherit an EOF from the previous run. */
    (void)noctilio_drain_events();

    /* Abort a fade left over from an earlier session before rewinding. */
    if (s_fade_pending) {
        noctilio_crossfade_abort();
    }
    noc_pingpong_reset();

    s_cfg = *cfg;
    noc_alignment_reset();
    (void)noctilio_track_stop(0u);
    (void)noctilio_track_stop(1u);
    noctilio_err_t err = noctilio_track_play(cfg->start_track);
    if (err != NOCTILIO_OK) {
        noc_pingpong_reset();
        return err;
    }

    s_active = true;
    s_current = cfg->start_track;
    return NOCTILIO_OK;
}

void noctilio_pingpong_stop(void) {
    if (s_fade_pending) {
        noctilio_crossfade_abort();
    }
    if (s_active && noctilio_is_initialised()) {
        (void)noctilio_track_stop(0u);
        (void)noctilio_track_stop(1u);
    }
    noc_pingpong_reset();
}

bool noctilio_pingpong_active(void) {
    return s_active && noctilio_is_initialised();
}

uint8_t noctilio_pingpong_current_track(void) {
    return s_current;
}

uint32_t noctilio_pingpong_tick(void) {
    if (!s_active || !noctilio_is_initialised()) {
        noc_pingpong_reset();
        return 0u;
    }

    /* The controller is the only event consumer while active. Bits that do
     * not apply to the current source (or to the current fade state) are
     * cleared here by design: no later tick can re-act on a stale bit. */
    uint32_t mask = noctilio_drain_events();
    uint32_t transitions = 0u;
    uint8_t other = (uint8_t)(s_current ^ 1u);

    /* DONE belongs to the fade started by an earlier tick: promote its
     * destination, which has been PLAYING for the duration of the fade. */
    if ((mask & (uint32_t)NOCTILIO_EVENT_CROSSFADE_DONE) && s_fade_pending) {
        s_current = other;
        s_fade_pending = false;
        s_align_fired = false;
        noc_clear_alignment_status();
        transitions++;
        other = (uint8_t)(s_current ^ 1u);
    }

    /* Rewind the destination before either kind of switch so every replay
     * starts at frame 0 (path-loaded, seekable WAV only). The same hand-off
     * serves aligned and EOF transitions; the later source EOF during an
     * aligned fade is kept out by s_fade_pending. */
    if (!s_fade_pending) {
        if (!s_align_fired && noc_alignment_ready()) {
            if (noc_handoff()) {
                s_align_fired = true;
                /* Keep the winning evaluation visible to the host until the
                 * next tick; the fade-pending branch then clears it. */
                transitions++;
            }
        }

        /* EOF remains the fallback: it acts only when alignment did not.
         * An EOF raised during a fade is deliberately ignored: DONE owns
         * that transition. */
        if (transitions == 0u) {
            uint32_t eof = (s_current == 0u)
                ? (uint32_t)NOCTILIO_EVENT_TRACK0_EOF
                : (uint32_t)NOCTILIO_EVENT_TRACK1_EOF;
            if (mask & eof) {
                if (noc_handoff()) {
                    s_align_fired = true;
                    transitions++;
                }
            }
        }
    } else {
        noc_clear_alignment_status();
    }

    noc_release_alignment_latch();
    return transitions;
}
