/**
 * @file pitch.c
 * @brief Noctilio independent pitch shifter — streaming overlap-add phase
 * vocoder, from scratch.
 *
 * Pitch changes, duration does not (the tape resampler in resample.c does
 * the opposite: speed and pitch move together).
 *
 * Architecture: phase-vocoder TIME STRETCH by S followed by a linear
 * VARISPEED resample by S (S = 2^(semitones/12)). The stretch preserves
 * pitch and multiplies duration by S; the resample multiplies pitch by S
 * and divides duration by S. Net: same duration, pitch x S.
 *
 * This decomposition is what makes the levels exact. An earlier revision
 * warped the spectrum directly (synthesis bin j reading analysis bin j/r
 * with a rotated phase); that is fundamentally broken for pure tones:
 * Hann's sign-alternating +-1 sidelobes get densely resampled and cancel
 * the peak (measured: an exact-bin tone warped +7 semitones sums to ~0.05
 * instead of 0.9), and bins sitting off their own centre frequency are
 * OLA-inconsistent across frames (measured 10x level collapse). Stretch
 * keeps every bin's energy at its own frequency (OLA-exact by
 * construction) and the resample does the transposition exactly.
 *
 * Stretch (classic Dolson vocoder, one per stereo channel with independent
 * phase state):
 *
 *   1. Periodic Hann analysis window (analysis hop Ha = N/4, 75% overlap),
 *      packed real FFT (noctilio_rfft_forward).
 *   2. Per-bin true-frequency estimation: measured phase minus the
 *      expected bin advance (pi*k/2 at hop N/4), wrapped to [-pi, pi],
 *      divided by the hop, added to the bin centre. The estimate is only
 *      unambiguous within +-SR/(2*Ha) (+-46.9 Hz) of a bin centre, so a
 *      frequency is only ever trusted from a GENUINE local peak (a true
 *      peak means the tone is within half a bin — inside the capture
 *      range). Skirt bins report aliased frequencies; bins at the +-pi
 *      branch cut flicker frame to frame on float noise. Both are
 *      excluded from anchoring anyone's frequency (prominence +
 *      branch-cut guards). Magnitudes pass through UNCHANGED (no warping,
 *      no ownership bookkeeping) — each bin keeps its own energy and its
 *      own analysis-relative phase, so clusters sum exactly as analysed.
 *   3. Synthesis hop Hs = round(Ha*S) (integer; the achieved ratio is
 *      Sa = Hs/Ha, within 0.1% of requested — see noctilio_pitch_ratio).
 *      Phase advance tru*Hs per synthesis frame keeps every bin
 *      OLA-consistent. Overlap-add with a per-position window-square
 *      normaliser recomputed for Hs (exact for stationary signals).
 *   4. The resample stage (persistent holdback-1 linear interpolator,
 *      rate Sa) restores the duration. Holdback keeps chunked processing
 *      bit-identical to whole-buffer processing.
 *   5. DC and Nyquist stay purely real (no DC injection by construction).
 *      semitones == 0 (Sa == 1, Hs == Ha) bypasses the resampler and
 *      reconstructs bit-near-perfectly.
 *
 * State (rings, OLA accumulator, per-bin phase arrays, fifos, resampler,
 * plans, scratch) is all allocated in noctilio_pitch_create and owned by
 * the context: process() performs no allocation. All arithmetic is F32;
 * given the same input and the same parameter sequence the output is
 * bit-identical (consumption is sample-serial and frame work only happens
 * on hop boundaries at the same global positions; the resampler carries
 * its hold sample across calls).
 *
 * Latency is constant per configuration: (N - Hs) samples, plus one for
 * the resampler holdback when shifting (1536 with no shift; 1025 at +12).
 * A semitone change recomputes Hs, the normaliser and the latency. To
 * drain the tail, feed latency() extra zero frames and read the output.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define NOC_PITCH_DEFAULT_FFT 2048u
#define NOC_PITCH_MIN_FFT 512u
#define NOC_PITCH_MAX_FFT 8192u
#define NOC_PITCH_MAX_SEMI 24.0f
#define NOC_PITCH_TWO_PI 6.28318530717958647692f
#define NOC_PITCH_HALF_PI 1.57079632679489661923f

struct noctilio_pitch_ctx {
    uint32_t sample_rate;
    uint16_t n;     /* fft size */
    uint16_t hop;   /* analysis hop Ha = n/4 (fixed) */
    uint16_t hs;    /* synthesis hop Hs = round(Ha*S) (integer, <= n) */
    uint16_t nbins; /* n/2+1 */
    float semitones;
    float ratio; /* requested 2^(semitones/12) */
    float sa;    /* achieved stretch Sa = Hs/Ha (what pitch actually is) */
    float binw;  /* 2*pi/n: bin centre in rad/sample */
    float inv_hop;

    noctilio_rfft_plan_t *rfwd; /* forward packed real plan (size N) */
    noctilio_fft_plan_t *pinv;  /* full complex plan for the inverse (size N) */

    float *window; /* N periodic Hann taps */
    float *norm;   /* N-entry normaliser (first Hs used; recomputed per Hs) */

    /* Per-channel (0 = left, 1 = right) streaming state. */
    float *hist[2]; /* N circular input rings (zeroed at init) */
    float *acc[2];  /* N OLA accumulators (zeroed at init) */
    float *prev[2]; /* nbins previous analysis phases */
    float *syn[2];  /* nbins accumulated synthesis phases */
    float *mprev[2]; /* nbins previous magnitudes (transient detector) */
    float *fifo[2]; /* pending stretch outputs (samples, per channel) */
    uint32_t fifo_n;
    uint32_t fifo_cap;

    /* Persistent varispeed resampler (stretch -> final, rate Sa). */
    float rs_pos;   /* fractional position in stretch samples from hold */
    float hold[2];  /* last consumed stretch sample per channel */
    int hold_valid; /* false until the first stretch sample arrives */

    /* Shared scratch (channels run sequentially through the same core). */
    float *frame; /* N windowed real input */
    float *work;  /* N packed half-transform scratch */
    float *spec;  /* N+2 packed spectrum */
    float *mag;   /* nbins magnitudes */
    float *pha;   /* nbins analysis phases */
    float *tru;   /* nbins true frequencies (rad/sample) */
    float *cspec; /* 2N full complex spectrum for the inverse */

    uint32_t head;    /* hist write position (== index of oldest sample) */
    uint32_t since;   /* input samples consumed since the last frame */
    uint64_t nframes; /* analysis frames completed (first-frame seeding) */
    /* Total input samples consumed over the stream lifetime. Frames
     * before the history is full (consumed < n) are SKIPPED (their Hs
     * outputs are zero-filled): a zero-padded partial window has
     * non-stationary phases that would freeze forever under ~zero
     * advances and pollute the accumulator. Skipping keeps every
     * processed frame on full-history data; the zero-fill preserves
     * the exact 1:1 delayed-stream alignment (warmup reads as zeros). */
    uint64_t consumed;
};

