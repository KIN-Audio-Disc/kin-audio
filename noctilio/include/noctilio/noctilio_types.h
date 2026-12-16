/**
 * @file noctilio_types.h
 * @brief Core types for the Noctilio sound engine.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 * Written from scratch. No third-party dependencies.
 */

#ifndef NOCTILIO_TYPES_H
#define NOCTILIO_TYPES_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Limits ───────────────────────────────────────────────────────────── */

#define NOCTILIO_MAX_TRACKS         2
#define NOCTILIO_MAX_EQ_BANDS       6
#define NOCTILIO_MAX_SAMPLE_RATE    192000u
#define NOCTILIO_BASE_SAMPLE_RATE   48000u

/* ── Sample format ────────────────────────────────────────────────────── */

/**
 * Stereo frame — interleaved L/R float32.
 * All internal processing uses this format.
 * S16 conversion happens only at I/O boundaries.
 */
typedef struct {
    float left;
    float right;
} noctilio_stereo_f32_t;

/**
 * Stereo frame — interleaved L/R int16.
 * Used at codec input/output boundaries only.
 */
typedef struct {
    int16_t left;
    int16_t right;
} noctilio_stereo_s16_t;

/* ── Window functions ─────────────────────────────────────────────────── */

typedef enum {
    NOCTILIO_WINDOW_RECTANGULAR = 0,
    NOCTILIO_WINDOW_HANN,
    NOCTILIO_WINDOW_HAMMING,
    NOCTILIO_WINDOW_BLACKMAN,
    NOCTILIO_WINDOW_BLACKMAN_HARRIS,
    NOCTILIO_WINDOW_KAISER,
} noctilio_window_type_t;

/* ── Track / decoder ──────────────────────────────────────────────────── */

/* noctilio_track_t is a VALUE type: a snapshot a caller may copy, store,
 * and compare. Engine-owned state (the open codec handle) lives in a
 * private per-track record inside the mixer, never in this struct. */

typedef enum {
    NOCTILIO_CODEC_NONE = 0,
    NOCTILIO_CODEC_MP3,
    NOCTILIO_CODEC_FLAC,
    NOCTILIO_CODEC_OPUS,
    NOCTILIO_CODEC_WAV,
} noctilio_codec_type_t;

typedef enum {
    NOCTILIO_TRACK_STOPPED = 0,
    NOCTILIO_TRACK_PLAYING,
    NOCTILIO_TRACK_PAUSED,
    NOCTILIO_TRACK_CROSSFADING,
} noctilio_track_state_t;

typedef struct {
    noctilio_track_state_t state;
    noctilio_codec_type_t  codec;

    uint32_t sample_rate;
    uint8_t  channels;           /* 1 = mono (upmixed to stereo), 2 = stereo */
    uint32_t length_frames;      /* total frames in decoded stream */
    uint32_t position_frames;    /* current playback position */

    float    volume_dB;          /* -60.0 .. +6.0 */
    /* Stereo BALANCE, -1.0 (L) .. +1.0 (R). For a mono source this acts
     * as a pan position (equal-power placement); for stereo it is balance:
     * unity at centre, attenuate-only, never boosts. */
    float    balance;
    /* Tape speed: playback speed multiplier, 0.25x .. 4.0x. REAL — the
     * render path resamples the decoded chunk through the track's
     * persistent resampler, so rate 2.0 consumes input twice as fast.
     * Tape semantics: speed and pitch move together. */
    float    rate;
    /* Independent pitch shift, -12.0 .. +12.0 semitones (clamped — the
     * verified vocoder range; 0.0 bypasses the vocoder entirely). REAL:
     * the decoded chunk runs through the track's persistent phase-vocoder
     * context BEFORE the tape resampler, so pitch changes pitch without
     * changing duration while `rate` still changes both. position_frames
     * counts decoded source frames (pre-latency): the heard audio trails
     * the reported position by the vocoder latency, latency() frames.
     * Phase resets on load/seek/stop. Use `rate` for tape-style pitch. */
    float    pitch_semitones;
} noctilio_track_t;

/* ── Mixer / bus ──────────────────────────────────────────────────────── */

typedef enum {
    NOCTILIO_CROSSFADE_LINEAR = 0,
    NOCTILIO_CROSSFADE_EQUAL_POWER,
    NOCTILIO_CROSSFADE_EXPONENTIAL,
} noctilio_crossfade_curve_t;

