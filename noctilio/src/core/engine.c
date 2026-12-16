/**
 * @file engine.c
 * @brief Noctilio engine lifecycle — singleton, scratch, codec handles.
 *
 * Owns the `g_noc` singleton definition, noctilio_init /
 * noctilio_init_with_arena / noctilio_shutdown / noctilio_is_initialised,
 * and the per-track codec handle array. Split verbatim out of mixer.c
 * (Phase 4a internal restructure — no behaviour change).
 *
 * SCRATCH OWNERSHIP (static-arena variant): the four render-path scratch
 * buffers are no longer malloc'd here. src/core/arena.c owns their layout and
 * either carves them out of a caller arena or mallocs them, so there is one
 * definition of the requirement (noctilio_arena_bytes) rather than two that
 * can drift. The lifecycle below is unchanged in ORDER — a refused arena is
 * rejected before the engine is touched, which is what keeps a failed arena
 * init from leaving a half-configured engine behind.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <string.h>

/* ── Engine singleton ─────────────────────────────────────────────────── */

noc_engine_t g_noc;

/* ── Lifecycle ────────────────────────────────────────────────────────── */

/* One lifecycle body for both storage variants. `arena` == NULL is the heap
 * path (noctilio_init); non-NULL is the static-arena path
 * (noctilio_init_with_arena). Everything except the scratch source is
 * shared by construction, so the two paths cannot diverge. */
static noctilio_err_t noc_engine_start(const noctilio_config_t *config,
                                       const noctilio_arena_t *arena) {
    noctilio_err_t err;

    if (!config)
        return NOCTILIO_ERR_PARAM;
    if (config->sample_rate == 0 || config->buffer_frames == 0)
        return NOCTILIO_ERR_PARAM;

    /* ARENA REFUSALS COME FIRST — before shutdown() and before the memset.
     * "A refused arena changes nothing" is an ordering property, not a
     * promise: check() writes nothing, so a misaligned / overlapping /
     * too-small arena returns here with the running engine still running and
     * a cold engine still uninitialised (never half-configured). */
    err = noc_scratch_check(config, arena);
    if (err != NOCTILIO_OK)
        return err;

    /* RE-INIT CONTRACT (documented in noctilio_playback.h): init on an
     * already-initialised engine is an implicit shutdown followed by a fresh
     * init — never a memset over live state. The memset below used to orphan
     * the four scratch buffers (mix_buf_a, mix_buf_b, bus_tape_buf,
     * pitch_tmp) and every open codec context, i.e. four heap blocks plus a
     * FILE* leaked on every project load in a host app. shutdown() frees and
     * closes exactly those and is a no-op when the engine is not
     * initialised, so this costs nothing on the first init. A rejected call
     * (bad config, above) leaves the running engine untouched. */
    noctilio_shutdown();

    memset(&g_noc, 0, sizeof(g_noc));
    g_noc.config = *config;
    /* Explicit even though the memset covers it: a re-init must never
     * inherit a completion event from the previous project's sources. */
    g_noc.events = 0u;

    /* Default bus */
    g_noc.bus.gain_dB = 0.0f;
    g_noc.bus.balance = 0.0f;
    g_noc.bus.speed = 1.0f;
    g_noc.bus.pitch_semitones = 0.0f;
    g_noc.bus.speed_pitch_linked = true;
    g_noc.bus.limiter_threshold_dB = -0.3f; /* near-0 dBFS brick wall */
    g_noc.bus.limiter_release_s = 0.1f;

    /* Default EQ — flat */
    for (uint8_t i = 0; i < NOCTILIO_MAX_EQ_BANDS; i++) {
        g_noc.bus.eq[i].active = false;
    }

    /* All four render-path scratch buffers, attached HERE and never in
     * noctilio_process (ADR: no heap on the render path).
     *
     *   mix_buf_a   one DMA half-transfer: the per-track decode scratch;
     *   mix_buf_b   resampled staging (must be distinct from its input);
     *   bus_tape_buf master tape-speed inner area: worst case 4x the chunk
     *               (max bus speed 4.0) plus interpolation neighbour and
     *               progress-guard headroom;
     *   pitch_tmp   pitch staging: one chunk plus slack (feed / pieces).
     *
     * In heap mode this is the same four mallocs, in the same order, with the
     * same failure unwind as before the arena existed. In arena mode it is a
     * carve out of the caller's buffer and cannot fail after check() passed. */
    err = noc_scratch_apply(config, arena);
    if (err != NOCTILIO_OK)
        return err;

    /* ORDERING (explicit — was implicit in mixer.c layout): the bus
     * defaults and the flat-EQ loop above must run FIRST, because the two
     * calls below READ the bus state back — the limiter is configured from
     * the just-written threshold/release at the engine sample rate (so it
     * never starts with a zero threshold), and the EQ design rate follows
     * the configured sample rate. */
    noctilio_bus_limiter_reset();
    noctilio_bus_audio_reinit(config->sample_rate);
    noctilio_bus_meter_reset();

    g_noc.initialised = true;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_init(const noctilio_config_t *config) {
    return noc_engine_start(config, NULL);
}

noctilio_err_t noctilio_init_with_arena(const noctilio_config_t *config,
                                        const noctilio_arena_t *arena) {
    /* An arena-less arena init is a caller bug, not a request for the heap:
     * noctilio_init() is that request, and saying so keeps the failure where
     * the mistake is. */
    if (!arena)
        return NOCTILIO_ERR_PARAM;
    return noc_engine_start(config, arena);
}

void noctilio_shutdown(void) {
    /* Stage 2a shutdown hook: reset the ping-pong controller BEFORE the
     * engine state it drives is torn down. Without this, an init-on-init
     * (which calls shutdown internally) would inherit the old current
     * track and a pending fade into a project with different sources. */
    noctilio_pingpong_stop();

    /* No completion survives a shutdown — even a no-op one on a cold
     * engine clears the mask, so a later init starts from zero regardless
     * of what the caller did or did not drain. */
    g_noc.events = 0u;
    if (!g_noc.initialised)
        return;

    /* Close all open codecs */
    for (uint8_t i = 0; i < NOCTILIO_MAX_TRACKS; i++) {
        if (g_noc.codec_ctx[i]) {
            noctilio_decode_close(g_noc.codec_ctx[i]);
            g_noc.codec_ctx[i] = NULL;
        }
        noc_pitch_track_destroy(i);
    }
    noc_bus_pitch_destroy();

    /* Release the scratch: frees it in heap mode, no-ops on a caller arena
     * (which the engine never owns), NULLs the four pointers either way. */
    noc_scratch_release();

    g_noc.initialised = false;
}

bool noctilio_is_initialised(void) {
    return g_noc.initialised;
}

/* ── Sticky completion-event mask ──────────────────────────────────────── */

void noc_event_set(uint32_t bits) {
    g_noc.events |= bits;
}

uint32_t noctilio_drain_events(void) {
    uint32_t mask = g_noc.events;
    g_noc.events = 0u;
    return mask;
}
