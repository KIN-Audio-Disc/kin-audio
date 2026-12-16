/**
 * @file noctilio_playback.h
 * @brief Noctilio engine lifecycle, rendering, tracks, crossfade, master bus.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 *
 * Include via the umbrella: #include "noctilio/noctilio.h"
 */

#ifndef NOCTILIO_PLAYBACK_H
#define NOCTILIO_PLAYBACK_H

#include "noctilio/noctilio_types.h"
#include "noctilio/noctilio_codec.h" /* source-backed load callback/instance */

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Initialise the engine. Call once before any other function.
 *
 * RE-INITIALISATION: calling this on an engine that is ALREADY initialised is
 * defined, not a leak — it performs an implicit noctilio_shutdown() first
 * (every open codec is closed, every track and the whole bus state are reset,
 * the four scratch buffers are freed) and then initialises from scratch. The
 * engine after `init` on a live engine is indistinguishable from one after
 * `shutdown` + `init`: load your tracks again. Rendered audio is bit-identical
 * either way, so a host app may simply re-init on project load
 * (tests/test_reinit.c asserts both halves of that contract).
 *
 * A REJECTED call (NULL config, zero sample rate or zero buffer_frames)
 * returns NOCTILIO_ERR_PARAM and leaves a running engine untouched.
 *
 * @param config  Engine configuration (sample rate, buffer size, etc.)
 * @return NOCTILIO_OK, NOCTILIO_ERR_PARAM for an invalid config (engine left
 *         as it was), or NOCTILIO_ERR_NOMEM if a scratch buffer could not be
 *         allocated (engine left shut down).
 */
noctilio_err_t noctilio_init(const noctilio_config_t *config);

/**
 * Shut down and release all resources: close every open codec, drop track and
 * bus state, free the scratch buffers. Safe to call on a shut-down engine
 * (no-op), and called implicitly by a re-init — see noctilio_init.
 */
void noctilio_shutdown(void);

/**
 * Returns true if the engine has been initialised.
 */
