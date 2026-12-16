/**
 * @file noctilio_transport.h
 * @brief Albatross — noctilio's deterministic playback transport contract.
 *
 * Albatross answers one question: "is a track loaded, playing, and at what
 * position?" It is a pure value machine. Every verb takes a state by value and
 * returns the next state; an illegal verb returns the same values. There is no
 * clock, no filesystem, no allocation, no host callback and no audio rendering
 * here. The host injects ticks, duration reports and seek requests.
 *
 * SCOPE
 *  - owns: status, canonical track key, position, duration, last refusal
 *  - does not own: queue order (weaver), bytes (pica/host), art, clocks, sinks
 *
 * The canonical track key is the pica/weaver pair (release_id, track_no).
 * Time is signed milliseconds; -1 means "unknown", never zero.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifndef NOCTILIO_TRANSPORT_H
#define NOCTILIO_TRANSPORT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOCTILIO_TRANSPORT_UNKNOWN_MS (-1)

/** Explicit wire-stable values. Do not reorder or renumber. */
typedef enum noctilio_transport_status {
    NOCTILIO_TRANSPORT_IDLE = 0,
    NOCTILIO_TRANSPORT_LOADING = 1,
    NOCTILIO_TRANSPORT_PLAYING = 2,
    NOCTILIO_TRANSPORT_PAUSED = 3,
    NOCTILIO_TRANSPORT_ENDED = 4,
    NOCTILIO_TRANSPORT_UNAVAILABLE = 5
} noctilio_transport_status_t;

/** The pica record's (album_id, track_no), not a pica record id or a path. */
typedef struct noctilio_track_key {
    uint32_t release_id;
    uint16_t track_no;
} noctilio_track_key_t;

/** A transport value. Copy it; never cast bytes into it. */
typedef struct noctilio_transport_state {
    uint8_t status;   /**< noctilio_transport_status_t */
    uint8_t has_track;
    uint16_t error;   /**< 0 = none; consumer-defined refusal code otherwise */
    noctilio_track_key_t track;
    int64_t position_ms;  /**< >= 0 when a track is loaded */
    int64_t duration_ms;  /**< NOCTILIO_TRANSPORT_UNKNOWN_MS when unknown */
} noctilio_transport_state_t;

/** Zero state: IDLE, no track, no position, no duration, no error. */
noctilio_transport_state_t noctilio_transport_init(void);

/**
 * Install a track and move to LOADING. A finished track always restarts at
 * zero. A negative duration is normalised to UNKNOWN_MS.
 */
noctilio_transport_state_t noctilio_transport_load(noctilio_transport_state_t state,
                                                  noctilio_track_key_t track,
                                                  int64_t duration_ms);

/**
 * Legal from LOADING and PAUSED -> PLAYING. From ENDED -> PLAYING at position 0.
 * IDLE, PLAYING and UNAVAILABLE are no-ops.
 */
noctilio_transport_state_t noctilio_transport_play(noctilio_transport_state_t state);

/** Legal from PLAYING -> PAUSED. Every other status is a no-op. */
noctilio_transport_state_t noctilio_transport_pause(noctilio_transport_state_t state);

/** Clear the transport to IDLE. Legal from every status except IDLE. */
noctilio_transport_state_t noctilio_transport_stop(noctilio_transport_state_t state);

/**
 * Advance only while PLAYING. A negative delta is a no-op. With a known
 * duration the position stops exactly at the end and status becomes ENDED;
 * with an unknown duration the measured sum accumulates.
 */
noctilio_transport_state_t noctilio_transport_tick(noctilio_transport_state_t state,
                                                  int64_t delta_ms);

/**
 * Move within the loaded track. Reaching a known duration is ENDED. Leaving
 * ENDED or seeking from LOADING lands in PAUSED, so a scrub can never silently
 * start audio. IDLE and UNAVAILABLE are no-ops.
 */
noctilio_transport_state_t noctilio_transport_seek(noctilio_transport_state_t state,
                                                  int64_t position_ms);

/**
 * Report the element's duration. -1 means unknown. A shorter duration can
 * move ENDED back to PAUSED; a position already at/past a new duration while
 * PLAYING becomes ENDED.
 */
noctilio_transport_state_t noctilio_transport_report_duration(noctilio_transport_state_t state,
                                                             int64_t duration_ms);

/** Mark the transport UNAVAILABLE with a consumer-defined refusal code. */
noctilio_transport_state_t noctilio_transport_unavailable(noctilio_transport_state_t state,
                                                         uint16_t error);

/** Readbacks. Invalid enum values simply answer false. */
bool noctilio_transport_is_playing(const noctilio_transport_state_t *state);
bool noctilio_transport_has_track(const noctilio_transport_state_t *state);
int noctilio_transport_status(const noctilio_transport_state_t *state);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_TRANSPORT_H */
