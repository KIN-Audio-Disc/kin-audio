/**
 * @file transport.c
 * @brief Albatross transport — the pure state machine defined in
 *        noctilio_transport.h.
 *
 * This translation unit deliberately has no dependencies beyond the public
 * header. It allocates nothing, reads no clock and calls no other engine
 * function, so the same transition table can be compiled into the device
 * library, the wasm build and a host golden test.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio_transport.h"

#include <stdint.h>

noctilio_transport_state_t noctilio_transport_init(void) {
    noctilio_transport_state_t state = {0};
    state.status = (uint8_t)NOCTILIO_TRANSPORT_IDLE;
    state.duration_ms = NOCTILIO_TRANSPORT_UNKNOWN_MS;
    return state;
}

noctilio_transport_state_t noctilio_transport_load(noctilio_transport_state_t state,
                                                  noctilio_track_key_t track,
                                                  int64_t duration_ms) {
    state.status = (uint8_t)NOCTILIO_TRANSPORT_LOADING;
    state.has_track = 1u;
    state.error = 0u;
    state.track = track;
    state.position_ms = 0;
    state.duration_ms = duration_ms < 0 ? NOCTILIO_TRANSPORT_UNKNOWN_MS : duration_ms;
    return state;
}

noctilio_transport_state_t noctilio_transport_play(noctilio_transport_state_t state) {
    switch (state.status) {
    case NOCTILIO_TRANSPORT_LOADING:
    case NOCTILIO_TRANSPORT_PAUSED:
        state.status = (uint8_t)NOCTILIO_TRANSPORT_PLAYING;
        break;
    case NOCTILIO_TRANSPORT_ENDED:
        state.status = (uint8_t)NOCTILIO_TRANSPORT_PLAYING;
        state.position_ms = 0;
        break;
    default:
        break;
    }
    return state;
}

noctilio_transport_state_t noctilio_transport_pause(noctilio_transport_state_t state) {
    if (state.status == NOCTILIO_TRANSPORT_PLAYING) {
        state.status = (uint8_t)NOCTILIO_TRANSPORT_PAUSED;
    }
    return state;
}

noctilio_transport_state_t noctilio_transport_stop(noctilio_transport_state_t state) {
    if (state.status == NOCTILIO_TRANSPORT_IDLE) {
        return state;
    }
    return noctilio_transport_init();
}

noctilio_transport_state_t noctilio_transport_tick(noctilio_transport_state_t state,
                                                  int64_t delta_ms) {
    if (state.status != NOCTILIO_TRANSPORT_PLAYING || delta_ms <= 0) {
        return state;
    }
    if (state.duration_ms >= 0 &&
        delta_ms >= state.duration_ms - state.position_ms) {
        state.position_ms = state.duration_ms;
        state.status = (uint8_t)NOCTILIO_TRANSPORT_ENDED;
        return state;
    }
    if (delta_ms > INT64_MAX - state.position_ms) {
        state.position_ms = INT64_MAX;
    } else {
        state.position_ms += delta_ms;
    }
    return state;
}

noctilio_transport_state_t noctilio_transport_seek(noctilio_transport_state_t state,
                                                  int64_t position_ms) {
    if (!state.has_track || position_ms < 0 ||
        state.status == NOCTILIO_TRANSPORT_IDLE ||
        state.status == NOCTILIO_TRANSPORT_UNAVAILABLE) {
        return state;
    }
    if (state.duration_ms >= 0 && position_ms >= state.duration_ms) {
        state.position_ms = state.duration_ms;
        state.status = (uint8_t)NOCTILIO_TRANSPORT_ENDED;
        return state;
    }
    state.position_ms = position_ms;
    if (state.status == NOCTILIO_TRANSPORT_ENDED ||
        state.status == NOCTILIO_TRANSPORT_LOADING) {
        state.status = (uint8_t)NOCTILIO_TRANSPORT_PAUSED;
    }
    return state;
}

noctilio_transport_state_t noctilio_transport_report_duration(noctilio_transport_state_t state,
                                                             int64_t duration_ms) {
    if (!state.has_track || duration_ms < NOCTILIO_TRANSPORT_UNKNOWN_MS ||
        state.status == NOCTILIO_TRANSPORT_IDLE ||
        state.status == NOCTILIO_TRANSPORT_UNAVAILABLE) {
        return state;
    }
    state.duration_ms = duration_ms;
    if (state.duration_ms >= 0 && state.position_ms > state.duration_ms) {
        state.position_ms = state.duration_ms;
    }
    if (state.status == NOCTILIO_TRANSPORT_ENDED &&
        state.duration_ms >= 0 && state.position_ms < state.duration_ms) {
        state.status = (uint8_t)NOCTILIO_TRANSPORT_PAUSED;
    }
    if (state.status == NOCTILIO_TRANSPORT_PLAYING &&
        state.duration_ms >= 0 && state.position_ms >= state.duration_ms) {
        state.position_ms = state.duration_ms;
        state.status = (uint8_t)NOCTILIO_TRANSPORT_ENDED;
    }
    return state;
}

noctilio_transport_state_t noctilio_transport_unavailable(noctilio_transport_state_t state,
                                                         uint16_t error) {
    state.status = (uint8_t)NOCTILIO_TRANSPORT_UNAVAILABLE;
    state.error = error;
    return state;
}

bool noctilio_transport_is_playing(const noctilio_transport_state_t *state) {
    return state != 0 && state->status == NOCTILIO_TRANSPORT_PLAYING;
}

bool noctilio_transport_has_track(const noctilio_transport_state_t *state) {
    return state != 0 && state->has_track != 0u;
}

int noctilio_transport_status(const noctilio_transport_state_t *state) {
    return state == 0 ? NOCTILIO_TRANSPORT_IDLE : (int)state->status;
}