/* Wrap to [-pi, pi] without libm fmod (single rounding step, exact for the
 * magnitudes here: callers wrap every frame so |x| stays small). */
static float noc_wrap_pi(float x) {
    float q = x * 0.15915494309189533577f; /* x / 2pi */
    return x - roundf(q) * NOC_PITCH_TWO_PI;
}

static void noc_pitch_free_state(noctilio_pitch_ctx_t *ctx) {
    int ch;
    if (!ctx)
        return;
    if (ctx->rfwd)
        noctilio_rfft_plan_destroy(ctx->rfwd);
    if (ctx->pinv)
        noctilio_fft_plan_destroy(ctx->pinv);
    free(ctx->window);
    free(ctx->norm);
    for (ch = 0; ch < 2; ch++) {
        free(ctx->hist[ch]);
        free(ctx->acc[ch]);
        free(ctx->prev[ch]);
        free(ctx->syn[ch]);
        free(ctx->mprev[ch]);
        free(ctx->fifo[ch]);
    }
    free(ctx->frame);
    free(ctx->work);
    free(ctx->spec);
    free(ctx->mag);
    free(ctx->pha);
    free(ctx->tru);
    free(ctx->cspec);
}

/* Recompute the per-position window-square normaliser for the current Hs:
 * simulate the overlap-add of w^2 over enough frames and read the settled
 * middle. Exact for any Hs (no flatness assumption). */
static int noc_pitch_compute_norm(noctilio_pitch_ctx_t *ctx) {
    uint32_t n = ctx->n;
    uint32_t hs = ctx->hs;
    uint32_t sim_len = n * 3u;
    float *sim = (float *)calloc(sim_len, sizeof(float));
    uint32_t off;
    uint16_t j;
    if (!sim)
        return -1;
    for (off = 0; off + n <= sim_len; off += hs) {
        for (j = 0; j < n; j++) {
            float w = ctx->window[j];
            sim[off + j] += w * w;
        }
    }
    for (j = 0; j < hs; j++) {
        float v = sim[n + j];
        /* Floor, not failure: adequate overlap (>= 2 covering frames)
         * always sums to >= 0.5 here, so the floor only engages in
         * degenerate low-overlap geometries (Hs approaching N, i.e.
         * extreme shifts beyond +-12 semitones in a single stage).
         * There the window approaches zero with a single covering frame
         * and the quotient would amplify float dust without bound
         * (measured 21x gain at +20 semitones); the floor bounds it.
         * One-shot shifts beyond +-12 semitones are cascaded into
         * healthy stages and never hit this path; direct streaming
         * contexts there are documented as degraded. Deterministic,
         * and a no-op for all healthy hops. */
        if (!(v > 0.1f))
            v = 0.1f;
        ctx->norm[j] = v;
    }
    free(sim);
    return 0;
}

