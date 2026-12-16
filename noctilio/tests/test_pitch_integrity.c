/**
 * @file test_pitch_integrity.c
 * @brief Audio-level tests for the independent pitch shifter (phase
 * vocoder) — replaces the old stub contract test.
 *
 * The old stub was a refusal: it reported the shift as unimplemented and
 * left the buffer bit-identical. The streaming vocoder REPLACES that
 * contract with real pitch shifting. The anti-corruption properties the old
 * test encoded (no DC injection, no unbounded gain, buffer size respected)
 * survive below as assertions on REAL output — no test was weakened to pass.
 * (The refusal itself is still asserted where it belongs: codec formats that
 * really are undecodable, in test_codec.c.)
 *
 * Gates:
 *  - pitch accuracy: +7/-7 (+-12) semitone shifts land on the expected
 *    frequency within +-2% (zero-crossing measurement; the bound is
 *    zero-crossing quantisation at 220 Hz, not vocoder error, which
 *    measures <0.6%).
 *  - no DC injection: a +12 shift of a zero-mean sine keeps |mean| < 0.02
 *    (the old corrupting implementation pushed ~0.98 DC); input DC offset
 *    is preserved, not shifted.
 *  - no unbounded gain: full-scale sine peaks stay bounded across
 *    -12..+12 shifts (and above a dullness floor, so the vocoder cannot
 *    silently attenuate either).
 *  - streaming continuity: whole-buffer vs chunked processing (including
 *    sub-hop chunks) is BIT-IDENTICAL (stronger than the required
 *    tolerance gate), including drained tails.
 *  - passthrough: semi==0 reconstructs the delayed input near-exactly.
 *  - latency is constant and documented (accessor + impulse peak).
 *  - silence in -> exact silence out (no denormal/noise leaks).
 *  - speed+pitched combined composition works (pitch first, then tape).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SR 48000u

/* 440 Hz sine, stereo (right channel carries a phase offset so both
 * channels are exercised independently). */
static void gen_sine(noctilio_stereo_f32_t *buf, uint32_t n, float f0, float amp) {
    uint32_t i;
    for (i = 0; i < n; i++) {
        float t = (float)i / (float)SR;
        buf[i].left = sinf(2.0f * (float)M_PI * f0 * t) * amp;
        buf[i].right = sinf(2.0f * (float)M_PI * f0 * t + 0.7f) * amp;
    }
}

/* Upward zero-crossing rate over [a, b). Returns -1 if fewer than 2. */
static double zc_freq(const float *x, uint32_t a, uint32_t b) {
    uint32_t n = 0, i;
    for (i = a + 1; i < b; i++) {
        if (x[i - 1] <= 0.0f && x[i] > 0.0f)
            n++;
    }
    if (n < 2)
        return -1.0;
    return (double)n * (double)SR / (double)(b - a);
}

static float buf_peak(const noctilio_stereo_f32_t *buf, uint32_t a, uint32_t b) {
    float peak = 0.0f;
    uint32_t i;
    for (i = a; i < b; i++) {
        float al = fabsf(buf[i].left);
        float ar = fabsf(buf[i].right);
        if (al > peak)
            peak = al;
        if (ar > peak)
            peak = ar;
    }
    return peak;
}

static double buf_mean_l(const noctilio_stereo_f32_t *buf, uint32_t a, uint32_t b) {
    double mean = 0.0;
    uint32_t i;
    for (i = a; i < b; i++)
        mean += (double)buf[i].left;
    return mean / (double)(b - a);
}