bool noctilio_is_initialised(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  RENDERING
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Render one buffer of audio — the engine's audio entry point.
 *
 * Pulls decoded PCM from every PLAYING/CROSSFADING track through the codec
 * layer, runs each track's chunk through its persistent phase-vocoder
 * context when track pitch != 0.0 (duration-preserving; heard audio trails
 * the source cursor by the vocoder latency, see noctilio_track_set_pitch),
 * then through its persistent tape-speed resampler when track rate != 1.0
 * (output stays @p frames; the decoder consumes proportionally more/fewer
 * input frames), applies each track's volume and balance plus the active
 * crossfade curve, sums the result, resamples the sum through the
 * persistent bus resampler when bus speed != 1.0, runs the persistent
 * master vocoder when unlinked bus pitch != 0.0, and finally runs the
 * master bus (EQ, limiter, master gain, master balance) on the summed
 * buffer.
 *
 * @param out    Output buffer (interleaved stereo F32). Always zero-filled
 *               first, so untouched positions are silent.
 * @param frames Number of stereo frames to render.
 * @return NOCTILIO_OK, NOCTILIO_ERR_STATE if the engine is not initialised,
 *         or NOCTILIO_ERR_PARAM if @p out is NULL. In both error cases
 *         @p out is left silent (when @p out is non-NULL).
 */
noctilio_err_t noctilio_process(noctilio_stereo_f32_t *out, uint32_t frames);

/* ═══════════════════════════════════════════════════════════════════════
 *  COMPLETION EVENTS  (sticky, drainable mask — no callback)
 * ═══════════════════════════════════════════════════════════════════════ */

/** A PLAYING/CROSSFADING track reached the end of its source while rendering. */
#define NOCTILIO_EVENT_TRACK0_EOF     (1u << 0)
#define NOCTILIO_EVENT_TRACK1_EOF     (1u << 1)
/** An active crossfade reached its end while rendering (never on abort). */
#define NOCTILIO_EVENT_CROSSFADE_DONE (1u << 2)

/**
 * Return the accumulated event mask and atomically clear it to zero.
 *
 * Bits are STICKY until drained: the engine sets them on the audio thread
 * (during noctilio_process) and never clears them on a render. A host polls
 * this once per render quantum, immediately after noctilio_process, and acts
 * on the bits it received; a subsequent drain returns zero until a new
 * completion occurs. Consecutive drains therefore cannot double-report an
 * event. No callback is invoked: there is no audio-thread re-entrancy, no
 * allocation and no lock, so this is safe to call from the audio thread.
 * The mask is also cleared by noctilio_init / noctilio_shutdown and by a
 * successful track load, so no event survives a source change.
 *
 * noctilio_crossfade_progress() reads 1.0 both when a fade finished and when
 * no fade is active; NOCTILIO_EVENT_CROSSFADE_DONE is the unambiguous
 * completion signal. Likewise a natural end-of-source and a manual
 * noctilio_track_stop() both demote a track to STOPPED, but only the former
 * raises a track EOF bit.
 *
 * @return The OR of NOCTILIO_EVENT_* bits since the last drain, then zero.
 */
uint32_t noctilio_drain_events(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  TRACK PLAYBACK  (2-track system)
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Load a track from a file path. Codec is auto-detected.
 * @param track_id  0 or 1
 * @param path      Filesystem path (FatFs on device, POSIX on host)
 */
noctilio_err_t noctilio_track_load(uint8_t track_id, const char *path);

/**
 * Load a track from a caller-owned byte source (no path, no stdio, no heap)
 * using the same shared track setup as noctilio_track_load().
 *
 * @param track_id  0 or 1
 * @param instance  Caller-owned decoder instance, alive until the track is
 *                  unloaded, replaced or the engine shuts down
 * @param read       Byte-source callback (short returns allowed; 0 = EOF)
 * @param user       Opaque pointer passed back to @p read
 * @return           NOCTILIO_OK; NOCTILIO_ERR_STATE if the engine is not
 *                   initialised; NOCTILIO_ERR_PARAM for a bad id or NULL
 *                   instance/callback; NOCTILIO_ERR_IO for a callback that
 *                   overruns capacity; NOCTILIO_ERR_CODEC for a non-WAV S16
 *                   stream. MP3 is NOT routed here — use noctilio_mp3_*.
 *
 * The source decoder is forward-only: noctilio_track_seek_ms() returns
 * NOCTILIO_ERR_NOT_IMPLEMENTED on a source-backed track. Everything else
 * (play/pause/resume, volume, rate, pitch, render) is identical to a
 * path-loaded track.
 */
noctilio_err_t noctilio_track_load_source(uint8_t track_id,
                                          noctilio_codec_instance_t *instance,
                                          noctilio_codec_read_fn read, void *user);

/**
 * Start / stop / pause playback on a track.
 * play and seek on a slot with no loaded source return
 * NOCTILIO_ERR_NOT_FOUND; pause on an empty slot returns
 * NOCTILIO_ERR_NOT_FOUND; resume on a track that is not paused returns
 * NOCTILIO_ERR_STATE.
 */
noctilio_err_t noctilio_track_play(uint8_t track_id);
noctilio_err_t noctilio_track_stop(uint8_t track_id);
noctilio_err_t noctilio_track_pause(uint8_t track_id);
noctilio_err_t noctilio_track_resume(uint8_t track_id);

/**
 * Seek to a position in milliseconds.
 */
noctilio_err_t noctilio_track_seek_ms(uint8_t track_id, uint32_t ms);

/**
 * Get current playback position in frames.
 *
 * Counts decoded SOURCE frames (pre-latency). With track pitch engaged the
 * heard audio trails this cursor: the vocoder is a delayed stream whose
 * first latency() outputs are warmup, so output k answers source frame
 * k - latency(). Heard position = position_frames - latency() (clamped
 * at 0); the vocoder latency follows the shift (see
 * noctilio_pitch_latency). With pitch == 0 there is no delay and the
 * cursor is the heard position exactly.
 */
uint32_t noctilio_track_position_frames(uint8_t track_id);

/**
 * Get current playback position in milliseconds.
 */
uint32_t noctilio_track_position_ms(uint8_t track_id);

/**
 * Get track length in frames.
 */
uint32_t noctilio_track_length_frames(uint8_t track_id);

/**
 * Read a snapshot of the track state.
 */
noctilio_err_t noctilio_track_get_state(uint8_t track_id, noctilio_track_t *out);

/* ── Track parameters ─────────────────────────────────────────────────── */

noctilio_err_t noctilio_track_set_volume(uint8_t track_id, float dB);
noctilio_err_t noctilio_track_set_balance(uint8_t track_id, float balance);
/**
 * Tape speed for a track (0.25x .. 4.0x, clamped). REAL: the render path
 * resamples through the track's persistent resampler — rate 2.0 consumes
 * input twice as fast over the same output frame count. Tape semantics:
 * speed and pitch move together. Changing rate mid-stream keeps the
 * resampler phase (no click); load/seek/stop reset it.
 */
noctilio_err_t noctilio_track_set_rate(uint8_t track_id, float rate);
/**
 * Independent track pitch shift, -12.0 .. +12.0 semitones (clamped to the
 * verified vocoder range; non-finite is PARAM). REAL: the decoded chunk
 * runs through the track's persistent streaming phase-vocoder context
 * BEFORE the tape resampler — pitch changes pitch without changing
 * duration (pitch +7 with rate 2.0 transposes twice: vocoder x1.498,
 * tape x2.0 — while consuming input twice as fast). The context persists
 * across noctilio_process calls (phase continuity); a non-zero change
 * via this setter takes effect at the next frame boundary with phases
 * preserved (bounded transient), while load/seek/stop destroy and
 * recreate it (phase reset — a seek never smears the previous content).
 * Setting 0.0 frees the context (back to the direct fast path).
 *
 * LATENCY (design decision, pre-latency cursor): the vocoder delays the
 * stream — output k answers source frame k - latency(), and the first
 * latency() outputs are warmup. noctilio_track_position_frames reports
 * the decoded source cursor WITHOUT compensating (position - latency(),
 * clamped at 0, is the heard position). Silent latency drift between UI
 * and audio would be a bug; this documented pre-latency cursor is the
 * contract — and tests assert it (cursor advances at output rate while
 * the head of the stream is warmup). Use noctilio_track_set_rate for
 * tape-style pitch (speed and pitch move together, no latency).
 */
noctilio_err_t noctilio_track_set_pitch(uint8_t track_id, float semitones);

/* ── Transitions ──────────────────────────────────────────────────────── */

/**
 * Start a crossfade from track A to track B (or vice versa).
 * The active track fades out, the target fades in.
 */
noctilio_err_t noctilio_crossfade_start(uint8_t from_track, uint8_t to_track, uint32_t duration_ms,
                                        noctilio_crossfade_curve_t curve);

/**
 * Get crossfade progress: 0.0 = start, 1.0 = complete.
 */
float noctilio_crossfade_progress(void);

/**
 * Abort an in-progress crossfade.
 */
void noctilio_crossfade_abort(void);

/* ═══════════════════════════════════════════════════════════════════════
 *  MASTER BUS
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Get / set the master bus state. Gains are dB everywhere: gain_dB is
 * -60.0 .. +6.0, the same range noctilio_bus_set_volume clamps to.
 * A get -> read -> set_volume round-trip preserves the value.
 */
noctilio_err_t noctilio_bus_get(noctilio_bus_t *out);
noctilio_err_t noctilio_bus_set(const noctilio_bus_t *bus);

/**
 * Convenience setters for individual bus parameters.
 */
noctilio_err_t noctilio_bus_set_volume(float dB);
noctilio_err_t noctilio_bus_set_balance(float balance);
/**
 * Master tape speed (0.25x .. 4.0x, clamped). REAL: the summed master
 * buffer is resampled through the persistent bus resampler. When linked
 * (the default) the pitch readout follows (speed 2.0 = +12 semitones).
 */
noctilio_err_t noctilio_bus_set_speed(float speed);
/**
 * Linked (default): derives bus speed as 2^(semitones/12) — real tape
 * behaviour, +-24 semitones. Unlinked: independent pitch shift through
 * the persistent master vocoder, -12.0 .. +12.0 semitones (clamped to the
 * verified vocoder range; non-finite is PARAM) — the duration-preserving
 * 1:1 stage runs post-speed on the summed master before EQ/limiter, under
 * the same pre-latency discipline as the track path (the master output
 * trails by the vocoder latency; there is no bus position cursor to
 * compensate). Setting 0.0 unlinked frees the context. Linking abandons
 * the independent shift (tape rules again).
 */
noctilio_err_t noctilio_bus_set_pitch(float semitones);
noctilio_err_t noctilio_bus_set_speed_pitch_linked(bool linked);

/* ── EQ ───────────────────────────────────────────────────────────────── */

noctilio_err_t noctilio_bus_eq_set_band(uint8_t band, float freq_hz, float gain_dB, float q);
noctilio_err_t noctilio_bus_eq_set_preset(uint8_t preset_id);

/* ── Limiter ──────────────────────────────────────────────────────────── */

noctilio_err_t noctilio_bus_limiter_set(float threshold_dB, float release_s);

/* ── Stereo correlation + output metering (audit P3/P4) ─────────────────
 *
 * Running sums of L*R, L^2 and R^2 plus per-channel sample peaks, taken
 * over the POST-bus output — the final samples noctilio_bus_process
 * delivers (after EQ, limiter, master gain and balance), accumulated on
 * every noctilio_bus_process call and therefore on every
 * noctilio_process render. Near-free: one pass of ~6 flops per frame
 * plus two peak compares; no allocation, no locks.
 *
 * Correlation convention: +1.0 = fully correlated (dual mono),
 * -1.0 = fully anti-correlated (L = -R), 0.0 = uncorrelated. Silence
 * (zero energy on either channel) makes the coefficient 0/0, which is
 * reported as 0.0 rather than claimed as anything. No data since the
 * last reset is NOT_FOUND (unknown — never silence), matching the
 * tile-cache convention.
 *
 * Levels: per-channel RMS in dBFS (20*log10(rms); digital silence reads
 * -INFINITY) and sample peak (max |sample| since reset — a sample peak,
 * not an oversampled true peak; named honestly).
 *
 * Reset with noctilio_bus_meter_reset (also called by noctilio_init).
 */

/**
 * Read the running stereo correlation (-1.0 .. +1.0, clamped).
 * Returns NOCTILIO_ERR_NOT_FOUND if no frames accumulated since reset.
 */
noctilio_err_t noctilio_bus_correlation(float *out);

/**
 * Read RMS-dBFS and sample peaks for both channels.
 * Returns NOCTILIO_ERR_NOT_FOUND if no frames accumulated since reset.
 */
noctilio_err_t noctilio_bus_levels(float *rms_db_l, float *rms_db_r,
                                   float *peak_l, float *peak_r);

/**
 * Zero the correlation/level accumulators. Called by noctilio_init;
 * call again any time a fresh measurement window is wanted.
 */
void noctilio_bus_meter_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_PLAYBACK_H */