/* (Re)derive Hs/Sa from the requested ratio. Stretch factor S = ratio
 * means the stretch output is S times longer: Hs = round(Ha*S) synthesis
 * samples per Ha input samples. Sa = Hs/Ha is what pitch and duration
 * actually follow (hop quantisation, within 0.1% of requested). */
static void noc_pitch_derive_hs(noctilio_pitch_ctx_t *ctx) {
    uint32_t hs = (uint32_t)((float)ctx->hop * ctx->ratio + 0.5f);
    if (hs < 1u)
        hs = 1u;
    if (hs > ctx->n)
        hs = ctx->n;
    ctx->hs = (uint16_t)hs;
    ctx->sa = (float)hs / (float)ctx->hop;
}

noctilio_pitch_ctx_t *noctilio_pitch_create(uint32_t sample_rate, uint16_t fft_size,
                                            float semitones) {
    if (sample_rate < 8000u || sample_rate > 192000u)
        return NULL;
    if (!isfinite(semitones) || fabsf(semitones) > NOC_PITCH_MAX_SEMI)
        return NULL;

    uint16_t n = (fft_size == 0) ? NOC_PITCH_DEFAULT_FFT : fft_size;
    if (n < NOC_PITCH_MIN_FFT || n > NOC_PITCH_MAX_FFT || (n & (uint16_t)(n - 1u)) != 0)
        return NULL;
    uint16_t hop = (uint16_t)(n >> 2);
    uint16_t nbins = (uint16_t)(n >> 1) + 1u;

    noctilio_pitch_ctx_t *ctx = (noctilio_pitch_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx)
        return NULL;

    ctx->sample_rate = sample_rate;
    ctx->n = n;
    ctx->hop = hop;
    ctx->nbins = nbins;
    ctx->semitones = semitones;
    ctx->ratio = powf(2.0f, semitones / 12.0f);
    ctx->binw = NOC_PITCH_TWO_PI / (float)n;
    ctx->inv_hop = 1.0f / (float)hop;
    noc_pitch_derive_hs(ctx);
    /* Stretch FIFO: eager draining keeps it near-empty; 4N is far beyond
     * any reachable backlog (bursts are <= Hs <= N per frame). */
    ctx->fifo_cap = (uint32_t)n * 4u;

    ctx->rfwd = noctilio_rfft_plan_create(n);
    ctx->pinv = noctilio_fft_plan_create(n);
    if (!ctx->rfwd || !ctx->pinv)
        goto fail;

    ctx->window = (float *)calloc(n, sizeof(float));
    ctx->norm = (float *)calloc(n, sizeof(float));
    ctx->frame = (float *)calloc(n, sizeof(float));
    ctx->work = (float *)calloc(n, sizeof(float));
    ctx->spec = (float *)calloc((size_t)n + 2u, sizeof(float));
    ctx->mag = (float *)calloc(nbins, sizeof(float));
    ctx->pha = (float *)calloc(nbins, sizeof(float));
    ctx->tru = (float *)calloc(nbins, sizeof(float));
    ctx->cspec = (float *)calloc((size_t)n * 2u, sizeof(float));
    if (!ctx->window || !ctx->norm || !ctx->frame || !ctx->work || !ctx->spec || !ctx->mag ||
        !ctx->pha || !ctx->tru || !ctx->cspec)
        goto fail;
    for (int ch = 0; ch < 2; ch++) {
        ctx->hist[ch] = (float *)calloc(n, sizeof(float));
        ctx->acc[ch] = (float *)calloc(n, sizeof(float));
        ctx->prev[ch] = (float *)calloc(nbins, sizeof(float));
        ctx->syn[ch] = (float *)calloc(nbins, sizeof(float));
        ctx->mprev[ch] = (float *)calloc(nbins, sizeof(float));
        ctx->fifo[ch] = (float *)calloc(ctx->fifo_cap, sizeof(float));
        if (!ctx->hist[ch] || !ctx->acc[ch] || !ctx->prev[ch] || !ctx->syn[ch] ||
            !ctx->mprev[ch] || !ctx->fifo[ch])
            goto fail;
    }

    /* Periodic Hann analysis/synthesis window. */
    noctilio_window_generate_periodic(NOCTILIO_WINDOW_HANN, ctx->window, n);

    if (noc_pitch_compute_norm(ctx) != 0)
        goto fail;

    return ctx;

fail:
    noc_pitch_free_state(ctx);
    free(ctx);
    return NULL;
}

void noctilio_pitch_destroy(noctilio_pitch_ctx_t *ctx) {
    if (!ctx)
        return;
    noc_pitch_free_state(ctx);
    free(ctx);
}

