/**
 * @file test_resample.c
 * @brief Tests for the Noctilio resampler: audio-level regression coverage
 * (upsampling counts, inter-buffer continuity, out-of-bounds safety) plus
 * the basic API-level smoke tests (unity, half-speed, tape speed).
 *
 * Consolidates the former test_resample.c and test_resample_continuity.c
 * with zero assertions lost. The legacy one-shot tests set hold_tail=true
 * to keep their historical held-final-sample counts; the streaming tests
 * use the zeroed default (hold_tail=false), which defers a tap whose right
 * neighbour is in the next buffer so a fractional split is bit-identical
 * to an unsplit render. Both modes also report consumed input frames.
 */

#include "noctilio/noctilio.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Distinct L/R so channel handling is exercised. */
static void fill_stream(noctilio_stereo_f32_t *x, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        float t = (float)i;
        x[i].left = sinf(t * 0.37f) * 0.8f + t * 0.01f;
        x[i].right = cosf(t * 0.23f) * 0.6f - t * 0.02f;
    }
}

/* Primary: continuity — downsampling: ratio 1.5, 16 then 16 == 32 once. */
static void test_continuity_downsample(void) {
    noctilio_stereo_f32_t x[32];
    fill_stream(x, 32);

    noctilio_stereo_f32_t out_once[64];
    noctilio_stereo_f32_t out_a[64];
    noctilio_stereo_f32_t out_b[64];

    uint32_t once_consumed = 0, a_consumed = 0, b_consumed = 0;

    /* One call over 32 frames */
    noctilio_resampler_t r1 = {.ratio = 1.5f, .position = 0.0f, .hold_tail = true};
    uint32_t once_frames = 0;
    noctilio_resample_linear(&r1, x, 32, out_once, 64, &once_frames, &once_consumed);
    assert(once_frames > 0);

    /* Two calls over 16 + 16 contiguous frames */
    noctilio_resampler_t r2 = {.ratio = 1.5f, .position = 0.0f, .hold_tail = true};
    uint32_t a_frames = 0, b_frames = 0;
    noctilio_resample_linear(&r2, x, 16, out_a, 64, &a_frames, &a_consumed);

    /* A5: after the first call the fractional read position must be the
     * surplus beyond the consumed buffer (16.5 - 16 = 0.5). */
    assert(fabsf(r2.position - 0.5f) < 1e-6f);

    noctilio_resample_linear(&r2, x + 16, 16, out_b, 64, &b_frames, &b_consumed);

    assert(a_frames + b_frames == once_frames);
    assert(memcmp(out_a, out_once, (size_t)a_frames * sizeof(out_a[0])) == 0);
    assert(memcmp(out_b, out_once + a_frames, (size_t)b_frames * sizeof(out_b[0])) == 0);
    PASS();
}

/* Continuity — upsampling with an exact boundary phase: ratio 2.0 is
 * integer-positioned, so the split between the two calls falls exactly on
 * an input frame and the concatenation is bit-identical to one call. The
 * fractional-phase split is covered below (no longer conceded). */
static void test_continuity_upsample(void) {
    noctilio_stereo_f32_t x[32];
    fill_stream(x, 32);

    noctilio_stereo_f32_t out_once[64];
    noctilio_stereo_f32_t out_a[64];
    noctilio_stereo_f32_t out_b[64];

    uint32_t once_consumed = 0, a_consumed = 0, b_consumed = 0;
    noctilio_resampler_t r1 = {.ratio = 2.0f, .position = 0.0f, .hold_tail = true};
    uint32_t once_frames = 0;
    noctilio_resample_linear(&r1, x, 32, out_once, 64, &once_frames, &once_consumed);

    noctilio_resampler_t r2 = {.ratio = 2.0f, .position = 0.0f, .hold_tail = true};
    uint32_t a_frames = 0, b_frames = 0;
    noctilio_resample_linear(&r2, x, 16, out_a, 64, &a_frames, &a_consumed);
    noctilio_resample_linear(&r2, x + 16, 16, out_b, 64, &b_frames, &b_consumed);

    assert(a_frames + b_frames == once_frames);
    assert(memcmp(out_a, out_once, (size_t)a_frames * sizeof(out_a[0])) == 0);
    assert(memcmp(out_b, out_once + a_frames, (size_t)b_frames * sizeof(out_b[0])) == 0);
    PASS();
}

/* The previously conceded case: ratio 0.5, split at 16+16. The old code
 * held x[15] for the tap at 15.5; the cached boundary frame now supplies
 * x[16] as the right neighbour, so the concatenation is byte-identical to
 * one 32-frame call. Consumed counts prove both halves were fully taken. */
