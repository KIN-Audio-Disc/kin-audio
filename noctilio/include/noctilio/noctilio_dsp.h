/**
 * @file noctilio_dsp.h
 * @brief Noctilio DSP primitives — gain, format conversion, FFT, windows,
 * biquads, resampling, pitch/speed. All F32, all from scratch.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 *
 * Include via the umbrella: #include "noctilio/noctilio.h"
 */

#ifndef NOCTILIO_DSP_H
#define NOCTILIO_DSP_H

#include "noctilio/noctilio_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════════════
 *  DSP PRIMITIVES  (all F32, all from scratch)
 * ═══════════════════════════════════════════════════════════════════════ */

/* ── Gain / volume ────────────────────────────────────────────────────── */

/**
 * Scale interleaved stereo buffer by a linear gain value.
 */
void noctilio_gain_stereo_f32(noctilio_stereo_f32_t *buf, uint32_t frames, float gain_linear);

/**
 * Apply per-frame volume ramp (linear interpolation between start/end).
 * Used for click-free muting/unmuting.
 */
void noctilio_gain_ramp_stereo_f32(noctilio_stereo_f32_t *buf, uint32_t frames, float gain_start,
                                   float gain_end);

/**
 * Apply pan law to interleaved stereo buffer.
 * pan: -1.0 (full left) .. 0.0 (center) .. +1.0 (full right)
 * Uses equal-power pan law (constant power across the panorama).
 *
 * This is the correct model for placing a MONO source into the stereo
 * field. For stereo material use noctilio_balance_stereo_f32 instead.
 */
void noctilio_pan_stereo_f32(noctilio_stereo_f32_t *buf, uint32_t frames, float pan);

/**
 * Apply a stereo BALANCE to an interleaved stereo buffer.
 * balance: -1.0 (full left) .. 0.0 (center) .. +1.0 (full right).
 *
 * Balance is the correct control for STEREO material (a pan control on an
 * already-stereo signal is really a balance). The guarantee: unity at
 * centre (a centred stereo signal passes at exactly 0 dB), attenuate-only
 * elsewhere — neither channel is ever boosted. Mono sources use the
 * equal-power noctilio_pan_stereo_f32 instead.
 */
void noctilio_balance_stereo_f32(noctilio_stereo_f32_t *buf, uint32_t frames, float balance);

/**
 * Mix two stereo buffers into a destination: dst[i] = a[i] * g_a + b[i] * g_b
 */
void noctilio_mix_stereo_f32(noctilio_stereo_f32_t *dst, const noctilio_stereo_f32_t *a,
                             float gain_a, const noctilio_stereo_f32_t *b, float gain_b,
                             uint32_t frames);

/* ── Sample format conversion ─────────────────────────────────────────── */

/**
 * Convert interleaved S16 buffer to F32 (scale by 1/32768).
 */
void noctilio_s16_to_f32(noctilio_stereo_f32_t *dst, const noctilio_stereo_s16_t *src,
                         uint32_t frames);

/**
 * Convert interleaved F32 buffer to S16 (clamp to [-1, 32767/32768], scale
 * by 32768, round to nearest with ties to even — the same rule on every
 * SIMD backend, so the encoded bytes are backend-independent).
 */
void noctilio_f32_to_s16(noctilio_stereo_s16_t *dst, const noctilio_stereo_f32_t *src,
                         uint32_t frames);

/* ── FFT (complex, power-of-2 sizes) ─────────────────────────────────── */

typedef struct {
    uint16_t n;     /* FFT size (power of 2) */
    uint8_t log2_n; /* log2(n) */
} noctilio_fft_plan_t;

/**
 * Create an FFT plan for a given size. Returns NULL on failure.
 * Valid sizes: 32 .. 8192 (power of 2).
 */
noctilio_fft_plan_t *noctilio_fft_plan_create(uint16_t n);

/**
 * Destroy an FFT plan.
 */
