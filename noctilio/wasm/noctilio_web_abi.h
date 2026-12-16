/**
 * @file noctilio_web_abi.h
 * @brief Noctilio web ABI — the pinned Stage-A surface for noctilio.wasm.
 *
 * A thin, wasm-friendly wrapper over the existing C DSP
 * ("noctilio/noctilio.h"), the Albatross transport
 * ("noctilio/noctilio_transport.h") and the ping-pong controller
 * ("noctilio/noctilio_pingpong.h"). It adds NO new signal processing and
 * NO second state machine: every entry point below forwards to a public
 * engine/DSP/transport/controller function documented in its own header.
 * The DSP, transport and controller semantics live in src/ and are
 * untouched by this layer.
 *
 * WASM CONTRACT (read before calling from JS):
 *  - All pointers are byte offsets into the module's single exported
 *    linear memory ("memory"). Pass them as uint32_t.
 *  - All audio inside the module is F32 interleaved stereo
 *    (noctilio_stereo_f32_t: L R L R ...). S16 conversion happens ONLY
 *    at the I/O boundary, via nw_s16_to_f32 / nw_f32_to_s16.
 *  - nw_process renders into a fixed internal buffer; fetch its offset
 *    with nw_output_ptr() (capacity: nw_output_capacity() frames).
 *  - A general-purpose scratch region (nw_scratch_ptr/cs) is provided for
 *    staging paths, S16 payloads and meter outputs.
 *  - Every fallible entry returns a noctilio_err_t as int32_t
 *    (NOCTILIO_OK == 0). See "noctilio/noctilio_types.h".
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifndef NOCTILIO_WEB_ABI_H
#define NOCTILIO_WEB_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Fixed buffer geometry ──────────────────────────────────────────── */

/** Render buffer capacity, in stereo frames (32 KiB of F32 stereo). */
#define NOCTILIO_WEB_ABI_MAX_FRAMES 4096u

/** Scratch region size, in bytes (shared staging area). */
#define NOCTILIO_WEB_ABI_SCRATCH_BYTES (256u * 1024u)

/** Longest accepted filesystem path, including the NUL. */
#define NOCTILIO_WEB_ABI_MAX_PATH 1024u

/* ── Lifecycle (wraps noctilio_init / noctilio_shutdown) ────────────── */

/**
 * Initialise the engine: sample_rate in Hz, buffer_frames per chunk,
 * max_tracks 1..2. Returns NOCTILIO_OK / PARAM / NOMEM.
 */
int32_t nw_init(uint32_t sample_rate, uint32_t buffer_frames, uint32_t max_tracks);

/** Shut the engine down and release all resources. */
void nw_shutdown(void);

/** Nonzero while the engine is initialised. */
int32_t nw_is_initialised(void);

/* ── Track transport (wraps noctilio_track_load / noctilio_track_play) ─ */

/**
 * Load a track from a filesystem path. The path is path_len bytes at
 * linear-memory offset path_ptr (need NOT be NUL-terminated by the
 * caller); it is copied and terminated internally. Rejects lengths of 0
 * or >= NOCTILIO_WEB_ABI_MAX_PATH with NOCTILIO_ERR_PARAM.
 *
 * WEB BUILD: the web module links no filesystem (import-free), so the
 * path transport always answers NOCTILIO_ERR_NOT_IMPLEMENTED. Stage PCM
 * with nw_track_load_pcm instead — that is the web transport.
 */
int32_t nw_track_load(uint32_t track_id, uint32_t path_ptr, uint32_t path_len);

/**
 * Load a track from F32 PCM already in linear memory: frames stereo
 * (channels == 2) or mono (channels == 1) frames at byte offset pcm_ptr,
 * recorded at sample_rate Hz. The samples are copied onto the module
 * heap, so the staging area may be reused as soon as this returns.
 * Installs the same track defaults as the file path (0 dB, centre,
 * rate 1.0, pitch 0, cursor at zero) and resets the tape/vocoder phase.
 * Returns NOCTILIO_ERR_STATE when not initialised, NOCTILIO_ERR_PARAM
 * for a bad id, null/empty PCM, a channel count other than 1/2, or a
 * zero sample rate, NOCTILIO_ERR_NOMEM when the heap copy fails.
 */
int32_t nw_track_load_pcm(uint32_t track_id, uint32_t pcm_ptr, uint32_t frames,
                           uint32_t sample_rate, uint32_t channels);

/** Start playback on a loaded track. Returns the engine error code. */
int32_t nw_track_play(uint32_t track_id);

