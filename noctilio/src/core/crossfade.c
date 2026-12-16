/**
 * @file crossfade.c
 * @brief Noctilio crossfade engine — curve, start/progress/abort, advance.
 *
 * Owns the crossfade gain curve and the advance step, including the
 * completion rule (on completion the from-track is demoted to STOPPED)
 * that formerly lived inline in the render loop. Split verbatim out of
 * mixer.c (Phase 4a internal restructure — no behaviour change).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"

/* ── Gain curve (shared with the render loop) ─────────────────────────── */

float noc_xfade_gain(uint8_t side, float progress, noctilio_crossfade_curve_t curve) {
    float t = progress;

    switch (curve) {
    case NOCTILIO_CROSSFADE_LINEAR:
        /* From track fades out: 1 - t. To track fades in: t. */
        return (side == 0) ? (1.0f - t) : t;

    case NOCTILIO_CROSSFADE_EQUAL_POWER:
        /* sqrt-based: constant power across the transition */
        return (side == 0) ? __builtin_sqrtf(1.0f - t) : __builtin_sqrtf(t);

    case NOCTILIO_CROSSFADE_EXPONENTIAL:
        /* Exponential curves — more of the incoming track */
        return (side == 0) ? __builtin_powf(1.0f - t, 2.0f) : __builtin_powf(t, 0.5f);

    default:
        return (side == 0) ? (1.0f - t) : t;
    }
}

/* ── Crossfade ────────────────────────────────────────────────────────── */

noctilio_err_t noctilio_crossfade_start(uint8_t from_track, uint8_t to_track, uint32_t duration_ms,
                                        noctilio_crossfade_curve_t curve) {
    if (from_track >= NOCTILIO_MAX_TRACKS || to_track >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    if (from_track == to_track)
        return NOCTILIO_ERR_PARAM;

    uint32_t total_frames = (uint32_t)((uint64_t)g_noc.config.sample_rate * duration_ms / 1000u);

    g_noc.xfade.active = true;
    g_noc.xfade.from_track = from_track;
    g_noc.xfade.to_track = to_track;
    g_noc.xfade.total_frames = total_frames;
    g_noc.xfade.position_frames = 0;
    g_noc.xfade.curve = curve;

    g_noc.tracks[from_track].state = NOCTILIO_TRACK_CROSSFADING;
    g_noc.tracks[to_track].state = NOCTILIO_TRACK_PLAYING;

    return NOCTILIO_OK;
}

float noctilio_crossfade_progress(void) {
    if (!g_noc.xfade.active)
        return 1.0f;
    if (g_noc.xfade.total_frames == 0)
        return 1.0f;
    return (float)g_noc.xfade.position_frames / (float)g_noc.xfade.total_frames;
}

void noctilio_crossfade_abort(void) {
    if (!g_noc.xfade.active)
        return;
    g_noc.tracks[g_noc.xfade.from_track].state = NOCTILIO_TRACK_STOPPED;
    g_noc.tracks[g_noc.xfade.to_track].state = NOCTILIO_TRACK_PLAYING;
    g_noc.xfade.active = false;
}

/* ── Advance (called per chunk from the render loop) ──────────────────── */

void noc_xfade_advance(uint32_t frames) {
    if (!g_noc.xfade.active)
        return;
    g_noc.xfade.position_frames += frames;
    if (g_noc.xfade.total_frames == 0 ||
        g_noc.xfade.position_frames >= g_noc.xfade.total_frames) {
        g_noc.tracks[g_noc.xfade.from_track].state = NOCTILIO_TRACK_STOPPED;
        g_noc.tracks[g_noc.xfade.to_track].state = NOCTILIO_TRACK_PLAYING;
        g_noc.xfade.active = false;
        /* The early return above guarantees a fade actually started: an
         * idle engine (progress() reads 1.0) and an aborted fade never get
         * here. Setting active=false also makes this a one-shot — the
         * mixer only calls advance while a fade is active. */
        noc_event_set(NOCTILIO_EVENT_CROSSFADE_DONE);
    }
}