void noctilio_fft_plan_destroy(noctilio_fft_plan_t *plan);

/**
 * In-place forward FFT. Input/output: interleaved [re, im, re, im, ...].
 * Length = 2 * plan->n floats.
 */
void noctilio_fft_forward(noctilio_fft_plan_t *plan, float *data);

/**
 * In-place inverse FFT. Input/output: interleaved [re, im, re, im, ...].
 * Output is scaled by 1/N.
 */
void noctilio_fft_inverse(noctilio_fft_plan_t *plan, float *data);

/* ── Real FFT (packed, power-of-2 sizes) ─────────────────────────────────
 *
 * The tile engine analyses REAL input, so a full complex transform wastes
 * half its butterflies on a conjugate-symmetric answer. The packed
 * transform runs the existing radix-2 complex kernel at size N/2 and
 * recovers the real spectrum with a split pass (audit P1).
 *
 * OUTPUT LAYOUT (exact — this is the contract; read it before calling):
 *
 *   out holds exactly N/2+1 complex bins in interleaved [re, im] order:
 *   out[2*k] / out[2*k+1] is bin k, for k = 0 .. N/2 — N+2 floats total.
 *   Bins 0 (DC) and N/2 (Nyquist) are purely real: their imaginary parts
 *   are written as +0.0f. Bins N/2+1 .. N-1 of the full complex spectrum
 *   are NOT stored: for real input they are conjugates of bins
 *   1 .. N/2-1, so they carry no new information.
 *
 *   The buffer holds exactly N+2 floats: no more, no less. (A previous
 *   rfft in this repo promised N+2 and wrote 2N — this one writes N+2.)
 */

typedef struct {
    uint16_t n;     /* real FFT size, N (power of 2) */
    uint8_t log2_n; /* log2(N) */
    uint8_t pad;
} noctilio_rfft_plan_t;

/**
 * Create a real-FFT plan for N real inputs. Returns NULL on failure.
 * Valid sizes: 32 .. 8192 (power of 2). Owns a half-size (N/2) complex
 * plan plus the N/2+1 split twiddles; all allocated HERE, never per call.
 */
noctilio_rfft_plan_t *noctilio_rfft_plan_create(uint16_t n);

/**
 * Destroy a real-FFT plan (also destroys the owned half-size plan).
 */
void noctilio_rfft_plan_destroy(noctilio_rfft_plan_t *plan);

/**
 * Borrow the owned half-size (N/2) complex plan, e.g. to run the packed
 * half-transform directly. Owned by @p plan: do NOT destroy it, and do
 * not use it after @p plan is destroyed.
 */
noctilio_fft_plan_t *noctilio_rfft_half_plan(noctilio_rfft_plan_t *plan);

/**
 * Forward real FFT: N real inputs -> N/2+1 complex bins (see layout above).
 *
 * @param plan  Real plan for size N.
 * @param in    N real input floats.
 * @param work  Caller scratch: exactly N floats (N/2 complex), holds the
 *                packed half-transform. Must not alias @p in or @p out.
 * @param out   Output: exactly N+2 floats (see OUTPUT LAYOUT above).
 *                Must not alias @p in or @p work.
 *
 * No allocation; pure F32 arithmetic (split twiddles are precomputed).
 */
void noctilio_rfft_forward(noctilio_rfft_plan_t *plan, const float *in,
                           float *work, float *out);

/**
 * Split pass only: recover the N/2+1 real spectrum from a half-size
 * complex spectrum. @p a holds N/2 complex bins (2*(N/2) floats, e.g. the
 * output of noctilio_fft_forward on the borrowed half plan over packed
 * real input); @p out receives the N+2-float layout documented above.
 * @p a and @p out must not alias. This is the exact routine
 * noctilio_rfft_forward calls after the half-transform, exposed so the
 * STFT column kernel can fuse windowing+packing into @p a without a
 * second copy while sharing the arithmetic (not a restatement of it).
 */