/* ── Render (wraps noctilio_process, output is F32 interleaved stereo) ── */

/**
 * Render `frames` stereo frames into the internal output buffer.
 * Returns NOCTILIO_ERR_PARAM for frames == 0 or frames >
 * NOCTILIO_WEB_ABI_MAX_FRAMES, NOCTILIO_ERR_STATE when the engine is
 * not initialised, else NOCTILIO_OK. Read the samples back from
 * nw_output_ptr() (frames * 2 little-endian float32 values).
 */
int32_t nw_process(uint32_t frames);

/**
 * Drain the engine's sticky completion-event mask and clear it.
 *
 * The web host polls this ONCE after each nw_process (one render quantum),
 * then tests the returned int32 against NOCTILIO_EVENT_TRACK0_EOF (1),
 * NOCTILIO_EVENT_TRACK1_EOF (2) and NOCTILIO_EVENT_CROSSFADE_DONE (4).
 * Consecutive polls with no completion in between return 0. There is no
 * callback and no allocation; this is the only completion signal —
 * nw_transport_tick is a separate clock and noctilio_crossfade_progress()
 * reads 1.0 both when done and when no fade is active.
 */
int32_t nw_events(void);

/** Byte offset of the internal F32 interleaved-stereo output buffer. */
uint32_t nw_output_ptr(void);

/** Capacity of the output buffer, in stereo frames. */
uint32_t nw_output_capacity(void);

/* ── I/O boundary: the ONLY place S16 exists ───────────────────────────
 *
 * Internal processing (nw_process, the bus, the meters) is F32-only,
 * matching the engine rule that S16 conversion happens solely at I/O
 * boundaries (see noctilio_types.h: "S16 conversion happens only at I/O
 * boundaries"). These two wrappers expose the engine's own converters
 * (noctilio_s16_to_f32 / noctilio_f32_to_s16) for staging buffers in and
 * encoded bytes out; the pointers may address the scratch region.
 */

/** Byte offset of the shared scratch region. */
uint32_t nw_scratch_ptr(void);

/** Size of the shared scratch region, in bytes. */
uint32_t nw_scratch_bytes(void);

/** Convert `frames` S16 stereo frames to F32 interleaved stereo. */
void nw_s16_to_f32(uint32_t dst_f32_ptr, uint32_t src_s16_ptr, uint32_t frames);

/** Convert `frames` F32 stereo frames to S16 (clamp + round-half-even). */
void nw_f32_to_s16(uint32_t dst_s16_ptr, uint32_t src_f32_ptr, uint32_t frames);

/* ── Bus + meter readout ─────────────────────────────────────────────── */

/** Master gain in dB (-60 .. +6). Returns the engine error code. */
int32_t nw_bus_set_volume(float gain_dB);

/** Master balance (-1 .. +1). Returns the engine error code. */
int32_t nw_bus_set_balance(float balance);

/** Zero the correlation/level accumulators (also done by nw_init). */
void nw_meter_reset(void);

/**
 * Read the running stereo correlation (-1 .. +1) into the float at
 * linear-memory offset out_f32_ptr. Returns NOCTILIO_ERR_NOT_FOUND when
 * no frames accumulated since reset.
 */
int32_t nw_correlation(uint32_t out_f32_ptr);

/**
 * Read RMS-dBFS (L, R) and sample peaks (L, R) into the four floats at
 * linear-memory offset out_f32x4_ptr. Returns NOCTILIO_ERR_NOT_FOUND
 * when no frames accumulated since reset.
 */
int32_t nw_levels(uint32_t out_f32x4_ptr);