noctilio_err_t noctilio_pitch_configure(noctilio_pitch_ctx_t *ctx, float semitones) {
    uint16_t old_hs;
    if (!ctx)
        return NOCTILIO_ERR_PARAM;
    if (!isfinite(semitones) || fabsf(semitones) > NOC_PITCH_MAX_SEMI)
        return NOCTILIO_ERR_PARAM;
    old_hs = ctx->hs;
    /* Phase arrays are kept: the next frame advances the same accumulated
     * phases at the new rate — a bounded transient, no reset click and no
     * unbounded state. */
    ctx->semitones = semitones;
    ctx->ratio = powf(2.0f, semitones / 12.0f);
    noc_pitch_derive_hs(ctx);
    if (ctx->hs != old_hs) {
        /* New synthesis hop: new overlap geometry (renormalise) and a
         * fresh resampler phase (the old hold belongs to the old rate). */
        if (noc_pitch_compute_norm(ctx) != 0)
            return NOCTILIO_ERR_NOMEM;
        ctx->hold_valid = 0;
        ctx->rs_pos = 0.0f;
    }
    return NOCTILIO_OK;
}

/* Nearest genuine peak to analysis position s (caller keeps 0 <= s < m).
 * Outward scan to +-16 bins with prominence (dust plateaus must not shadow
 * the true peak) and branch-cut guards (aliased/flickering estimates must
 * not anchor a frequency). Returns the peak bin, or -1 when none is near
 * (noise floor, transient) — the caller then falls back to bin-centre.
 * DC (bin 0) and Nyquist (bin m) are valid candidates with one-sided
 * local-max tests: sidelobe energy near DC belongs to it, and falling
 * back to bin-centre frequency there makes DC-adjacent bins rotate
 * audibly (measured DC 0.3 -> 0.2 with frame-rate beating). */
static int16_t noc_peak_bin(noctilio_pitch_ctx_t *ctx, const float *prev, float s,
                             uint16_t m) {
    const float *mag = ctx->mag;
    const float *pha = ctx->pha;
    uint16_t i0 = (uint16_t)s; /* floor */
    int16_t ip = -1;
    uint16_t rad;
    float wmax = 0.0f;
    int16_t dw;

    for (dw = -16; dw <= 16; dw++) {
        int16_t c = (int16_t)i0 + dw;
        if (c >= 0 && c <= (int16_t)m && mag[(uint16_t)c] > wmax)
            wmax = mag[(uint16_t)c];
    }
    for (rad = 0; rad <= 16u && ip < 0; rad++) {
        int16_t best_w = -1;
        float best_m = -1.0f;
        int16_t cand[2];
        cand[0] = (int16_t)i0 - (int16_t)rad;
        cand[1] = (int16_t)i0 + (int16_t)rad;
        for (int t = 0; t < 2; t++) {
            int16_t c = cand[t];
            float dd;
            int is_peak;
            if (c < 0 || c > (int16_t)m)
                continue;
            if (rad == 0 && t == 1)
                continue; /* centre checked once */
            if (c == 0)
                is_peak = (mag[0] >= mag[1]);
            else if (c == (int16_t)m)
                is_peak = (mag[m] >= mag[m - 1u]);
            else
                is_peak = (mag[(uint16_t)c] >= mag[(uint16_t)c - 1u] &&
                           mag[(uint16_t)c] >= mag[(uint16_t)c + 1u]);
            if (!is_peak)
                continue; /* not a local maximum */
            if (mag[(uint16_t)c] < 0.1f * wmax)
                continue; /* dust plateau, not a tone */
            dd = noc_wrap_pi(pha[(uint16_t)c] - prev[(uint16_t)c] -
                             NOC_PITCH_HALF_PI * (float)c);
            if (dd < -2.5f || dd > 2.5f)
                continue; /* branch cut: aliased/flickering */
            if (mag[(uint16_t)c] > best_m) {
                best_m = mag[(uint16_t)c];
                best_w = c;
            }
        }
        if (best_m >= 0.0f)
            ip = best_w;
    }
    return ip;
}

/* One channel of one analysis frame: windowed FFT of the last N inputs,
 * peak-locked frequency estimate per bin with magnitudes passed through
 * unchanged, inverse FFT, synthesis window, overlap-add at Hs, append Hs
 * finished samples to the channel FIFO. Runs identically for both
 * channels through the shared scratch. */