void noctilio_rfft_split(noctilio_rfft_plan_t *plan, const float *a,
                         float *out);

/* ── Window functions ─────────────────────────────────────────────────── */

/**
 * Generate a window function into the provided buffer.
 * @param type   Window type
 * @param buf    Output buffer (length = n floats)
 * @param n      Window length
 */
void noctilio_window_generate(noctilio_window_type_t type, float *buf, uint16_t n);

/**
 * Generate a PERIODIC window function into the provided buffer.
 *
 * Same shapes as noctilio_window_generate, but sampled at x = i/n instead
 * of x = i/(n-1): the endpoint is implied (w[n] == w[0]) rather than stored.
 * Periodic windows are what overlap-add resynthesis needs — consecutive
 * frames then sum flat (periodic Hann at hop n/4 sums to exactly 2.0) —
 * while the SYMMETRIC variant above is what the spectro tile engine uses.
 * The two functions are deliberately independent implementations so the
 * spectro golden tile cannot be affected by vocoder work.
 *
 * @param type   Window type
 * @param buf    Output buffer (length = n floats)
 * @param n      Window length
 */
void noctilio_window_generate_periodic(noctilio_window_type_t type, float *buf, uint16_t n);

/* ── Biquad filter ────────────────────────────────────────────────────── */

typedef struct {
    float b0, b1, b2; /* numerator coefficients */
    float a1, a2;     /* denominator coefficients (a0 = 1.0) */
    float z1, z2;     /* state (delay elements) — per channel */
    float z1_r, z2_r; /* state for right channel (stereo) */
} noctilio_biquad_t;

/**
 * Biquad filter types for noctilio_biquad_design. Values match the
 * long-standing 0..6 convention (type-only addition; the implementation
 * takes the same values).
 */
typedef enum {
    NOCTILIO_BIQUAD_LPF = 0,
    NOCTILIO_BIQUAD_HPF,
    NOCTILIO_BIQUAD_BPF,
    NOCTILIO_BIQUAD_NOTCH,
    NOCTILIO_BIQUAD_PEAK,
    NOCTILIO_BIQUAD_LOWSHELF,
    NOCTILIO_BIQUAD_HIGHSHELF,
} noctilio_biquad_type_t;

/**
 * Zero the filter state.
 */
void noctilio_biquad_reset(noctilio_biquad_t *f);

/**
 * Design a biquad filter by type.
 * @param type   0=LPF, 1=HPF, 2=BPF, 3=Notch, 4=PeakEQ, 5=LowShelf, 6=HighShelf
 *               (see noctilio_biquad_type_t)
 * @param freq   Centre/corner frequency in Hz
 * @param q      Quality factor (0.1 .. 10.0)
 * @param gain_db Gain in dB (for peaking/shelf filters)
 * @param sr     Sample rate in Hz
 */
void noctilio_biquad_design(noctilio_biquad_t *f, uint8_t type, float freq, float q, float gain_db,
                            float sr);

/**
 * Process a stereo interleaved buffer through the biquad (in-place).
 */
void noctilio_biquad_process_stereo(noctilio_biquad_t *f, noctilio_stereo_f32_t *buf,
                                    uint32_t frames);

/* ── Resampler ────────────────────────────────────────────────────────── */

typedef struct {
    float ratio;    /* output_rate / input_rate */
    float position; /* read position of the NEXT output, relative to the
                       next call's input buffer (in + in_consumed) */
    /* Two trailing input frames from the previous call, each L/R. Index
     * [1] is frame -1 and [0] is frame -2 relative to the next call's
     * input, so an interpolation that straddles a chunk boundary can
     * finish with the correct neighbour instead of holding the last
     * frame. Pure fixed-size F32 state, copied by value; no allocation. */
    noctilio_stereo_f32_t boundary[2];
    /* Legacy hold-tail mode: the final frame of a feed doubles as its own
     * right neighbour. The engine's persistent tape resamplers set this
     * to keep their established per-buffer output counts; zeroed state
     * (the default) is the bit-identical streaming mode. */
    bool hold_tail;
} noctilio_resampler_t;

