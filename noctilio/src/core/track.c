/**
 * @file track.c
 * @brief Noctilio track control — load/play/stop/pause/resume/seek and
 * track parameter setters.
 *
 * Split verbatim out of mixer.c (Phase 4a internal restructure — no
 * behaviour change).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <math.h>
#include <string.h>

/* ── Track control ────────────────────────────────────────────────────── */

/* The shared half of both loaders: everything after a decoder has opened
 * successfully. Path and source loaders call this one function so their
 * track state cannot drift apart. `err` handling and decoder creation stay
 * in the loaders, where the transports genuinely differ. */
static void noc_track_attach_meta(uint8_t track_id, const noctilio_meta_t *meta) {
    noctilio_track_t *t = &g_noc.tracks[track_id];

    t->state = NOCTILIO_TRACK_STOPPED;
    t->sample_rate = meta->sample_rate;
    t->channels = meta->channels;
    t->volume_dB = 0.0f;
    t->balance = 0.0f;
    t->rate = 1.0f;
    t->pitch_semitones = 0.0f;
    t->position_frames = 0;

    /* Both loaders (path and source) route through here: a completion from
     * the previous source must not leak into the new one. */
    g_noc.events = 0u;

    /* A new source starts with a clean tape phase (I1) and no vocoder
     * (load zeroes the pitch, so destroy-only is the full reset). */
    noc_tape_reset(track_id);
    noc_pitch_track_destroy(track_id);

    /* Length in frames: prefer the parsed frame count (sample-exact even
     * when the duration in whole milliseconds would truncate, e.g. at
     * 44.1 kHz); fall back to the duration derivation for legacy paths. */
    if (meta->frames > 0) {
        t->length_frames = meta->frames;
    } else if (meta->duration_ms > 0 && meta->sample_rate > 0) {
        t->length_frames =
            (uint32_t)((uint64_t)meta->sample_rate * meta->duration_ms / 1000u);
    }
}

/* Both loaders close any previous codec the same way. For a source-backed
 * track this ends the decode in the caller's instance without freeing it. */
static void noc_track_close_codec(uint8_t track_id) {
    if (g_noc.codec_ctx[track_id]) {
        noctilio_decode_close(g_noc.codec_ctx[track_id]);
        g_noc.codec_ctx[track_id] = NULL;
    }
}

