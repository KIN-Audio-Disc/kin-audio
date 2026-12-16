/**
 * @file noctilio_internal.h
 * @brief Internal cross-module declarations for the Noctilio engine.
 *
 * Every non-static function inside the library that is not part of the
 * public API (include/noctilio/noctilio.h) is declared here, so no function
 * is ever called without a visible prototype.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifndef NOCTILIO_INTERNAL_H
#define NOCTILIO_INTERNAL_H

#include "noctilio/noctilio.h"

/* ── Shared math constant ───────────────────────────────────────────────
 *
 * This is the single M_PI definition for the whole library. Every former
 * per-file `#ifndef M_PI` fallback (fft.c, filter.c, window.c, spectro.c,
 * spectro_refine.c) was removed in favour of this one; files that need it
 * include this header. If the platform math.h already defined M_PI, its
 * definition wins via the guard.
 */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ── Shared micro-helpers (audit D6) ────────────────────────────────────
 *
 * static inline, no new .c file, no ABI change. These collapse the
 * repeated clamp ladders, the two db_to_linear copies, and the five M_PI
 * fallbacks so there is exactly one spelling of each.
 */

/** Clamp v into [lo, hi]. */
static inline float noc_clampf(float v, float lo, float hi) {
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

/** dB to linear gain: 10^(db/20). Pure math, no policy — a caller that
 * treats some level as silence applies its own floor (see
 * noc_db_to_linear_floor); the bus limiter threshold must not inherit the
 * track-volume silence convention. */
static inline float noc_db_to_linear(float db) {
    return __builtin_powf(10.0f, db / 20.0f);
}

/** User-facing volume semantics: at or below floor_db the source is
 * silent (exactly 0.0), above it the plain dB->linear value. This is the
 * policy the track and master volume setters expose. */
static inline float noc_db_to_linear_floor(float db, float floor_db) {
    return (db <= floor_db) ? 0.0f : noc_db_to_linear(db);
}

/* ── Engine singleton (defined in src/core/engine.c) ────────────────────
 *
 * One instance shared by engine/track/crossfade/bus/mixer. The field set
 * is identical to the former mixer.c file-static `g_noc`; only the
 * storage moved so every core module can see it. */

/* ── Independent-pitch range (public setters) ─────────────────────────────
 *
 * The streaming vocoder is verified accurate to +-12 semitones (see
 * test_pitch_integrity.c: +-2% frequency gates at -12/-7/+7/+12). Beyond
 * +-12 a single streaming stage runs out of overlap and degrades (the
 * norm floor bounds the gain but the tone quality is not gated), so the
 * public track/bus setters clamp here rather than accept +-24 and emit
 * mush. Linked bus pitch is tape (no vocoder) and keeps its +-24 range. */

#define NOC_PITCH_PUBLIC_MAX_SEMI 12.0f

/* ── Tape-speed state (audit I1) ──────────────────────────────────────────
 *
 * `rate` is a playback speed multiplier (0.25..4.0). Tape semantics: speed
 * and pitch move together (this is a tape machine, not a pitch shifter).
 * Independent pitch shift runs through the streaming phase vocoder
 * (see noctilio_pitch_process) BEFORE the tape resampler below.
 *
 * One persistent resampler per track plus one for the master bus. The
 * resampler MUST persist across noctilio_process calls: its fractional
 * read position carries the sub-frame phase from one buffer to the next,
 * which is what keeps consecutive buffers sample-continuous. A fresh
 * resampler per call (as noctilio_speed_tape does) restarts at position 0
 * every buffer and is discontinuous by construction.
 *
 * The render loop only ever feeds the resampler what the output needs
 * (never over-feeds whole frames past the last tap), so no whole input
 * frame is consumed without being rendered — except a sub-frame rounding
 * case on tiny buffers, whose trailing frame(s) are held in `stash` for
 * the next call instead of being skipped. `stash_n` is therefore bounded
 * (<= 2 in practice, capacity 4 defensively). Reset on load/seek/stop so
 * a seek never smears the pre-seek phase into the new position.
 *
 * No heap here and none on the render path: the feed assembly area is
 * the init-allocated mix scratch (mix_buf_a), the resampled staging area
 * is mix_buf_b, and the master-speed inner render area is bus_tape_buf —
 * all malloc'd once in noctilio_init, never in noctilio_process. */

#define NOC_TAPE_STASH_FRAMES 4u

typedef struct {
    noctilio_resampler_t rs; /* persistent; .ratio mirrors the live rate */
    noctilio_stereo_f32_t stash[NOC_TAPE_STASH_FRAMES];
    uint8_t stash_n;         /* whole decoded frames held for the next call */
} noc_tape_t;

typedef struct {
    bool initialised;
    noctilio_config_t config;
    noctilio_bus_t bus;

    noctilio_track_t tracks[NOCTILIO_MAX_TRACKS];
    /* Engine-owned open codec handles, one per track. Kept OUT of the
     * public noctilio_track_t so the track snapshot stays a plain value
     * a caller can copy, store, and compare. */
    noctilio_codec_ctx_t *codec_ctx[NOCTILIO_MAX_TRACKS];
    /* Persistent tape-speed resamplers, one per track plus the master. */
    noc_tape_t tape[NOCTILIO_MAX_TRACKS];
    noc_tape_t bus_tape;
    /* Persistent independent-pitch vocoder contexts, one per track plus
     * the master. The context MUST persist across noctilio_process calls:
     * it carries the 2048-sample analysis history and per-bin synthesis
     * phases from one buffer to the next; recreating it per buffer would
     * reset the phase state and smear every boundary (the artefact the
     * streaming API in src/dsp/pitch.c exists to avoid).
     *
     * LIFECYCLE (control path only — never on the render path): created
     * or reconfigured in the pitch setters, destroyed when pitch returns
     * to 0, destroyed + eagerly recreated on load/seek/stop (phase
     * belongs to the old source position and must not smear across the
     * boundary; pitch.c exposes no reset call, so destroy/recreate IS the
     * reset), destroyed at shutdown. The render path only calls
     * noctilio_pitch_process on the live context. Lazy creation in the
     * setter (rather than at load) keeps the pitch-0 fast path
     * allocation-free and avoids stale sample rates across re-init. */
    noctilio_pitch_ctx_t *pitch[NOCTILIO_MAX_TRACKS];
    noctilio_pitch_ctx_t *bus_pitch;
    /* Pitch spill rings: the vocoder is a delayed stream (output k is the
     * response to input k - latency), so the first latency() takes of a
     * fresh context have no real input to answer yet. At (re)create each
     * spill is prefilled with exactly latency() zeros — the TRUE warmup
     * values (pitch.c: warmup reads as zeros) — and every render call
     * takes its chunk from the spill first, then feeds exactly that many
     * fresh source frames and drains the vocoder tightly into the chunk.
     * Steady state is self-sustaining (1:1 conservation: one source frame
     * per output frame); the prefill covers precisely the warmup deficit,
     * so no zeros are ever padded past warmup (no clicks) and chunked
     * processing is bit-identical to whole-buffer (same prime prefix +
     * same staged stream — the pitch.c chunk-identity guarantee).
     *
     * Track spills only drain (tight drain goes straight to the chunk),
     * so 2048 covers the largest prime (1793 at -12). The bus spill also
     * banks generous-drain bursts, so 3072 covers prime + burst. Fixed
     * BSS: no heap, no cap failure, deterministic. */
#define NOC_PITCH_TRACK_SPILL 2048
#define NOC_PITCH_BUS_SPILL 3072
    noctilio_stereo_f32_t pitch_spill[NOCTILIO_MAX_TRACKS][NOC_PITCH_TRACK_SPILL];
    uint16_t pitch_spill_n[NOCTILIO_MAX_TRACKS];
    noctilio_stereo_f32_t bus_pitch_spill[NOC_PITCH_BUS_SPILL];
    uint16_t bus_pitch_spill_n;

    /* Crossfade state */
    struct {
        bool active;
        uint8_t from_track;
        uint8_t to_track;
        uint32_t total_frames;
        uint32_t position_frames;
        noctilio_crossfade_curve_t curve;
    } xfade;

    /* Sticky completion-event mask (public bits: NOCTILIO_EVENT_* in
     * noctilio_playback.h). Set on the audio thread by mixer/crossfade,
     * drained by the host with noctilio_drain_events(), cleared on
     * init/shutdown and on every successful track load. */
    uint32_t events;

    /* Scratch buffer for the mix output — one DMA half-transfer, sized
     * from the configured buffer length; used as the per-track decode
     * scratch by noctilio_process(). */
    noctilio_stereo_f32_t *mix_buf_a;
    /* Resampled staging: one chunk of tape-adjusted track material, used
     * as the resampler output (which must be distinct from its input).
     * Sized for one chunk (buffer_frames). */
    noctilio_stereo_f32_t *mix_buf_b;
    /* Master tape-speed inner render area. Track material is rendered here
     * at the bus-speed-adjusted frame count before the persistent bus
     * resampler reduces it to the requested count. Worst case is
     * 4x (max bus speed) plus the interpolation neighbour and the
     * progress guard. */
    noctilio_stereo_f32_t *bus_tape_buf;
    uint32_t bus_tape_cap;
    /* Independent-pitch staging: raw decoded area for the pitch feed and
     * raw copy area for the bus-pitch feed. The vocoder reads ahead
     * across the call boundary when shifting, so its input and output
     * must be distinct (in-place is only safe at semitones == 0, which
     * bypasses the vocoder entirely). One chunk plus slack covers the
     * tape loop's per-iteration feed; the bus feed runs in hop-sized
     * pieces. Allocated at init, never on the render path. */
    noctilio_stereo_f32_t *pitch_tmp;
    uint32_t pitch_tmp_cap;
} noc_engine_t;

/* ── Tape-speed helpers (src/core/mixer.c) ──────────────────────────────── */

/** Reset a track's tape state (resampler phase + stash). Load/seek/stop. */
void noc_tape_reset(uint8_t track_id);

/** Prefill a spill ring with latency() zeros (the true warmup values).
 * Returns false if the prime does not fit (defensive; the caps above
 * cover the whole +-12 range with margin). */
bool noc_pitch_spill_prime(noctilio_pitch_ctx_t *ctx, noctilio_stereo_f32_t *spill,
                            uint16_t cap, uint16_t *n);

/* ── Independent-pitch helpers ────────────────────────────────────────────
 *
 * Control path only (setters, load/seek/stop, init/shutdown): context
 * create/configure/destroy. The render path only calls
 * noctilio_pitch_process on the live context — never create/configure,
 * because configure() calloc's a 3N-float normaliser scratch (heap on
 * the audio task). Returns NOCTILIO_ERR_NOMEM when a required (re)create
 * fails; the stored semitone value is left untouched on failure. */

/** Sample rate new pitch contexts are created with: engine rate when
 * initialised (the vocoder is rate-agnostic — hop/fft are in samples — so
 * this is documentation-grade), BASE rate before init. */
uint32_t noc_pitch_new_rate(void);

/** (Re)create track t's vocoder at its stored pitch (destroy first).
 * No-op when the stored pitch is 0 (no context needed). */
noctilio_err_t noc_pitch_track_recreate(uint8_t track_id);

/** Destroy track t's vocoder (NULL-safe). Pitch-0 and shutdown path. */
void noc_pitch_track_destroy(uint8_t track_id);

/** (Re)create the master vocoder at the bus's stored unlinked pitch. */
noctilio_err_t noc_bus_pitch_recreate(void);

/** Destroy the master vocoder (NULL-safe). */
void noc_bus_pitch_destroy(void);

/** Apply the master vocoder to dst[0..n) in place (n <= buffer_frames).
 * No-op unless unlinked pitch is non-zero with a live context. Uses
 * pitch_tmp as staging and the spill ring for over-delivery; pads with
 * silence only while short, which is the zero-state warmup (zeros equal
 * the vocoder's own warmup output, so chunking stays bit-identical). */
void noc_bus_pitch_apply(noctilio_stereo_f32_t *dst, uint32_t n);

/** Reset the master-bus tape state. Engine init only. */
void noc_bus_tape_reset(void);

extern noc_engine_t g_noc;

/* ── Completion events (src/core/engine.c) ────────────────────────────────
 *
 * OR one or more NOCTILIO_EVENT_* bits into the sticky mask. No allocation,
 * no lock, no callback — plain store on the audio thread. */
void noc_event_set(uint32_t bits);

/* ── Crossfade engine (src/core/crossfade.c) ────────────────────────────── */

/** Gain for one side of a crossfade: side 0 = fade-out, 1 = fade-in. */
float noc_xfade_gain(uint8_t side, float progress, noctilio_crossfade_curve_t curve);

/** Advance the crossfade clock by `frames`; on completion the from-track
 * is demoted to STOPPED (the rule formerly inline in the render loop). */
void noc_xfade_advance(uint32_t frames);

/* ── Master bus (src/core/bus.c) ──────────────────────────────────────── */

/**
 * Process a stereo buffer through the master bus: EQ cascade, limiter,
 * master gain, master balance. In-place.
 */
void noctilio_bus_process(noctilio_stereo_f32_t *buf, uint32_t frames);

/**
 * (Re)initialise the sample-rate-dependent bus state: the limiter
 * threshold/release coefficients and the EQ design sample rate.
 * Called at engine init, on sample-rate changes, and whenever a bus with
 * different limiter settings is installed via noctilio_bus_set().
 */
void noctilio_bus_audio_reinit(uint32_t sample_rate);

/**
 * Reset the limiter envelope to unity (engine init only).
 */
void noctilio_bus_limiter_reset(void);

#endif /* NOCTILIO_INTERNAL_H */