static void noc_pitch_channel_frame(noctilio_pitch_ctx_t *ctx, int ch, int first) {
    uint16_t n = ctx->n;
    uint16_t m = (uint16_t)(n >> 1);
    uint16_t hs = ctx->hs;
    uint16_t nbins = ctx->nbins;
    const float *win = ctx->window;
    float *hist = ctx->hist[ch];
    float *acc = ctx->acc[ch];
    float *prev = ctx->prev[ch];
    float *syn = ctx->syn[ch];
    float *fr = ctx->frame;
    float *work = ctx->work;
    float *spec = ctx->spec;
    float *mag = ctx->mag;
    float *pha = ctx->pha;
    float *tru = ctx->tru;
    float *cs = ctx->cspec;
    float binw = ctx->binw;
    float inv_hop = ctx->inv_hop;
    uint32_t head = ctx->head;
    uint16_t k, j;

    /* Gather the last N inputs oldest-first, analysis-windowed. head
     * always indexes the oldest sample (next write position). */
    for (j = 0; j < n; j++) {
        uint32_t idx = head + j;
        if (idx >= n)
            idx -= n;
        fr[j] = hist[idx] * win[j];
    }
    noctilio_rfft_forward(ctx->rfwd, fr, work, spec);

    for (k = 0; k < nbins; k++) {
        float re = spec[k * 2];
        float im = spec[k * 2 + 1];
        float e = NOC_PITCH_HALF_PI * (float)k; /* expected bin advance */
        mag[k] = sqrtf(re * re + im * im);
        pha[k] = atan2f(im, re);
        /* True frequency (rad/sample) from the phase delta. On the very
         * first processed frame prev is still zeroed, so tru is garbage
         * here and gets overwritten with the nominal bin centres by the
         * seeding block below (the seeding frame's advance is discarded
         * by the nframes==1 re-snap). */
        tru[k] = binw * (float)k + noc_wrap_pi(pha[k] - prev[k] - e) * inv_hop;
    }
    if (first) {
        /* Seed both phase memories from the first PROCESSED frame.
         * Processing starts only once the history is full (see the
         * consumed gate in process()), so pha is the stationary
         * pattern — never a zero-padded partial window whose phases
         * (especially sidelobes) would freeze forever under ~zero
         * advances. With prev == pha the first delta is ~zero and tru
         * lands on the bin centres. */
        for (k = 0; k < nbins; k++) {
            prev[k] = pha[k];
            syn[k] = pha[k];
            tru[k] = binw * (float)k;
        }
    }
    {
        /* Transient resync: re-anchor syn to the measured phase when
         * the spectrum jumps (onset/impulse). Accumulated synthesis
         * phases are correct only while the signal is stationary;
         * across a transient they describe the OLD signal and smear
         * (or shift) the new one — the classic phasiness. Snapping to
         * the fresh measurement on transients restores punch; steady
         * signals never trigger it (see threshold below), so tones
         * keep accumulating bit-exactly. Also covers the seeding
         * frame's nominal advance: the second processed frame always
         * re-snaps (its tru is the first trustworthy one), discarding
         * the one-hop nominal error that would otherwise freeze as a
         * permanent per-bin offset. Both are one-time/bounded events.
         *
         * Detector: spectral flux (L1 change over previous magnitudes)
         * relative to the previous frame's energy, with an absolute
         * floor so digital silence never triggers. An impulse from
         * silence and a full-scale step both exceed ratio 0.5 by
         * orders of magnitude; a steady sine sits ~1e-7 (float noise).
         * Deterministic: same input sequence -> same decisions ->
         * chunk-identity preserved. */
        float num = 0.0f, den = 0.0f;
        const float *mpr = ctx->mprev[ch];
        for (k = 0; k < nbins; k++) {
            float d = mag[k] - mpr[k];
            num += (d < 0.0f) ? -d : d;
            den += mpr[k];
        }
        if (ctx->nframes == 1 ||
            (den > 0.1f * (float)n && num > 0.5f * den) ||
            (den <= 0.1f * (float)n && num > 0.1f * (float)n)) {
            for (k = 0; k < nbins; k++)
                syn[k] = pha[k];
        }
    }

    /* DC passes through purely real: a zero-mean input keeps a zero mean
     * output (no DC injection by construction), and an input DC offset is
     * preserved rather than shifted. */
    cs[0] = mag[0];
    cs[1] = 0.0f;

    for (j = 1; j < m; j++) {
        /* Magnitude passes through UNCHANGED (no warping); frequency
         * comes from the nearest genuine peak (always inside the
         * estimator's capture range) or the bin centre when no peak is
         * near. semitones == 0 takes the exact own-bin direct path.
         * NOTE the order: cs uses the CURRENT syn, THEN syn advances
         * for the next frame. Advancing first would bake an extra hop
         * of phase into every frame (measured: -1.9 rad systematic
         * offset on passthrough). */
        float fq, mg;
        if (ctx->semitones == 0.0f) {
            mg = mag[j];
            fq = tru[j];
        } else {
            int16_t ip = noc_peak_bin(ctx, prev, (float)j, m);
            fq = (ip >= 0) ? tru[(uint16_t)ip] : (binw * (float)j);
            mg = mag[j];
        }
        cs[j * 2] = mg * cosf(syn[j]);
        cs[j * 2 + 1] = mg * sinf(syn[j]);
        syn[j] = noc_wrap_pi(syn[j] + fq * (float)hs);
    }

    /* Nyquist stays purely real like DC. */
    cs[m * 2] = mag[m];
    cs[m * 2 + 1] = 0.0f;

    /* Conjugate mirror for bins m+1 .. n-1. */
    for (k = 1; k < m; k++) {
        cs[(n - k) * 2] = cs[k * 2];
        cs[(n - k) * 2 + 1] = -cs[k * 2 + 1];
    }

    noctilio_fft_inverse(ctx->pinv, cs);

    /* Synthesis window + accumulate; the settled front Hs is finished. */
    for (j = 0; j < n; j++)
        acc[j] += cs[j * 2] * win[j];
    {
        float *fifo = ctx->fifo[ch];
        const float *nm = ctx->norm;
        for (j = 0; j < hs; j++)
            fifo[ctx->fifo_n + j] = acc[j] / nm[j];
    }
    memmove(acc, acc + hs, (size_t)(n - hs) * sizeof(float));
    memset(acc + (n - hs), 0, (size_t)hs * sizeof(float));

    for (k = 0; k < nbins; k++) {
        prev[k] = pha[k];
        ctx->mprev[ch][k] = mag[k];
    }
}