/* ── Albatross transport (int32-only web surface) ───────────────────────
 *
 * One module-level transport value backs every nw_transport_* call. These
 * verbs forward to the pure noctilio_transport_* reducers; the six statuses
 * and their transitions are defined by docs/ALBATROSS.md, not here. Status
 * readback is the numeric noctilio_transport_status_t value: 0 idle,
 * 1 loading, 2 playing, 3 paused, 4 ended, 5 unavailable.
 *
 * Arguments and return values are int32_t only. Time is signed ms with
 * -1 = unknown. A value above INT32_MAX is reported as INT32_MAX (clamped,
 * never wrapped). Mutators return NOCTILIO_OK (0) after forwarding — an
 * illegal transport transition is a no-op, NOT an ABI error. A mutator
 * returns NOCTILIO_ERR_PARAM (2) and leaves the state untouched for
 * nonsense arguments:
 *  - load: release_id < 0, track_no < 1 or > UINT16_MAX, duration_ms < -1
 *    (only -1 means unknown; every other negative duration is refused)
 *  - tick: delta_ms < 0; seek: position_ms < 0
 *  - report_duration: duration_ms < -1
 *  - unavailable: error < 0 or > UINT16_MAX
 * play/pause/stop and init take no arguments and always answer OK. Zero is
 * a legal tick (an explicit no-op) but not a legal track_no. nw_init and
 * nw_shutdown own the audio engine only; they never reset the transport —
 * call nw_transport_init for that.
 *
 * Readbacks never fail. nw_transport_error() answers the transport's own
 * refusal code (state.error), NOT the return code of the last ABI call.
 * Before the first nw_transport_init the static value is already the
 * documented zero state: IDLE, no track, unknown duration, no error.
 */

/** Reset the one transport value to IDLE. Returns NOCTILIO_OK. */
int32_t nw_transport_init(void);

/** Install (release_id, track_no) and move to LOADING. */
int32_t nw_transport_load(int32_t release_id, int32_t track_no, int32_t duration_ms);

/** Legal from LOADING/PAUSED, and from ENDED at position 0. */
int32_t nw_transport_play(void);

/** Legal from PLAYING only. */
int32_t nw_transport_pause(void);

/** Clear to IDLE from any status other than IDLE. */
int32_t nw_transport_stop(void);

/** Advance while PLAYING by delta_ms; -1 is unknown duration, not delta. */
int32_t nw_transport_tick(int32_t delta_ms);

/** Move within the loaded track; a scrub never silently starts audio. */
int32_t nw_transport_seek(int32_t position_ms);

/** Report the element's duration (-1 = unknown) into the transport. */
int32_t nw_transport_report_duration(int32_t duration_ms);

/** Enter UNAVAILABLE with a consumer-defined refusal code. */
int32_t nw_transport_unavailable(int32_t error);

/** Readbacks: status 0..5, has_track 0/1, then the owned track/time/error. */
int32_t nw_transport_status(void);
int32_t nw_transport_has_track(void);
int32_t nw_transport_release_id(void);
int32_t nw_transport_track_no(void);
int32_t nw_transport_position_ms(void);
int32_t nw_transport_duration_ms(void);
int32_t nw_transport_error(void);

/* ── Ping-pong (int32-only web surface) ──────────────────────────────────
 *
 * These four verbs forward to the host-driven controller in
 * noctilio_pingpong.h, whose semantics and limits live in docs/PINGPONG.md.
 * The config is FLATTENED into three scalars: no pointer crosses the ABI.
 * start validates start_track 0..1, fade_ms 0..10000
 * (NOCTILIO_PINGPONG_MAX_FADE_MS) and curve 0..2 (LINEAR, EQUAL_POWER,
 * EXPONENTIAL). Invalid arguments return NOCTILIO_ERR_PARAM (2) as int32
 * and leave controller state untouched; otherwise the engine error code is
 * returned. stop aborts any fade, stops both tracks and returns NOCTILIO_OK
 * (0) — status is read separately with nw_pingpong_status.
 *
 * nw_pingpong_status() answers -1 when inactive, or 0/1 = active with the
 * current (source) track. nw_pingpong_tick() answers the controller's 0/1/2
 * transitions as int32 and MUST be called ONCE after each nw_process():
 *
 * !!! DO NOT CALL nw_events() IN THE SAME QUANTUM WHILE PING-PONG IS ACTIVE. !!!
 * nw_pingpong_tick() is the SOLE consumer of noctilio_drain_events() while
 * active. The engine has ONE sticky event mask; a host that also drains it
 * with nw_events() steals the EOF / CROSSFADE_DONE bits and the hand-off is
 * silently lost. Poll nw_events() only while ping-pong is inactive (status
 * == -1); one drain per quantum, never two.
 */

/** Start/restart ping-pong with a flattened config; PARAM on bad scalars. */
int32_t nw_pingpong_start(int32_t start_track, int32_t fade_ms, int32_t curve);

/** Stop ping-pong (abort fade + stop both tracks); returns NOCTILIO_OK. */
int32_t nw_pingpong_stop(void);

/** -1 inactive; 0/1 = active, current source track. */
int32_t nw_pingpong_status(void);

/** 0/1/2 transitions; call once after nw_process, NEVER with nw_events(). */
int32_t nw_pingpong_tick(void);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_WEB_ABI_H */
