/**
 * @file noctilio_pingpong.h
 * @brief Host-driven ping-pong controller for two loaded tracks.
 *
 * Alternates track 0 and track 1 when the current source reaches EOF. Each
 * transition rewinds the destination (noctilio_track_stop) and either
 * switches to it directly (fade_ms == 0, "off") or starts a crossfade over
 * fade_ms milliseconds. The host drives it: call noctilio_pingpong_tick()
 * once after each noctilio_process(). No pins, no cascade, no scheduler.
 *
 * Path-loaded WAV tracks are the supported looping case: the byte-source
 * decoder is forward-only (noctilio_decode_seek returns NOT_IMPLEMENTED),
 * so a source-backed track cannot be rewound by this controller.
 * Optional beat-phase-aligned hand-offs are available through
 * noctilio_pingpong_set_alignment()/set_beat(); see docs/PINGPONG.md.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 *
 * Include via the umbrella: #include "noctilio/noctilio.h"
 */

#ifndef NOCTILIO_PINGPONG_H
#define NOCTILIO_PINGPONG_H

#include "noctilio/noctilio_types.h"
#include "noctilio/noctilio_beat.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Upper bound for the crossfade duration: 10,000 ms (10 s). */
#define NOCTILIO_PINGPONG_MAX_FADE_MS 10000u

/**
 * Ping-pong setup. `fade_ms == 0` means OFF: a direct switch with no fade.
 * `fade_ms` is clamped by refusal, not by the controller: values above
 * NOCTILIO_PINGPONG_MAX_FADE_MS are rejected with NOCTILIO_ERR_PARAM.
 */
typedef struct {
    uint8_t  start_track;                  /**< 0 or 1; plays first */
    uint32_t fade_ms;                      /**< 0..10000; 0 = no crossfade */
    noctilio_crossfade_curve_t curve;      /**< LINEAR/EQUAL_POWER/EXPONENTIAL */
} noctilio_pingpong_config_t;

/**
 * Beat-phase-aligned transition settings. All-zero (the default) disables
 * alignment: the controller keeps its original immediate hand-off at the
 * current source's EOF.
 *
 * `sample_rate` converts `window_ms` into source frames; it must be the
 * rate of the loaded tracks (and of the beat instances). `window_ms` is how
 * long before EOF an aligned hand-off may start: with L = length_frames and
 * P = position_frames of the current track, alignment is considered only
 * while 0 < L - P <= sample_rate * window_ms / 1000. It must finish before
 * EOF; if it never does, EOF still switches.
 *
 * `phase_tolerance` is the largest accepted WRAPPED difference between the
 * two beat phases, |phaseA - phaseB| folded into 0..0.5 (0 = exactly in
 * phase, 0.5 = half a beat apart). `min_confidence` (0..1) and
 * `bpm_tolerance` (>= 0, BPM) are additional gates: both trackers must
 * report confidence >= min_confidence, both bpm > 0, and
 * |bpmA - bpmB| <= bpm_tolerance. Unlocked or incompatible trackers are
 * not an error — they simply leave the EOF fallback in charge.
 */
typedef struct {
    bool     enabled;         /**< false: original immediate-EOF behaviour */
    uint32_t sample_rate;     /**< must be > 0 when enabled */
    uint32_t window_ms;       /**< lookahead before EOF; 0 when disabled */
    float    phase_tolerance; /**< 0..0.5 wrapped beat-phase difference */
    float    min_confidence;  /**< 0..1 per tracker */
    float    bpm_tolerance;   /**< >= 0 BPM difference */
} noctilio_pingpong_alignment_t;

/**
 * Set (or change) the alignment settings. Safe at any time, including
 * while the controller is active; values are copied, not retained by
 * pointer. Returns NOCTILIO_ERR_PARAM for NULL, sample_rate == 0,
 * window_ms == 0, phase_tolerance outside 0..0.5, min_confidence outside
 * 0..1, a negative/non-finite bpm_tolerance, or a non-finite tolerance.
 * Changing the settings clears the current alignment decision.
 */
noctilio_err_t noctilio_pingpong_set_alignment(
    const noctilio_pingpong_alignment_t *cfg);

/**
 * Attach a CALLER-OWNED beat instance to `track` (0 or 1), or detach it
 * with `instance == NULL`. The engine NEVER calls noctilio_beat_push():
 * the host must initialise each instance (same sample rate and hop) and
 * feed it ONLY from that track's own PCM while rendering. Instances are
 * not copied, allocated or freed here; the host keeps them alive for as
 * long as they are attached, and may feed both sources in parallel.
 * Returns NOCTILIO_ERR_PARAM for an invalid track id.
 */
noctilio_err_t noctilio_pingpong_set_beat(uint8_t track,
                                          noctilio_beat_instance_t *instance);

/**
 * Read-only diagnostics from the most recent tick. `aligned` is true only
 * when the last evaluation found both trackers inside the alignment
 * window with every gate satisfied; `phase_delta` is the wrapped absolute
 * phase difference and `bpm_delta` the absolute BPM difference seen at
 * that evaluation. Any pointer may be NULL. Both deltas are zero when no
 * pair of instances is attached or alignment is disabled.
 */
void noctilio_pingpong_alignment_status(bool *aligned, float *phase_delta,
                                        float *bpm_delta);

/**
 * Start (or restart) the controller. Validates the config id, the engine
 * state and the duration range, drains any pending completion bits, rewinds
 * both slots and starts `start_track`. Returns NOCTILIO_ERR_PARAM for a bad
 * id/duration/curve, NOCTILIO_ERR_STATE if the engine is not initialised,
 * and propagates a track-play failure. On any error the controller stays
 * inactive.
 */
noctilio_err_t noctilio_pingpong_start(const noctilio_pingpong_config_t *cfg);

/**
 * Stop the controller: abort an in-flight fade, stop both tracks and reset
 * the controller state. Called by noctilio_shutdown() too, so no current
 * track or pending fade survives a re-init.
 */
void noctilio_pingpong_stop(void);

/** True while the controller is active on an initialised engine. */
bool noctilio_pingpong_active(void);

/** The track currently acting as the source (0 or 1; 0 when stopped). */
uint8_t noctilio_pingpong_current_track(void);

/**
 * Drive one controller step. Call ONCE after each noctilio_process(), or
 * after any batch of renders whose events should be handled together.
 *
 * This is the sole consumer of noctilio_drain_events() while active: it
 * drains the sticky mask each call, so repeated ticks with no new events
 * trigger nothing. Bits for a track that is not the current source, and
 * events that cannot act in the current fade state, are cleared/discarded
 * by design. On current-track EOF with no fade in progress it rewinds the
 * destination and either switches directly or starts the configured fade;
 * on CROSSFADE_DONE it promotes the destination to current. A fade-start
 * error falls back to a direct switch rather than leaving a dead engine.
 * With alignment configured and both beat instances attached, a hand-off
 * may also start just before EOF when the two beat phases (and tempi)
 * agree: the destination is rewound and the fade started exactly as on
 * EOF, and the source's later EOF during that fade is ignored. The
 * decision is one-shot per hand-off; if the gates never pass, EOF wins.
 *
 * @return Number of transitions triggered by this tick (0, 1 or 2).
 */
uint32_t noctilio_pingpong_tick(void);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_PINGPONG_H */