static void test_fractional_split_continuity(void) {
    noctilio_stereo_f32_t x[32];
    fill_stream(x, 32);

    noctilio_stereo_f32_t out_once[64], out_a[64], out_b[64];
    uint32_t once_frames = 0, a_frames = 0, b_frames = 0;
    uint32_t once_consumed = 0, a_consumed = 0, b_consumed = 0;

    noctilio_resampler_t one = {.ratio = 0.5f, .position = 0.0f};
    noctilio_resample_linear(&one, x, 32, out_once, 64, &once_frames, &once_consumed);
    assert(once_frames == 62);
    assert(once_consumed == 32);

    noctilio_resampler_t split = {.ratio = 0.5f, .position = 0.0f};
    noctilio_resample_linear(&split, x, 16, out_a, 64, &a_frames, &a_consumed);
    /* Input exhaustion caches the trailing pair: next buffer is x + 16. */
    assert(a_consumed == 16);
    assert(a_frames == 30);
    noctilio_resample_linear(&split, x + 16, 16, out_b, 64, &b_frames, &b_consumed);
    assert(b_consumed == 16);

    assert(a_frames + b_frames == once_frames);
    assert(memcmp(out_a, out_once, (size_t)a_frames * sizeof(out_a[0])) == 0);
    assert(memcmp(out_b, out_once + a_frames, (size_t)b_frames * sizeof(out_b[0])) == 0);
    PASS();
}

/* Uneven split at a non-half-integer ratio: the first call ends with a
 * negative relative phase (-0.5), which must interpolate across the cached
 * boundary frame instead of restarting at the new buffer. */
static void test_fractional_split_uneven(void) {
    noctilio_stereo_f32_t x[32];
    fill_stream(x, 32);

    noctilio_stereo_f32_t out_once[64], out_a[64], out_b[64];
    uint32_t once_frames = 0, a_frames = 0, b_frames = 0;
    uint32_t consumed = 0;

    noctilio_resampler_t one = {.ratio = 1.25f, .position = 0.0f};
    noctilio_resample_linear(&one, x, 32, out_once, 64, &once_frames, &consumed);

    noctilio_resampler_t split = {.ratio = 1.25f, .position = 0.0f};
    noctilio_resample_linear(&split, x, 13, out_a, 64, &a_frames, &consumed);
    assert(consumed == 13);
    assert(split.position < 0.0f);
    noctilio_resample_linear(&split, x + 13, 19, out_b, 64, &b_frames, &consumed);
    assert(consumed == 19);

    assert(a_frames + b_frames == once_frames);
    assert(memcmp(out_a, out_once, (size_t)a_frames * sizeof(out_a[0])) == 0);
    assert(memcmp(out_b, out_once + a_frames, (size_t)b_frames * sizeof(out_b[0])) == 0);
    PASS();
}

/* Short output: input frames not tapped are reported, not lost, and the
 * remainder re-fed at in + consumed continues the exact one-shot stream. */
static void test_short_output_consumed(void) {
    noctilio_stereo_f32_t in[16], out[16], out2[64], once[64];
    for (uint32_t i = 0; i < 16; i++) {
        in[i].left = (float)i;
        in[i].right = -(float)i;
    }

    uint32_t first_frames = 0, first_consumed = 99;
    noctilio_resampler_t r = {.ratio = 0.5f, .position = 0.0f};
    noctilio_resample_linear(&r, in, 16, out, 4, &first_frames, &first_consumed);

    assert(first_frames == 4);
    assert(first_consumed == 2); /* 4 taps at 0.5 cover only frames 0..1 */
    assert(first_consumed < 16);

    uint32_t rest_frames = 0, rest_consumed = 0;
    noctilio_resample_linear(&r, in + first_consumed, 16 - first_consumed, out2, 64, &rest_frames,
                             &rest_consumed);
    assert(rest_consumed == 16 - first_consumed);

    uint32_t once_frames = 0, once_consumed = 0;
    noctilio_resampler_t one = {.ratio = 0.5f, .position = 0.0f};
    noctilio_resample_linear(&one, in, 16, once, 64, &once_frames, &once_consumed);

    assert(first_frames + rest_frames == once_frames);
    assert(memcmp(out, once, (size_t)first_frames * sizeof(out[0])) == 0);
    assert(memcmp(out2, once + first_frames, (size_t)rest_frames * sizeof(out2[0])) == 0);
    PASS();
}