/* Forward declaration (defined after process; called per-frame). */
static void noc_pitch_drain(noctilio_pitch_ctx_t *ctx, noctilio_stereo_f32_t *out,
                            uint32_t out_capacity, uint32_t *w_io);

noctilio_err_t noctilio_pitch_process(noctilio_pitch_ctx_t *ctx,
                                      const noctilio_stereo_f32_t *in, uint32_t in_frames,
                                      noctilio_stereo_f32_t *out, uint32_t out_capacity,
                                      uint32_t *out_frames) {
    uint32_t i;
    uint32_t w = 0; /* outputs delivered this call */

    if (!ctx || !out_frames)
        return NOCTILIO_ERR_PARAM;
    /* Zero the count BEFORE any fallible check, so a PARAM return never
     * leaves a stale count for the caller to accumulate. */
    *out_frames = 0;
    if (in_frames > 0 && (!in || !out))
        return NOCTILIO_ERR_PARAM;
    if (out_capacity < in_frames)
        return NOCTILIO_ERR_PARAM;

    for (i = 0; i < in_frames; i++) {
        uint16_t hop = ctx->hop;
        uint16_t n = ctx->n;
        uint16_t hs = ctx->hs;
        ctx->hist[0][ctx->head] = in[i].left;
        ctx->hist[1][ctx->head] = in[i].right;
        ctx->head++;
        if (ctx->head >= n)
            ctx->head = 0;
        ctx->since++;
        ctx->consumed++;
        if (ctx->since == hop) {
            int first = (ctx->nframes == 0);
            ctx->since = 0;
            if (ctx->consumed < ctx->n) {
                /* History not full yet: append Hs zeros (warmup) and do
                 * not run the analysis core at all. Frame boundaries
                 * stay on the global hop grid, so chunked processing is
                 * unaffected. The zero-fill preserves the exact 1:1
                 * delayed-stream alignment (warmup reads as zeros). */
                uint32_t z;
                if (ctx->fifo_n + hs > ctx->fifo_cap)
                    return NOCTILIO_ERR_NOMEM;
                for (z = 0; z < hs; z++) {
                    ctx->fifo[0][ctx->fifo_n + z] = 0.0f;
                    ctx->fifo[1][ctx->fifo_n + z] = 0.0f;
                }
                ctx->fifo_n += hs;
            } else {
                /* Defensive: per-frame draining below keeps fifo_n <= hs,
                 * so fifo_n + hs <= 2*hs <= fifo_cap always. */
                if (ctx->fifo_n + hs > ctx->fifo_cap)
                    return NOCTILIO_ERR_NOMEM;
                noc_pitch_channel_frame(ctx, 0, first);
                noc_pitch_channel_frame(ctx, 1, first);
                ctx->nframes++;
                ctx->fifo_n += hs;
            }
            /* Per-frame drain keeps fifo_n bounded (see cap check). */
            noc_pitch_drain(ctx, out, out_capacity, &w);
        }
    }

    /* Final drain: leftovers, plus the in_frames == 0 drain-only path. */
    noc_pitch_drain(ctx, out, out_capacity, &w);

    *out_frames = w;
    return NOCTILIO_OK;
}

/* Drain up to (cap - *w_io) stretch outputs into out[*w_io], advancing
 * *w_io. Direct passthrough when Hs == Ha (Sa == 1); otherwise the
 * holdback-1 linear resampler at rate Sa (hold sample carries across
 * calls, so chunked processing is bit-identical to whole-buffer). Safe
 * with out == NULL when out_capacity == 0 (no writes happen). */