/**
 * Streaming linear-interpolation resampler (from scratch, allocation-free).
 *
 * Reads @p in_frames frames from @p in and writes up to @p out_capacity
 * stereo frames to @p out (the output buffer must be distinct from the
 * input — the output may be larger than the input when ratio < 1).
 *
 * @p res is persistent fixed-size state: the fractional read position
 * AND the last two input frames (L/R) survive every call. A feed split at
 * any frame boundary therefore produces the exact same bytes as one
 * unsplit render — including a split in the middle of a fractional tap,
 * where the old hold-last-frame branch used to differ.
 *
 * @param res          Resampler state (ratio, phase, two boundary frames)
 * @param in           Input buffer (const, never modified)
 * @param in_frames    Input frame count
 * @param out          Output buffer (caller-allocated)
 * @param out_capacity Capacity of @p out in stereo frames
 * @param out_frames   Output frame count written (never exceeds capacity)
 * @param in_consumed  Input frames fully consumed. The NEXT call's @p in
 *                      must start at this call's @p in + *in_consumed;
 *                      a short output buffer therefore leaves an explicit,
 *                      detectable remainder instead of dropping input.
 *
 * When the feed runs out, all @p in_frames are consumed and the trailing
 * two frames are cached in @p res for the next contiguous buffer, so the
 * caller never has to re-feed them. When the OUTPUT fills first,
 * *in_consumed < in_frames and only the remainder is re-fed.
 */
void noctilio_resample_linear(noctilio_resampler_t *res, const noctilio_stereo_f32_t *in,
                              uint32_t in_frames, noctilio_stereo_f32_t *out, uint32_t out_capacity,
                              uint32_t *out_frames, uint32_t *in_consumed);

/* ── Pitch / speed ──────────────────────────────────────────────────────
 *
 * INDEPENDENT pitch shift is a streaming overlap-add phase vocoder
 * (see src/dsp/pitch.c): a time STRETCH by S = 2^(semitones/12) followed
 * by a linear VARISPEED resample by S. The stretch preserves pitch and
 * multiplies duration by S; the resample multiplies pitch by S and
 * restores the duration. Net: same duration, pitch x S. Stretch keeps
 * every bin's energy at its own frequency (OLA-exact levels); the
 * resample does the transposition exactly. The one-shot
 * noctilio_pitch_shift below is a thin delay-compensated wrapper over
 * the context API. The context API is the real interface — it carries
 * look-ahead history across buffers, so arbitrary chunk sizes (including
 * sub-hop chunks) produce bit-identical output to whole-buffer
 * processing.
 *
 * Streaming model (all F32, no heap after create, deterministic):
 *   - analysis hop Ha is fixed at fft_size/4 (75% overlap); synthesis hop
 *     Hs = round(Ha*S) (integer). WOLA at any hop sums exactly via the
 *     precomputed per-position normaliser, so stationary tones pass at
 *     unity through the stretch.
 *   - the ACHIEVED ratio is Sa = Hs/Ha (see noctilio_pitch_ratio),
 *     within 0.1% of requested — hop quantisation, stated honestly.
 *     Duration is exact (stretch x Sa, resample / Sa).
 *   - latency is CONSTANT per configuration: noctilio_pitch_latency()
 *     == fft_size - Hs (+1 when shifting, for the resampler holdback;
 *     1536 at the 2048 default with no shift; 1025 at +12). It depends
 *     on the shift (Hs does) — the accessor always reports the current
 *     value. To drain the tail, feed latency() extra zero frames and
 *     read the output. in_frames == 0 is a valid drain-only call.
 *   - out_frames may be less than in_frames on a call (warmup, or the
 *     resampler holding back one stretch sample); the CONCATENATED
 *     outputs of successive calls form the exact 1:1 stream.
 *   - default fft_size 2048 at 48 kHz: 42.7 ms window (23.4 Hz bins),
 *     10.7 ms analysis hop. Larger FFTs resolve low pitch better;
 *     smaller ones track transients better.
 *   - a semitone change via configure() recomputes Hs, the normaliser
 *     and the latency, and resets the resampler phase; accumulated
 *     synthesis phases are kept, so the change stays bounded.
 *
 * Composition in noctilio_speed_pitch: pitch FIRST (vocoder,
 * duration-preserving, same frame count) THEN speed (linear resample,
 * the tape step). Cost is the sum: ~2 FFTs per analysis hop per channel
 * plus two linear passes. Pitch-first keeps the vocoder on the nominal
 * time scale.
 */