typedef struct {
    float gain_dB;               /* master gain, -60.0 .. +6.0 dB */
    /* Stereo BALANCE, -1.0 .. +1.0. For a mono source this acts as a pan
     * position (equal-power placement); for stereo it is balance: unity
     * at centre, attenuate-only, never boosts. */
    float balance;
    /* Master tape speed, 0.25x .. 4.0x. REAL — the summed master buffer is
     * resampled through the persistent bus resampler, honouring
     * speed_pitch_linked. Tape semantics: speed and pitch move together. */
    float speed;
    /* Global pitch shift. Linked (the default): derives tape speed (pitch
     * and speed move together, +-24 semitones). Unlinked: independent
     * pitch shift through the persistent master vocoder, -12.0 .. +12.0
     * semitones (clamped — the verified vocoder range), applied 1:1
     * post-speed on the summed master before EQ/limiter (same delayed-
     * stream latency discipline as the track path). */
    float pitch_semitones;
    bool  speed_pitch_linked;   /* tape mode: speed and pitch move together */

    /* EQ — 6 biquad bands */
    struct {
        float freq_hz;
        float gain_dB;
        float q;
        bool  active;
    } eq[NOCTILIO_MAX_EQ_BANDS];

    /* Limiter */
    float limiter_threshold_dB;
    float limiter_release_s;
} noctilio_bus_t;

/* ── Engine config ────────────────────────────────────────────────────── */

typedef struct {
    uint32_t sample_rate;               /* 48000 or 192000 */
    uint16_t buffer_frames;             /* per DMA half-transfer (e.g. 128) */
    uint8_t  max_tracks;                /* 1 or 2 */
} noctilio_config_t;

/* ── Metadata ─────────────────────────────────────────────────────────── */

typedef struct {
    char     title[64];
    char     artist[64];
    char     album[64];
    uint32_t duration_ms;
    uint32_t bpm;               /* 0 = unknown */
    /* Stream format, parsed from the file — never invented. sample_rate
     * is 32-bit so 88.2/96/192 kHz content is reported truthfully. */
    uint32_t sample_rate;
    uint8_t  channels;
    uint8_t  bit_depth;         /* 0 for lossy */
    uint8_t  genre_id;
    uint32_t trim_start_ms;
    uint32_t trim_end_ms;       /* 0 = full track */
    uint32_t frames;            /* total frames in the decoded stream */
} noctilio_meta_t;

/* ── Error codes ──────────────────────────────────────────────────────── */

typedef enum {
    NOCTILIO_OK = 0,
    NOCTILIO_ERR_NOMEM,          /* allocation failure */
    NOCTILIO_ERR_PARAM,          /* bad argument value (out of range, NULL, bad id) */
    NOCTILIO_ERR_STATE,          /* engine not initialised, or wrong lifecycle state for the call */
    NOCTILIO_ERR_CODEC,          /* codec open/decode failure */
    NOCTILIO_ERR_IO,             /* file / stream I/O failure */
    NOCTILIO_ERR_NOT_FOUND,      /* unknown or absent: evicted tile, unloaded track */
    NOCTILIO_ERR_NOT_IMPLEMENTED,  /* deliberately not yet implemented */

    /* Static-arena refusals (noctilio_arena.h). Distinct codes rather than a
     * shared PARAM because each one names a different caller mistake and a
     * different fix: size the buffer, align it, or stop overlapping the
     * engine. Appended, so every pre-existing value is unchanged. */
    NOCTILIO_ERR_ARENA_MISALIGNED, /* base is not NOCTILIO_ARENA_ALIGN-aligned */
    NOCTILIO_ERR_ARENA_OVERLAP,    /* arena range intersects the engine state */
    NOCTILIO_ERR_ARENA_TOO_SMALL,  /* bytes < noctilio_arena_bytes(config) */

    /* Appended AFTER every pre-existing code, never inserted: consumers pin
     * these numeric values, so renumbering would silently change them.
     * EOF is a named status rather than a zero frame count — a read that
     * cannot fill the request still hands back the frames it did decode
     * (miniaudio MA_AT_END precedent; cf. noctilio_mp3.h's truncated/clean
     * EOF statuses). */
    NOCTILIO_ERR_EOF,              /* end of stream; *decoded may be > 0 */
} noctilio_err_t;

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_TYPES_H */