static void noc_pitch_drain(noctilio_pitch_ctx_t *ctx, noctilio_stereo_f32_t *out,
                            uint32_t out_capacity, uint32_t *w_io) {
    uint32_t w = *w_io;
    uint32_t i, d;
    if (ctx->hs == ctx->hop) {
        /* Sa == 1: exact passthrough of the stretch stream. */
        d = ctx->fifo_n;
        if (d > out_capacity - w)
            d = out_capacity - w;
        for (i = 0; i < d; i++) {
            out[w + i].left = ctx->fifo[0][i];
            out[w + i].right = ctx->fifo[1][i];
        }
        if (d < ctx->fifo_n) {
            memmove(ctx->fifo[0], ctx->fifo[0] + d,
                    (size_t)(ctx->fifo_n - d) * sizeof(float));
            memmove(ctx->fifo[1], ctx->fifo[1] + d,
                    (size_t)(ctx->fifo_n - d) * sizeof(float));
        }
        ctx->fifo_n -= d;
        w += d;
    } else {
        float sa = ctx->sa;
        while (w < out_capacity) {
            float f0l, f0r, f1l, f1r;
            if (!ctx->hold_valid) {
                if (ctx->fifo_n == 0)
                    break; /* starved: need first stretch sample */
                ctx->hold[0] = ctx->fifo[0][0];
                ctx->hold[1] = ctx->fifo[1][0];
                memmove(ctx->fifo[0], ctx->fifo[0] + 1,
                        (size_t)(ctx->fifo_n - 1u) * sizeof(float));
                memmove(ctx->fifo[1], ctx->fifo[1] + 1,
                        (size_t)(ctx->fifo_n - 1u) * sizeof(float));
                ctx->fifo_n--;
                ctx->hold_valid = 1;
                ctx->rs_pos = 0.0f;
            }
            if (ctx->fifo_n == 0)
                break; /* holdback: need the next sample to interp */
            f0l = ctx->hold[0];
            f0r = ctx->hold[1];
            f1l = ctx->fifo[0][0];
            f1r = ctx->fifo[1][0];
            out[w].left = f0l + (f1l - f0l) * ctx->rs_pos;
            out[w].right = f0r + (f1r - f0r) * ctx->rs_pos;
            w++;
            ctx->rs_pos += sa;
            while (ctx->rs_pos >= 1.0f && ctx->fifo_n > 0) {
                ctx->hold[0] = ctx->fifo[0][0];
                ctx->hold[1] = ctx->fifo[1][0];
                memmove(ctx->fifo[0], ctx->fifo[0] + 1,
                        (size_t)(ctx->fifo_n - 1u) * sizeof(float));
                memmove(ctx->fifo[1], ctx->fifo[1] + 1,
                        (size_t)(ctx->fifo_n - 1u) * sizeof(float));
                ctx->fifo_n--;
                ctx->rs_pos -= 1.0f;
            }
        }
    }
    *w_io = w;
}

uint32_t noctilio_pitch_latency(const noctilio_pitch_ctx_t *ctx) {
    if (!ctx)
        return 0;
    /* Stretch lag (N - Hs input samples) plus one output for the
     * resampler holdback when shifting (bypassed at Sa == 1).
     * Verified by impulse measurement (see tests). */
    return (uint32_t)ctx->n - (uint32_t)ctx->hs + ((ctx->hs == ctx->hop) ? 0u : 1u);
}

uint16_t noctilio_pitch_fft_size(const noctilio_pitch_ctx_t *ctx) {
    return ctx ? ctx->n : 0;
}

uint16_t noctilio_pitch_hop(const noctilio_pitch_ctx_t *ctx) {
    return ctx ? ctx->hop : 0;
}

float noctilio_pitch_ratio(const noctilio_pitch_ctx_t *ctx) {
    return ctx ? ctx->sa : 0.0f;
}

/* ── One-shot convenience + composed speed/pitch ────────────────────────── */

/* Delay-compensated single pass: out[k] is the full response to in[k]
 * (output length == input length). Internally feeds frames + latency()
 * inputs (zero-padded tail) and drops the first latency() warmup outputs.
 * One-shot only — the streaming context exposes the raw delayed stream. */