/**
 * Opaque streaming pitch-shift context. All state (plans, rings, OLA
 * accumulator, per-bin phase arrays, scratch) is allocated here at
 * create-time; process() never allocates.
 */
typedef struct noctilio_pitch_ctx noctilio_pitch_ctx_t;

/**
 * Create a streaming pitch-shift context.
 *
 * @param sample_rate  e.g. 48000 (validated 8000..192000; stored for
 *                       documentation — the algorithm itself is
 *                       rate-agnostic, hop/fft are in samples).
 * @param fft_size     0 for the default (2048), else one of
 *                       512/1024/2048/4096/8192.
 * @param semitones    Initial shift, -24..+24 (must be finite).
 * @return Context, or NULL on bad arguments / allocation failure.
 */
noctilio_pitch_ctx_t *noctilio_pitch_create(uint32_t sample_rate, uint16_t fft_size,
                                            float semitones);

/**
 * Destroy a context created by noctilio_pitch_create (NULL-safe).
 */
void noctilio_pitch_destroy(noctilio_pitch_ctx_t *ctx);

/**
 * Change the shift live. Takes effect at the next frame boundary;
 * accumulated synthesis phases are preserved (bounded transient).
 * @return NOCTILIO_OK, or NOCTILIO_ERR_PARAM for out-of-range shift.
 */
noctilio_err_t noctilio_pitch_configure(noctilio_pitch_ctx_t *ctx, float semitones);

/**
 * Push interleaved stereo through the vocoder. In-place safe ONLY when
 * semitones == 0 (direct passthrough path reads input i before writing
 * output i); with a shift active @p out must not alias @p in (the
 * resampler reads ahead across the call boundary).
 *
 * Any chunk size works, including 0 (drain-only) and sub-hop: leftover
 * phase stays buffered for the next call, so chunked processing is
 * bit-identical to whole-buffer processing.
 *
 * @param ctx          Context
 * @param in           Input frames (const, never modified; may be NULL
 *                       when in_frames == 0)
 * @param in_frames    Input frame count (any value, incl. 0)
 * @param out          Output buffer (caller-allocated; may be NULL when
 *                       out_capacity == 0)
 * @param out_capacity Capacity of @p out in stereo frames; must be >=
 *                       @p in_frames, else NOCTILIO_ERR_PARAM and no state
 *                       is touched. Over a whole stream the total output
 *                       is within a few frames of the total input (see
 *                       below); size per-call output as in_frames plus a
 *                       few frames of slack when shifting.
 * @param out_frames   Frames written. MAY BE LESS than @p in_frames:
 *                       early-stream calls are still filling the FIFO
 *                       (warmup), steady-state calls deliver what they
 *                       consumed within resampler rounding, and the tail
 *                       is drained by feeding latency() extra zeros (or
 *                       by drain-only calls). The CONCATENATED outputs of
 *                       successive calls form the exact stream; total
 *                       length matches total input up to a bounded
 *                       rounding remainder (< Hs + 2 frames).
 */
noctilio_err_t noctilio_pitch_process(noctilio_pitch_ctx_t *ctx,
                                       const noctilio_stereo_f32_t *in, uint32_t in_frames,
                                       noctilio_stereo_f32_t *out, uint32_t out_capacity,
                                       uint32_t *out_frames);

