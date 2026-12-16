/**
 * @file noctilio_beat.h
 * @brief Causal tempo / beat / phase estimator for tempo-matched transitions.
 *
 * The tracker is a fixed, caller-owned object: no allocation at init, in
 * push or in poll; no stdio, no locks, no clocks. Interleaved stereo F32
 * arrives in fixed blocks (default 128 frames at 48 kHz); the estimator
 * mono-downmixes, splits the signal into three F32 biquad bands, derives a
 * half-wave-rectified per-band envelope flux, and runs a comb + phase
 * integrator over a fixed novelty ring. See docs/BEAT_TRACKING.md for the
 * plain-language behaviour and its limits.
 *
 * This reports BEAT phase, not bar position: there is no downbeat, no
 * metre and no genre classification here.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 *
 * Include via the umbrella: #include "noctilio/noctilio.h"
 */

#ifndef NOCTILIO_BEAT_H
#define NOCTILIO_BEAT_H

#include "noctilio/noctilio_types.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The common analysis hop: 128 frames at 48 kHz = 375 hops/s. */
#define NOCTILIO_BEAT_DEFAULT_FRAME_HOP 128u

/** Highest supported hop rate (hops/s). Above this the fixed 1536-hop
 *  ring cannot span a 60 BPM period plus a two-period comb window. */
#define NOCTILIO_BEAT_MAX_HOP_RATE 512u

/**
 * Bytes in a caller-owned beat instance. Declared at file scope (or in a
 * static task context) and passed by address to noctilio_beat_init().
 * The private state is asserted to fit in src/dsp/beat.c, so growing the
 * state without growing this number fails the build.
 */
#define NOCTILIO_BEAT_INSTANCE_BYTES 8192u

/**
 * A beat observation. `phase` is the fractional position in the current
 * beat (0..1) at the moment of the observation; `beat_frame` is the frame
 * index of the most recent emitted beat (0 until the first one).
 */
typedef struct {
    float    bpm;         /**< 0 while unlocked; estimated beats per minute */
    float    phase;       /**< 0..1 beat phase */
    float    confidence;  /**< 0 while unlocked; 1 after 4 consistent beats */
    uint64_t beat_frame;  /**< frame index of the last emitted beat */
} noctilio_beat_t;

/**
 * Opaque, aligned instance storage. The uint64_t member carries alignment;
 * the byte member carries the size. Contents are private: an instance in
 * flight must not be copied or byte-patched.
 */
typedef union noctilio_beat_instance {
    uint64_t align_u64[(NOCTILIO_BEAT_INSTANCE_BYTES + 7u) / 8u];
    uint8_t  bytes[NOCTILIO_BEAT_INSTANCE_BYTES];
} noctilio_beat_instance_t;

/** State-size query — always NOCTILIO_BEAT_INSTANCE_BYTES. */
size_t noctilio_beat_state_bytes(void);

/**
 * Prepare an instance. `frame_hop` must be > 0; sample rates above
 * NOCTILIO_BEAT_MAX_HOP_RATE are refused because the fixed novelty
 * ring can no longer span the 60 BPM end of the comb (documented in
 * docs/BEAT_TRACKING.md). init sets everything to the unlocked state.
 *
 * @return NOCTILIO_OK, or NOCTILIO_ERR_PARAM for NULL/bad arguments.
 */
noctilio_err_t noctilio_beat_init(noctilio_beat_instance_t *instance,
                                  uint32_t sample_rate, uint32_t frame_hop);

/**
 * Return to the unlocked state with the same sample_rate / frame_hop.
 * No allocation; safe on NULL.
 */
void noctilio_beat_reset(noctilio_beat_instance_t *instance);

/**
 * Push interleaved stereo F32. Any `frames` count is accepted; analysis
 * happens strictly at `frame_hop` boundaries, so splitting a stream into
 * different buffer sizes cannot change the results. NULL is a no-op.
 */
void noctilio_beat_push(noctilio_beat_instance_t *instance,
                        const noctilio_stereo_f32_t *pcm, uint32_t frames);

/**
 * Drain one beat boundary. Returns true once per boundary and fills
 * `*out` with the event snapshot (bpm, phase AT the boundary, confidence,
 * beat_frame = the frame at which the phase wrapped). Returns false when
 * no boundary is pending; `*out` is untouched then. NULL is a no-op.
 */
bool noctilio_beat_poll(noctilio_beat_instance_t *instance, noctilio_beat_t *out);

/**
 * Read the CURRENT bpm / phase / confidence / last beat frame without
 * draining an event. Useful for displaying the unlocked state and for
 * silence checks. NULL is a no-op.
 */
void noctilio_beat_state(const noctilio_beat_instance_t *instance,
                         noctilio_beat_t *out);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_BEAT_H */