noctilio_err_t noctilio_track_load(uint8_t track_id, const char *path) {
    if (!g_noc.initialised)
        return NOCTILIO_ERR_STATE;
    if (track_id >= NOCTILIO_MAX_TRACKS || !path)
        return NOCTILIO_ERR_PARAM;

    noc_track_close_codec(track_id);

    noctilio_meta_t meta;
    noctilio_codec_ctx_t *codec = NULL;
    noctilio_err_t err = noctilio_decode_open(path, NOCTILIO_CODEC_NONE, &codec, &meta);
    g_noc.codec_ctx[track_id] = codec;
    if (err)
        return err;

    noc_track_attach_meta(track_id, &meta);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_track_load_source(uint8_t track_id,
                                          noctilio_codec_instance_t *instance,
                                          noctilio_codec_read_fn read, void *user) {
    if (!g_noc.initialised)
        return NOCTILIO_ERR_STATE;
    if (track_id >= NOCTILIO_MAX_TRACKS || !instance || !read)
        return NOCTILIO_ERR_PARAM;

    noc_track_close_codec(track_id);

    noctilio_meta_t meta;
    noctilio_codec_ctx_t *codec = (noctilio_codec_ctx_t *)instance->bytes;
    noctilio_err_t err = noctilio_decode_open_source(instance, read, user, &meta);
    g_noc.codec_ctx[track_id] = codec;
    if (err)
        return err;

    noc_track_attach_meta(track_id, &meta);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_track_play(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    if (!g_noc.initialised)
        return NOCTILIO_ERR_STATE;
    noctilio_track_t *t = &g_noc.tracks[track_id];
    if (!g_noc.codec_ctx[track_id])
        return NOCTILIO_ERR_NOT_FOUND;

    t->state = NOCTILIO_TRACK_PLAYING;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_track_stop(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    noctilio_track_t *t = &g_noc.tracks[track_id];

    t->state = NOCTILIO_TRACK_STOPPED;
    t->position_frames = 0;

    /* Seek back to start */
    if (g_noc.codec_ctx[track_id]) {
        noctilio_decode_seek(g_noc.codec_ctx[track_id], 0);
    }
    /* Stopping re-arms the tape from the top: the old fractional phase
     * must not smear into the restarted stream (I1). The vocoder phase
     * belongs to the old position too — destroy/recreate is its reset
     * (pitch.c exposes no reset call). */
    noc_tape_reset(track_id);
    return noc_pitch_track_recreate(track_id);
}

noctilio_err_t noctilio_track_pause(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    if (!g_noc.initialised)
        return NOCTILIO_ERR_STATE;
    if (!g_noc.codec_ctx[track_id])
        return NOCTILIO_ERR_NOT_FOUND;
    g_noc.tracks[track_id].state = NOCTILIO_TRACK_PAUSED;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_track_resume(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    if (!g_noc.initialised)
        return NOCTILIO_ERR_STATE;
    noctilio_track_t *t = &g_noc.tracks[track_id];
    if (t->state != NOCTILIO_TRACK_PAUSED)
        return NOCTILIO_ERR_STATE;
    t->state = NOCTILIO_TRACK_PLAYING;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_track_seek_ms(uint8_t track_id, uint32_t ms) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    if (!g_noc.initialised)
        return NOCTILIO_ERR_STATE;
    noctilio_track_t *t = &g_noc.tracks[track_id];
    if (!g_noc.codec_ctx[track_id])
        return NOCTILIO_ERR_NOT_FOUND;

    uint32_t frame = (uint32_t)((uint64_t)t->sample_rate * ms / 1000u);
    noctilio_err_t err = noctilio_decode_seek(g_noc.codec_ctx[track_id], frame);
    if (!err) {
        t->position_frames = frame;
        /* A seek moves the source cursor: the resampler phase belongs to
         * the old position and must not smear across the boundary (I1).
         * Same for the vocoder synthesis phases — a seek without a pitch
         * reset smears the previous content into the new position. */
        noc_tape_reset(track_id);
        err = noc_pitch_track_recreate(track_id);
    }
    return err;
}

uint32_t noctilio_track_position_frames(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return 0;
    return g_noc.tracks[track_id].position_frames;
}

uint32_t noctilio_track_position_ms(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return 0;
    const noctilio_track_t *t = &g_noc.tracks[track_id];
    if (t->sample_rate == 0)
        return 0;
    return (uint32_t)((uint64_t)t->position_frames * 1000u / t->sample_rate);
}

uint32_t noctilio_track_length_frames(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return 0;
    return g_noc.tracks[track_id].length_frames;
}

noctilio_err_t noctilio_track_get_state(uint8_t track_id, noctilio_track_t *out) {
    if (track_id >= NOCTILIO_MAX_TRACKS || !out)
        return NOCTILIO_ERR_PARAM;
    *out = g_noc.tracks[track_id];
    return NOCTILIO_OK;
}

/* ── Track parameters ─────────────────────────────────────────────────── */

noctilio_err_t noctilio_track_set_volume(uint8_t track_id, float dB) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    g_noc.tracks[track_id].volume_dB = noc_clampf(dB, -60.0f, 6.0f);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_track_set_balance(uint8_t track_id, float balance) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    g_noc.tracks[track_id].balance = noc_clampf(balance, -1.0f, 1.0f);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_track_set_rate(uint8_t track_id, float rate) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    g_noc.tracks[track_id].rate = noc_clampf(rate, 0.25f, 4.0f);
    return NOCTILIO_OK;
}

/* ── Independent-pitch lifecycle (control path) ─────────────────────────
 *
 * The render path only calls noctilio_pitch_process on the live context;
 * every create/configure/destroy happens here, on the control path, so
 * the audio task never allocates (configure() calloc's a 3N-float
 * normaliser scratch). */

uint32_t noc_pitch_new_rate(void) {
    if (g_noc.initialised && g_noc.config.sample_rate >= 8000u &&
        g_noc.config.sample_rate <= 192000u)
        return g_noc.config.sample_rate;
    return NOCTILIO_BASE_SAMPLE_RATE;
}

bool noc_pitch_spill_prime(noctilio_pitch_ctx_t *ctx, noctilio_stereo_f32_t *spill,
                            uint16_t cap, uint16_t *n) {
    uint32_t lat;
    if (!ctx || !spill || !n)
        return false;
    lat = noctilio_pitch_latency(ctx);
    if (lat > cap)
        return false;
    memset(spill, 0, (size_t)lat * sizeof(*spill));
    *n = (uint16_t)lat;
    return true;
}

void noc_pitch_track_destroy(uint8_t track_id) {
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return;
    noctilio_pitch_destroy(g_noc.pitch[track_id]);
    g_noc.pitch[track_id] = NULL;
    g_noc.pitch_spill_n[track_id] = 0;
}

noctilio_err_t noc_pitch_track_recreate(uint8_t track_id) {
    float semi;
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    noc_pitch_track_destroy(track_id);
    semi = g_noc.tracks[track_id].pitch_semitones;
    if (semi == 0.0f)
        return NOCTILIO_OK;
    g_noc.pitch[track_id] = noctilio_pitch_create(noc_pitch_new_rate(), 0, semi);
    if (!g_noc.pitch[track_id])
        return NOCTILIO_ERR_NOMEM;
    /* Prefill the spill with the true warmup values (see internal.h). */
    if (!noc_pitch_spill_prime(g_noc.pitch[track_id], g_noc.pitch_spill[track_id],
                               NOC_PITCH_TRACK_SPILL, &g_noc.pitch_spill_n[track_id])) {
        noc_pitch_track_destroy(track_id);
        return NOCTILIO_ERR_NOMEM;
    }
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_track_set_pitch(uint8_t track_id, float semitones) {
    noctilio_pitch_ctx_t *ctx;
    if (track_id >= NOCTILIO_MAX_TRACKS)
        return NOCTILIO_ERR_PARAM;
    if (!isfinite(semitones))
        return NOCTILIO_ERR_PARAM;
    /* Verified-accurate range only (see NOC_PITCH_PUBLIC_MAX_SEMI): clamp
     * rather than emit mush past +-12. */
    semitones = noc_clampf(semitones, -NOC_PITCH_PUBLIC_MAX_SEMI, NOC_PITCH_PUBLIC_MAX_SEMI);
    ctx = g_noc.pitch[track_id];
    if (semitones == 0.0f) {
        /* Back to the fast path: free the vocoder. Re-engaging later
         * starts from zero-state (warmup), which the latency contract
         * documents. */
        noc_pitch_track_destroy(track_id);
        g_noc.tracks[track_id].pitch_semitones = 0.0f;
        return NOCTILIO_OK;
    }
    if (ctx) {
        /* Live change at the next frame boundary: accumulated synthesis
         * phases are preserved (bounded transient, no reset click). The
         * spill keeps its remainder (still valid stream content); a
         * latency change leaves at most |dL| frames of alignment
         * transient, inside the same bounded-transient contract. */
        if (noctilio_pitch_configure(ctx, semitones) != NOCTILIO_OK)
            return NOCTILIO_ERR_PARAM;
    } else {
        ctx = noctilio_pitch_create(noc_pitch_new_rate(), 0, semitones);
        if (!ctx)
            return NOCTILIO_ERR_NOMEM;
        g_noc.pitch[track_id] = ctx;
        if (!noc_pitch_spill_prime(ctx, g_noc.pitch_spill[track_id], NOC_PITCH_TRACK_SPILL,
                                   &g_noc.pitch_spill_n[track_id])) {
            noc_pitch_track_destroy(track_id);
            return NOCTILIO_ERR_NOMEM;
        }
    }
    g_noc.tracks[track_id].pitch_semitones = semitones;
    return NOCTILIO_OK;
}