/**
 * Constant-per-configuration stream latency in stereo frames:
 * fft_size - Hs (+1 when shifting, for the resampler holdback; 1536 at
 * the 2048 default with no shift; 1025 at +12). Output frame k
 * corresponds to input frame k - latency(); the first latency() outputs
 * are zero-state warmup.
 */
uint32_t noctilio_pitch_latency(const noctilio_pitch_ctx_t *ctx);

/** FFT size the context was created with (2048 when 0 was passed). */
uint16_t noctilio_pitch_fft_size(const noctilio_pitch_ctx_t *ctx);

/** Analysis hop in frames (always fft_size/4). */
uint16_t noctilio_pitch_hop(const noctilio_pitch_ctx_t *ctx);

/**
 * Achieved pitch ratio Sa = Hs/Ha (see model notes above): what the
 * pitch and duration actually follow. Within 0.1% of
 * 2^(semitones/12); exactly 1.0 when semitones == 0.
 */
float noctilio_pitch_ratio(const noctilio_pitch_ctx_t *ctx);

/**
 * Apply tape-style speed change (pitch follows rate).
 * Resamples @p in by @p rate into @p out (separate buffers — the output
 * may be larger than the input when rate < 1.0).
 */
void noctilio_speed_tape(const noctilio_stereo_f32_t *in, uint32_t in_frames,
                         noctilio_stereo_f32_t *out, uint32_t out_capacity, uint32_t *out_frames,
                         float rate);

/**
 * Apply independent pitch shift (time-preserving) — one-shot convenience
 * over the streaming context API (create with fft_size 0, push the whole
 * buffer, destroy). The streaming latency applies: the first
 * fft_size - fft_size/4 outputs are zero-state warmup and the response to
 * the last latency() inputs stays buffered (feed extra zeros to drain).
 *
 * @param buf        Buffer to shift (in-place; temporarily holds the
 *                     warmup transient at its head — measure pitch on the
 *                     steady region past the first fft_size frames).
 * @param frames     In: current frame count. Out: unchanged (1:1).
 * @param semitones  Shift in semitones, -24..+24; 0 is a no-op returning
 *                     OK with @p buf untouched.
 * @return NOCTILIO_OK on success (including semitones == 0),
 *         NOCTILIO_ERR_PARAM for NULL frames / out-of-range shift /
 *         non-finite shift, NOCTILIO_ERR_NOMEM if the context or the
 *         staging buffer cannot be allocated.
 */
noctilio_err_t noctilio_pitch_shift(noctilio_stereo_f32_t *buf, uint32_t *frames, float semitones);

/**
 * Combined speed + pitch (independent).
 * Speed changes duration (tape resample); pitch shifts without affecting
 * duration (phase vocoder). Composition order: pitch FIRST, then speed —
 * the vocoder runs on the nominal time scale and the linear resample
 * follows. Cost is the sum of both stages.
 *
 * @param in           Input frames (const, never modified)
 * @param in_frames    Input frame count
 * @param out          Output buffer (caller-allocated, distinct from @p in:
 *                       the speed stage may produce MORE frames than the
 *                       input holds when speed < 1)
 * @param out_capacity Capacity of @p out in stereo frames; must hold
 *                       ceil(in_frames / speed) when speed < 1, else
 *                       NOCTILIO_ERR_PARAM and nothing is written.
 * @param out_frames   Frames written
 * @param speed        Tape rate, > 0 (1.0 = unchanged duration)
 * @param pitch_semitones Independent shift, -24..+24 (0 = speed only)
 */
noctilio_err_t noctilio_speed_pitch(const noctilio_stereo_f32_t *in, uint32_t in_frames,
                                    noctilio_stereo_f32_t *out, uint32_t out_capacity,
                                    uint32_t *out_frames, float speed, float pitch_semitones);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_DSP_H */