/* Ratio 0.5 over 16 input frames must yield 32 out frames (legacy mode). */
static void test_upsample_doubles_output(void) {
    noctilio_stereo_f32_t in[16];
    noctilio_stereo_f32_t out[64];
    for (uint32_t i = 0; i < 16; i++) {
        in[i].left = (float)i;   /* linear ramp L */
        in[i].right = -(float)i; /* linear ramp R */
    }

    noctilio_resampler_t res = {.ratio = 0.5f, .position = 0.0f, .hold_tail = true};
    uint32_t out_frames = 0, consumed = 0;
    noctilio_resample_linear(&res, in, 16, out, 64, &out_frames, &consumed);

    /* The A4 bug: output was clamped to in_frames (16). Correct: 32. */
    assert(out_frames == 32);
    assert(consumed == 16);

    /* Sample-exact checks on the linear ramp: read positions 0, 0.5, ...
     * The final partial tap has no neighbour in a 16-frame buffer, so the
     * last frame is held (out[30] and out[31] both sample X[15]). */
    assert(fabsf(out[0].left - 0.0f) < 1e-6f);
    assert(fabsf(out[1].left - 0.5f) < 1e-6f);
    assert(fabsf(out[2].left - 1.0f) < 1e-6f);
    assert(fabsf(out[3].left - 1.5f) < 1e-6f);
    assert(fabsf(out[29].left - 14.5f) < 1e-6f);
    assert(fabsf(out[30].left - 15.0f) < 1e-6f);
    assert(fabsf(out[31].left - 15.0f) < 1e-6f);
    assert(fabsf(out[0].right - 0.0f) < 1e-6f);
    assert(fabsf(out[1].right + 0.5f) < 1e-6f);
    assert(fabsf(out[31].right + 15.0f) < 1e-6f);
    PASS();
}

/* The resampler never writes beyond out_capacity. */
static void test_capacity_guard(void) {
    noctilio_stereo_f32_t in[16];
    fill_stream(in, 16);

    /* Canary: 8 frames of out are writable, the rest must stay untouched. */
    noctilio_stereo_f32_t out[16];
    for (uint32_t i = 0; i < 16; i++) {
        out[i].left = 1234.5f;
        out[i].right = -987.25f;
    }

    noctilio_resampler_t res = {.ratio = 0.5f, .position = 0.0f, .hold_tail = true};
    uint32_t out_frames = 0, consumed = 0;
    noctilio_resample_linear(&res, in, 16, out, 8, &out_frames, &consumed);

    assert(out_frames == 8); /* hit capacity, not input end */
    assert(consumed == 4);   /* 8 taps at 0.5 consume frames 0..3 */
    for (uint32_t i = 8; i < 16; i++) {
        assert(out[i].left == 1234.5f);
        assert(out[i].right == -987.25f);
    }
    PASS();
}

static void test_resample_unity(void) {
    noctilio_stereo_f32_t in[4] = {{1.0f, -1.0f}, {2.0f, -2.0f}, {3.0f, -3.0f}, {4.0f, -4.0f}};
    noctilio_stereo_f32_t out[8];
    noctilio_resampler_t res = {.ratio = 1.0f, .position = 0.0f, .hold_tail = true};
    uint32_t out_frames, consumed;

    noctilio_resample_linear(&res, in, 4, out, 8, &out_frames, &consumed);

    /* At ratio 1.0, output should equal input */
    assert(out_frames == 4);
    assert(fabsf(out[0].left - 1.0f) < 1e-5f);
    assert(fabsf(out[3].left - 4.0f) < 1e-5f);
    PASS();
}

static void test_resample_half_speed(void) {
    noctilio_stereo_f32_t in[8];
    noctilio_stereo_f32_t out[8];
    for (int i = 0; i < 8; i++) {
        in[i].left = (float)i;
        in[i].right = (float)i;
    }

    noctilio_resampler_t res = {.ratio = 2.0f, .position = 0.0f, .hold_tail = true};
    uint32_t out_frames, consumed;

    noctilio_resample_linear(&res, in, 8, out, 8, &out_frames, &consumed);

    /* Ratio 2.0 means output is half the input length */
    assert(out_frames == 4);
    PASS();
}

static void test_speed_tape(void) {
    noctilio_stereo_f32_t in[16];
    noctilio_stereo_f32_t out[16];
    for (int i = 0; i < 16; i++) {
        in[i].left = sinf((float)i * 0.5f);
        in[i].right = in[i].left;
    }

    uint32_t out_frames;
    noctilio_speed_tape(in, 16, out, 16, &out_frames, 2.0f);

    /* 2x speed should produce ~8 frames */
    assert(out_frames > 0);
    assert(out_frames <= 8);
    PASS();
}

int main(void) {
    printf("test_resample:\n");
    test_continuity_downsample();
    test_continuity_upsample();
    test_fractional_split_continuity();
    test_fractional_split_uneven();
    test_short_output_consumed();
    test_upsample_doubles_output();
    test_capacity_guard();
    test_resample_unity();
    test_resample_half_speed();
    test_speed_tape();
    printf("  All passed.\n");
    return 0;
}