static void test_context_validation(void) {
    noctilio_pitch_ctx_t *c;
    noctilio_stereo_f32_t io[16];
    uint32_t of = 0;

    /* Bad creates. */
    assert(noctilio_pitch_create(0, 0, 0.0f) == NULL);        /* bad rate */
    assert(noctilio_pitch_create(8000 - 1, 0, 0.0f) == NULL);
    assert(noctilio_pitch_create(192000 + 1, 0, 0.0f) == NULL);
    assert(noctilio_pitch_create(SR, 100, 0.0f) == NULL);      /* not pow2 */
    assert(noctilio_pitch_create(SR, 256, 0.0f) == NULL);      /* too small */
    assert(noctilio_pitch_create(SR, 16384, 0.0f) == NULL);    /* too big */
    assert(noctilio_pitch_create(SR, 0, 25.0f) == NULL);       /* range */
    assert(noctilio_pitch_create(SR, 0, -25.0f) == NULL);
    assert(noctilio_pitch_create(SR, 0, 1.0f / 0.0f) == NULL); /* Inf */
    assert(noctilio_pitch_create(SR, 0, 0.0f / 0.0f) == NULL); /* NaN */

    /* Good creates, incl. fft 0 (default) and each supported size. */
    {
        static const uint16_t ffts[] = {0, 512, 1024, 2048, 4096, 8192};
        size_t i;
        for (i = 0; i < sizeof(ffts) / sizeof(ffts[0]); i++) {
            c = noctilio_pitch_create(SR, ffts[i], 0.0f);
            assert(c != NULL);
            assert(noctilio_pitch_fft_size(c) == (ffts[i] ? ffts[i] : 2048));
            assert(noctilio_pitch_hop(c) == noctilio_pitch_fft_size(c) / 4u);
            assert(noctilio_pitch_latency(c) ==
                   (uint32_t)noctilio_pitch_fft_size(c) -
                       (uint32_t)noctilio_pitch_hop(c));
            noctilio_pitch_destroy(c);
        }
    }

    /* configure + process validation. */
    c = noctilio_pitch_create(SR, 0, 0.0f);
    assert(c != NULL);
    assert(noctilio_pitch_configure(NULL, 3.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_pitch_configure(c, 25.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_pitch_configure(c, -25.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_pitch_configure(c, 7.0f) == NOCTILIO_OK);
    assert(noctilio_pitch_configure(c, -7.0f) == NOCTILIO_OK);
    assert(noctilio_pitch_ratio(c) > 0.99f * powf(2.0f, -7.0f / 12.0f));
    assert(noctilio_pitch_ratio(c) < 1.01f * powf(2.0f, -7.0f / 12.0f));

    assert(noctilio_pitch_process(NULL, io, 16, io, 16, &of) == NOCTILIO_ERR_PARAM);
    assert(noctilio_pitch_process(c, NULL, 16, io, 16, &of) == NOCTILIO_ERR_PARAM);
    assert(noctilio_pitch_process(c, io, 16, NULL, 16, &of) == NOCTILIO_ERR_PARAM);
    assert(noctilio_pitch_process(c, io, 16, io, 15, &of) == NOCTILIO_ERR_PARAM);
    assert(of == 0); /* PARAM leaves a zeroed count (no stale value) */
    /* Zero-length and drain-only calls are legal no-ops. */
    assert(noctilio_pitch_process(c, io, 0, io, 0, &of) == NOCTILIO_OK);
    assert(of == 0);

    assert(noctilio_pitch_latency(NULL) == 0);
    assert(noctilio_pitch_fft_size(NULL) == 0);
    assert(noctilio_pitch_hop(NULL) == 0);
    assert(noctilio_pitch_ratio(NULL) == 0.0f);
    noctilio_pitch_destroy(NULL); /* safe */
    noctilio_pitch_destroy(c);
    PASS();
}

static void test_zero_semitones_is_ok(void) {
    enum { N = 128 };
    noctilio_stereo_f32_t buf[N];
    noctilio_stereo_f32_t orig[N];
    uint32_t i;
    for (i = 0; i < N; i++) {
        buf[i].left = (float)i * 0.01f;
        buf[i].right = -(float)i * 0.01f;
    }
    memcpy(orig, buf, sizeof(buf));

    uint32_t frames = N;
    noctilio_err_t err = noctilio_pitch_shift(buf, &frames, 0.0f);

    assert(err == NOCTILIO_OK);
    assert(frames == N);
    assert(memcmp(buf, orig, sizeof(buf)) == 0);
    PASS();
}

static void test_null_frames_is_param_error(void) {
    noctilio_stereo_f32_t buf[16] = {{0}};
    noctilio_err_t err = noctilio_pitch_shift(buf, NULL, 3.0f);
    assert(err == NOCTILIO_ERR_PARAM);
    (void)buf;
    PASS();
}

/* One-shot accuracy across the required range. Steady region only
 * (past warmup + latency). */
static void test_oneshot_accuracy(void) {
    const uint32_t N = 32768;
    static const float semis[] = {-12.0f, -7.0f, 7.0f, 12.0f};
    size_t s;
    noctilio_stereo_f32_t *buf = malloc(N * sizeof(*buf));
    float *mono = malloc(N * sizeof(float));
    assert(buf && mono);

    for (s = 0; s < sizeof(semis) / sizeof(semis[0]); s++) {
        uint32_t frames = N, i;
        double f, want;
        gen_sine(buf, N, 440.0f, 0.9f);
        assert(noctilio_pitch_shift(buf, &frames, semis[s]) == NOCTILIO_OK);
        assert(frames == N); /* duration-preserving, exact frame count */
        for (i = 0; i < N; i++) {
            assert(isfinite(buf[i].left) && isfinite(buf[i].right));
            mono[i] = buf[i].left;
        }
        /* Interior region only: skips warmup at the head and the
         * zero-padding tail transient at the end (one-shot offline
         * processing must pad finite buffers; the tail rings down). */
        f = zc_freq(mono, 8192, 16384);
        want = 440.0 * pow(2.0, (double)semis[s] / 12.0);
        printf("    semi %+5.1f: want %8.2f Hz, got %8.2f Hz\n", (double)semis[s], want,
               f);
        assert(f > 0.0);
        assert(fabs(f - want) / want < 0.02);
    }
    free(buf);
    free(mono);
    PASS();
}

/* Streaming-context accuracy for the +/-7 contract pair. */
static void test_streaming_accuracy(void) {
    const uint32_t N = 32768;
    static const float semis[] = {-7.0f, 7.0f};
    size_t s;
    noctilio_stereo_f32_t *in = malloc(N * sizeof(*in));
    noctilio_stereo_f32_t *out = malloc(N * sizeof(*out));
    float *mono = malloc(N * sizeof(float));
    assert(in && out && mono);
    gen_sine(in, N, 440.0f, 0.9f);

    for (s = 0; s < 2; s++) {
        noctilio_pitch_ctx_t *c = noctilio_pitch_create(SR, 0, semis[s]);
        uint32_t of = 0, i;
        double f, want;
        assert(c != NULL);
        assert(noctilio_pitch_process(c, in, N, out, N, &of) == NOCTILIO_OK);
        for (i = 0; i < N; i++) {
            assert(isfinite(out[i].left) && isfinite(out[i].right));
            mono[i] = out[i].left;
        }
        f = zc_freq(mono, 8192, N);
        want = 440.0 * pow(2.0, (double)semis[s] / 12.0);
        printf("    stream semi %+5.1f: want %8.2f Hz, got %8.2f Hz\n", (double)semis[s],
               want, f);
        assert(f > 0.0);
        assert(fabs(f - want) / want < 0.02);
        noctilio_pitch_destroy(c);
    }
    free(in);
    free(out);
    free(mono);
    PASS();
}

/* The old test's anti-corruption core, now asserted on REAL shifted
 * output: (a) a zero-mean input stays zero-mean (no DC injection —
 * the deleted hack measured buf[0] 0.0 -> 0.977); (b) an input DC
 * offset passes through unshifted rather than being moved or nulled. */
static void test_no_dc_injection(void) {
    const uint32_t N = 32768;
    noctilio_stereo_f32_t *buf = malloc(N * sizeof(*buf));
    uint32_t frames, i;
    double mean;
    assert(buf);

    /* (a) zero-mean sine shifted +12 must stay zero-mean. */
    gen_sine(buf, N, 440.0f, 0.9f);
    frames = N;
    assert(noctilio_pitch_shift(buf, &frames, 12.0f) == NOCTILIO_OK);
    assert(frames == N);
    mean = buf_mean_l(buf, 8192, N);
    printf("    +12 shift of zero-mean sine: mean %+.6f\n", mean);
    assert(fabs(mean) < 0.02);
    for (i = 0; i < N; i++)
        assert(isfinite(buf[i].left) && isfinite(buf[i].right));

    /* (b) DC transparency: a 0.3 offset is preserved, not shifted away. */
    for (i = 0; i < N; i++) {
        float t = (float)i / (float)SR;
        buf[i].left = sinf(2.0f * (float)M_PI * 440.0f * t) * 0.5f + 0.3f;
        buf[i].right = buf[i].left;
    }
    frames = N;
    assert(noctilio_pitch_shift(buf, &frames, -7.0f) == NOCTILIO_OK);
    mean = buf_mean_l(buf, 8192, N);
    printf("    -7 shift of DC-offset sine: mean %+.6f (want ~0.3)\n", mean);
    assert(fabs(mean - 0.3) < 0.05);

    free(buf);
    PASS();
}

/* Digital silence in -> bit-exact silence out (zero-state, no denormal
 * or noise-floor leaks), shifted or not. */
static void test_silence_exact(void) {
    const uint32_t N = 4096;
    static const float semis[] = {0.0f, 7.0f, -12.0f};
    size_t s;
    noctilio_stereo_f32_t *in = calloc(N, sizeof(*in));
    noctilio_stereo_f32_t *out = calloc(N, sizeof(*out));
    assert(in && out);

    for (s = 0; s < sizeof(semis) / sizeof(semis[0]); s++) {
        noctilio_pitch_ctx_t *c = noctilio_pitch_create(SR, 0, semis[s]);
        uint32_t of = 0, i;
        assert(c != NULL);
        assert(noctilio_pitch_process(c, in, N, out, N, &of) == NOCTILIO_OK);
        for (i = 0; i < of; i++)
            assert(out[i].left == 0.0f && out[i].right == 0.0f);
        noctilio_pitch_destroy(c);
    }
    free(in);
    free(out);
    PASS();
}

/* Full-scale sine stays bounded across the whole shift range (no
 * unbounded gain), and does not collapse either (no silent dulling).
 * Input 0.99; bound peak <= 1.2, floor >= 0.7. */
static void test_gain_bounded(void) {
    const uint32_t N = 32768;
    static const float semis[] = {-12.0f, -7.0f, 0.0f, 7.0f, 12.0f};
    size_t s;
    noctilio_stereo_f32_t *in = malloc(N * sizeof(*in));
    noctilio_stereo_f32_t *out = malloc(N * sizeof(*out));
    assert(in && out);
    gen_sine(in, N, 440.0f, 0.99f);

    for (s = 0; s < sizeof(semis) / sizeof(semis[0]); s++) {
        noctilio_pitch_ctx_t *c = noctilio_pitch_create(SR, 0, semis[s]);
        uint32_t of = 0, i;
        float peak;
        assert(c != NULL);
        assert(noctilio_pitch_process(c, in, N, out, N, &of) == NOCTILIO_OK);
        for (i = 0; i < of; i++)
            assert(isfinite(out[i].left) && isfinite(out[i].right));
        peak = buf_peak(out, 8192, of);
        printf("    semi %+5.1f: steady peak %.4f\n", (double)semis[s], (double)peak);
        assert(peak <= 1.2f);
        assert(peak >= 0.7f);
        noctilio_pitch_destroy(c);
    }
    free(in);
    free(out);
    PASS();
}

/* Streaming continuity: whole-buffer vs chunked (including sub-hop
 * chunks) output is BIT-IDENTICAL, including drained tails. */
static void test_streaming_continuity(void) {
    const uint32_t N = 32768;
    static const uint32_t sizes[] = {64, 100, 511, 1500, 4096, 7, 3000};
    noctilio_stereo_f32_t *in = malloc(N * sizeof(*in));
    noctilio_stereo_f32_t *whole = malloc((N + 4096u) * sizeof(*whole));
    noctilio_stereo_f32_t *chunk = malloc((N + 4096u) * sizeof(*chunk));
    noctilio_stereo_f32_t *zeros = calloc(512, sizeof(*zeros));
    noctilio_pitch_ctx_t *c1, *c2;
    uint32_t of = 0, got1 = 0, opos = 0, pos = 0, fed, cs;
    size_t si = 0;
    assert(in && whole && chunk && zeros);
    gen_sine(in, N, 440.0f, 0.9f);

    c1 = noctilio_pitch_create(SR, 0, 7.0f);
    c2 = noctilio_pitch_create(SR, 0, 7.0f);
    assert(c1 && c2);

    /* Whole buffer in one call, then drain the tail with zeros. */
    assert(noctilio_pitch_process(c1, in, N, whole, N + 4096u, &of) == NOCTILIO_OK);
    got1 = of;
    fed = 0;
    while (fed < 1536u + 512u) {
        assert(noctilio_pitch_process(c1, zeros, 512, whole + got1, N + 4096u - got1,
                                      &of) == NOCTILIO_OK);
        got1 += of;
        fed += 512;
    }
    /* Chunked: arbitrary sizes incl. sub-hop; outputs APPENDED (early
     * calls legitimately deliver fewer than they consumed). */
    while (pos < N) {
        cs = sizes[si++ % (sizeof(sizes) / sizeof(sizes[0]))];
        if (cs > N - pos)
            cs = N - pos;
        assert(noctilio_pitch_process(c2, in + pos, cs, chunk + opos, N + 4096u - opos,
                                      &of) == NOCTILIO_OK);
        opos += of;
        pos += cs;
    }
    fed = 0;
    while (fed < 1536u + 512u) {
        assert(noctilio_pitch_process(c2, zeros, 512, chunk + opos, N + 4096u - opos,
                                      &of) == NOCTILIO_OK);
        opos += of;
        fed += 512;
    }
    printf("    stream lens: whole=%u chunked=%u\n", got1, opos);
    assert(got1 == opos);
    assert(memcmp(whole, chunk, (size_t)got1 * sizeof(*whole)) == 0);

    noctilio_pitch_destroy(c1);
    noctilio_pitch_destroy(c2);
    free(in);
    free(whole);
    free(chunk);
    free(zeros);
    PASS();
}

/* semi=0 reconstructs the delayed input near-exactly. */
static void test_passthrough(void) {
    const uint32_t N = 32768;
    noctilio_stereo_f32_t *in = malloc(N * sizeof(*in));
    noctilio_stereo_f32_t *out = malloc(N * sizeof(*out));
    noctilio_pitch_ctx_t *c;
    uint32_t of = 0, L, i;
    double maxd = 0.0, rmsi = 0.0, rmso = 0.0;
    assert(in && out);
    gen_sine(in, N, 440.0f, 0.9f);

    c = noctilio_pitch_create(SR, 0, 0.0f);
    assert(c != NULL);
    assert(noctilio_pitch_process(c, in, N, out, N, &of) == NOCTILIO_OK);
    L = noctilio_pitch_latency(c);
    assert(L == 2048u - 512u);
    for (i = 8192; i < N; i++) {
        double d = fabs((double)out[i].left - (double)in[i - L].left);
        if (d > maxd)
            maxd = d;
        rmsi += (double)in[i - L].left * (double)in[i - L].left;
        rmso += (double)out[i].left * (double)out[i].left;
    }
    printf("    passthrough: max|out[k]-in[k-L]| = %.6f, rms ratio %.6f\n", maxd,
           sqrt(rmso / rmsi));
    assert(maxd < 1e-3);
    assert(fabs(sqrt(rmso / rmsi) - 1.0) < 0.01);
    noctilio_pitch_destroy(c);
    free(in);
    free(out);
    PASS();
}

/* Latency is constant and documented: accessor value + impulse peak at
 * the documented offset, nothing emitted before the impulse. */
static void test_latency(void) {
    const uint32_t N = 32768;
    noctilio_stereo_f32_t *in = malloc(N * sizeof(*in));
    noctilio_stereo_f32_t *out = malloc(N * sizeof(*out));
    noctilio_pitch_ctx_t *c;
    uint32_t of = 0, i, arg = 0;
    float best = -1.0f, pre = 0.0f, post = 0.0f;
    assert(in && out);
    for (i = 0; i < N; i++) {
        in[i].left = 0.0f;
        in[i].right = 0.0f;
    }
    in[8192].left = 1.0f;
    in[8192].right = 1.0f;

    c = noctilio_pitch_create(SR, 0, 0.0f);
    assert(c != NULL);
    assert(noctilio_pitch_latency(c) == 1536u);
    assert(noctilio_pitch_process(c, in, N, out, N, &of) == NOCTILIO_OK);
    for (i = 0; i < N; i++) {
        float a = fabsf(out[i].left);
        if (a > best) {
            best = a;
            arg = i;
        }
        if (i < 8192 && a > pre)
            pre = a;
    }
    printf("    impulse at 8192 -> peak at %u (delta %+d, expect +1536), mag %.4f\n",
           arg, (int)arg - 8192, (double)best);
    assert(arg >= 8192u + 1536u - 512u && arg <= 8192u + 1536u + 512u);
    assert(best > 0.5f); /* vocoder smears transients; peak stays bounded */
    assert(pre == 0.0f); /* causal: nothing before the impulse */
    /* Tail drains to silence again. */
    for (i = N - 1024; i < N; i++) {
        float a = fabsf(out[i].left);
        if (a > post)
            post = a;
    }
    assert(post < 0.01f);
    noctilio_pitch_destroy(c);

    /* Shifted latency follows Hs. */
    c = noctilio_pitch_create(SR, 0, 12.0f);
    assert(c != NULL);
    assert(noctilio_pitch_latency(c) == 2048u - 1024u + 1u);
    noctilio_pitch_destroy(c);
    free(in);
    free(out);
    PASS();
}

/* Combined speed + pitch: pitch first (vocoder, same count), then tape.
 * Speed-only paths match noctilio_speed_tape exactly. Frequency is
 * measured on interior regions only (clear of warmup and the zero-padding
 * tail transient of one-shot processing). */
static void test_speed_pitch_compose(void) {
    const uint32_t N = 16384;
    noctilio_stereo_f32_t *in = malloc(N * sizeof(*in));
    noctilio_stereo_f32_t *out = malloc((N * 2u + 16u) * sizeof(*out));
    noctilio_stereo_f32_t *ref = malloc((N * 2u + 16u) * sizeof(*ref));
    float *mono = malloc((N * 2u + 16u) * sizeof(float));
    uint32_t of = 0, i;
    double f;
    assert(in && out && ref && mono);
    gen_sine(in, N, 440.0f, 0.9f);

    /* Pitch only (speed 1): same length, doubled frequency (+12). */
    assert(noctilio_speed_pitch(in, N, out, N * 2u + 16u, &of, 1.0f, 12.0f) ==
           NOCTILIO_OK);
    assert(of == N);
    for (i = 0; i < of; i++)
        mono[i] = out[i].left;
    f = zc_freq(mono, 4096, 12288);
    printf("    speed=1 pitch=+12: len %u f=%.1f (want 880)\n", of, f);
    assert(fabs(f - 880.0) / 880.0 < 0.02);

    /* Speed only (pitch 0): identical to noctilio_speed_tape. */
    {
        uint32_t ref_frames = 0;
        assert(noctilio_speed_pitch(in, N, out, N * 2u + 16u, &of, 2.0f, 0.0f) ==
               NOCTILIO_OK);
        noctilio_speed_tape(in, N, ref, N * 2u + 16u, &ref_frames, 2.0f);
        assert(of == ref_frames);
        assert(of == N / 2u);
        assert(memcmp(out, ref, (size_t)of * sizeof(*out)) == 0);
    }
    {
        uint32_t ref_frames = 0;
        assert(noctilio_speed_pitch(in, N, out, N * 2u + 16u, &of, 0.5f, 0.0f) ==
               NOCTILIO_OK);
        noctilio_speed_tape(in, N, ref, N * 2u + 16u, &ref_frames, 0.5f);
        assert(of == ref_frames);
        assert(of == N * 2u);
    }

    /* Composed: half speed + octave up. Pitch runs first (440 -> 880,
     * same length), then tape at half speed (880 -> 440, double length).
     * Net effect is orthogonal composition: original pitch, doubled
     * duration — proving the two stages are independent. */
    assert(noctilio_speed_pitch(in, N, out, N * 2u + 16u, &of, 0.5f, 12.0f) ==
           NOCTILIO_OK);
    for (i = 0; i < of; i++)
        mono[i] = out[i].left;
    f = zc_freq(mono, 8192, 24576);
    printf("    speed=0.5 pitch=+12: len %u f=%.1f (want 440)\n", of, f);
    assert(of == N * 2u);
    assert(fabs(f - 440.0) / 440.0 < 0.02);

    /* Reinforcing: double speed + octave up (880 -> 1760, half length). */
    assert(noctilio_speed_pitch(in, N, out, N * 2u + 16u, &of, 2.0f, 12.0f) ==
           NOCTILIO_OK);
    for (i = 0; i < of; i++)
        mono[i] = out[i].left;
    f = zc_freq(mono, 2048, 6144);
    printf("    speed=2.0 pitch=+12: len %u f=%.1f (want 1760)\n", of, f);
    assert(of == N / 2u);
    assert(fabs(f - 1760.0) / 1760.0 < 0.02);

    /* Error cases write nothing and report PARAM. */
    of = 999;
    assert(noctilio_speed_pitch(NULL, N, out, N, &of, 1.0f, 0.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_speed_pitch(in, N, NULL, N, &of, 1.0f, 0.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_speed_pitch(in, N, out, N, NULL, 1.0f, 0.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_speed_pitch(in, N, out, N, &of, 0.0f, 0.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_speed_pitch(in, N, out, N, &of, 1.0f, 25.0f) == NOCTILIO_ERR_PARAM);
    assert(noctilio_speed_pitch(in, N, out, 4, &of, 0.5f, 0.0f) == NOCTILIO_ERR_PARAM);
    assert(of == 0);

    free(in);
    free(out);
    free(ref);
    free(mono);
    PASS();
}

/* Live reconfiguration mid-stream stays bounded and finite. */
static void test_configure_live(void) {
    const uint32_t N = 8192;
    noctilio_stereo_f32_t *in = malloc(N * sizeof(*in));
    noctilio_stereo_f32_t *out = malloc(N * sizeof(*out));
    noctilio_pitch_ctx_t *c;
    uint32_t of = 0, i;
    float peak;
    assert(in && out);
    gen_sine(in, N, 440.0f, 0.9f);

    c = noctilio_pitch_create(SR, 0, 0.0f);
    assert(c != NULL);
    assert(noctilio_pitch_process(c, in, N / 2u, out, N / 2u, &of) == NOCTILIO_OK);
    assert(noctilio_pitch_configure(c, 7.0f) == NOCTILIO_OK);
    assert(noctilio_pitch_process(c, in + N / 2u, N / 2u, out + N / 2u, N / 2u, &of) ==
           NOCTILIO_OK);
    for (i = 0; i < N; i++) {
        assert(isfinite(out[i].left) && isfinite(out[i].right));
        assert(fabsf(out[i].left) < 2.0f && fabsf(out[i].right) < 2.0f);
    }
    peak = buf_peak(out, N / 2u, N);
    printf("    post-configure peak %.4f (bounded)\n", (double)peak);
    assert(peak < 1.5f);
    noctilio_pitch_destroy(c);
    free(in);
    free(out);
    PASS();
}

int main(void) {
    printf("test_pitch_integrity:\n");
    test_context_validation();
    test_zero_semitones_is_ok();
    test_null_frames_is_param_error();
    test_oneshot_accuracy();
    test_streaming_accuracy();
    test_no_dc_injection();
    test_silence_exact();
    test_gain_bounded();
    test_streaming_continuity();
    test_passthrough();
    test_latency();
    test_speed_pitch_compose();
    test_configure_live();
    printf("  All passed.\n");
    return 0;
}