static noctilio_err_t noc_pitch_oneshot(float semitones, const noctilio_stereo_f32_t *in,
                                        uint32_t frames, noctilio_stereo_f32_t *out) {
    noctilio_pitch_ctx_t *ctx;
    noctilio_stereo_f32_t *buf = NULL;
    noctilio_stereo_f32_t *zeros = NULL;
    uint32_t lat, hop, total, fed = 0, got = 0, g = 0;
    noctilio_err_t err = NOCTILIO_OK;

    if (frames == 0)
        return NOCTILIO_OK;

    /* Beyond +-12 semitones a single stretch stage runs out of overlap
     * (Hs approaching N: window zeros covered once, quotient amplifies
     * float dust — measured 21x gain at +20). Cascade two half-shifts
     * instead: each stage stays in the healthy overlap range, pitch
     * multiplies exactly (semitones add), duration stays 1:1 per stage.
     * Deterministic; costs ~2x. Direct streaming contexts beyond +-12
     * stay single-stage (documented as degraded) with the norm floor
     * as a gain bound. */
    if (fabsf(semitones) > 12.0f) {
        float s1 = semitones * 0.5f;
        float s2 = semitones - s1;
        noctilio_stereo_f32_t *tmp;
        tmp = (noctilio_stereo_f32_t *)malloc((size_t)frames * sizeof(*tmp));
        if (!tmp)
            return NOCTILIO_ERR_NOMEM;
        err = noc_pitch_oneshot(s1, in, frames, tmp);
        if (!err)
            err = noc_pitch_oneshot(s2, tmp, frames, out);
        free(tmp);
        return err;
    }

    ctx = noctilio_pitch_create(NOCTILIO_BASE_SAMPLE_RATE, 0, semitones);
    if (!ctx)
        return NOCTILIO_ERR_NOMEM;
    lat = noctilio_pitch_latency(ctx);
    hop = noctilio_pitch_hop(ctx);
    /* Generous staging: input + latency + a few hops of resampler slack. */
    total = frames + lat + hop * 4u;

    buf = (noctilio_stereo_f32_t *)malloc((size_t)total * sizeof(*buf));
    zeros = (noctilio_stereo_f32_t *)calloc(hop, sizeof(*zeros));
    if (!buf || !zeros) {
        err = NOCTILIO_ERR_NOMEM;
        goto done;
    }

    err = noctilio_pitch_process(ctx, in, frames, buf, total, &g);
    if (err)
        goto done;
    got += g;
    fed = frames;
    while (got < lat + frames) {
        /* Feed zeros until the delay-compensated window is full. */
        uint32_t step = hop;
        if (fed + step > total && total > fed)
            step = total - fed;
        if (step == 0) {
            err = NOCTILIO_ERR_STATE; /* unreachable: slack above bounds it */
            goto done;
        }
        err = noctilio_pitch_process(ctx, zeros, step, buf + got, total - got, &g);
        if (err)
            goto done;
        got += g;
        fed += step;
        if (fed >= total && got < lat + frames) {
            err = NOCTILIO_ERR_STATE;
            goto done;
        }
    }
    /* Delay compensation: drop the warmup, keep exactly frames outputs.
     * memmove: out may alias in, never buf. */
    memmove(out, buf + lat, (size_t)frames * sizeof(*out));

done:
    free(buf);
    free(zeros);
    noctilio_pitch_destroy(ctx);
    return err;
}

noctilio_err_t noctilio_pitch_shift(noctilio_stereo_f32_t *buf, uint32_t *frames, float semitones) {
    noctilio_err_t err;

    if (!frames)
        return NOCTILIO_ERR_PARAM;

    /* No shift requested: a no-op that succeeds (buffer untouched). */
    if (semitones == 0.0f)
        return NOCTILIO_OK;

    if (!buf)
        return NOCTILIO_ERR_PARAM;
    if (!isfinite(semitones) || fabsf(semitones) > NOC_PITCH_MAX_SEMI)
        return NOCTILIO_ERR_PARAM;

    /* One-shot = one delay-compensated streaming pass. In-place safe. */
    err = noc_pitch_oneshot(semitones, buf, *frames, buf);
    return err; /* *frames unchanged (1:1) on success */
}

noctilio_err_t noctilio_speed_pitch(const noctilio_stereo_f32_t *in, uint32_t in_frames,
                                    noctilio_stereo_f32_t *out, uint32_t out_capacity,
                                    uint32_t *out_frames, float speed, float pitch_semitones) {
    if (!in || !out || !out_frames)
        return NOCTILIO_ERR_PARAM;
    *out_frames = 0;
    if (!(speed > 0.0f) || !isfinite(speed))
        return NOCTILIO_ERR_PARAM;
    if (!isfinite(pitch_semitones) || fabsf(pitch_semitones) > NOC_PITCH_MAX_SEMI)
        return NOCTILIO_ERR_PARAM;
    if (in_frames == 0)
        return NOCTILIO_OK;
    /* Capacity for the (possibly stretched) resample output: when
     * speed < 1 the output holds ceil(in_frames / speed) frames, so a
     * smaller buffer fails loudly instead of truncating silently.
     * (cap < ceil(x) for integer cap is exactly cap < x.) */
    if (speed < 1.0f && (double)out_capacity < (double)in_frames / (double)speed)
        return NOCTILIO_ERR_PARAM;

    /* Step 1: pitch shift (time-preserving). Runs first so the vocoder
     * stays on the nominal time scale; output has the same frame count. */
    if (pitch_semitones != 0.0f) {
        noctilio_stereo_f32_t *tmp;
        noctilio_err_t err;
        tmp = (noctilio_stereo_f32_t *)malloc((size_t)in_frames * sizeof(*tmp));
        if (!tmp)
            return NOCTILIO_ERR_NOMEM;
        err = noc_pitch_oneshot(pitch_semitones, in, in_frames, tmp);
        if (err) {
            free(tmp);
            return err;
        }
        /* Step 2: speed change (changes duration). Fresh resampler state:
         * this is a one-shot utility, not the persistent track tape path. */
        noctilio_speed_tape(tmp, in_frames, out, out_capacity, out_frames, speed);
        free(tmp);
        return NOCTILIO_OK;
    }

    /* Pitch == 0: pure tape speed, identical to noctilio_speed_tape. */
    noctilio_speed_tape(in, in_frames, out, out_capacity, out_frames, speed);
    return NOCTILIO_OK;
}
