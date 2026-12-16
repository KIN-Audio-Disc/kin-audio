/**
 * @file test_biquad.c
 * @brief Tests for Noctilio biquad filter design and processing.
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

static void test_biquad_lowpass_passthrough(void) {
    /* Low Nyquist LPF should pass low frequencies unchanged */
    noctilio_biquad_t f;
    noctilio_biquad_design(&f, 0, 10000.0f, 0.707f, 0.0f, 48000.0f);
    noctilio_biquad_reset(&f);

    /* Feed a 100 Hz tone — should pass through with minimal attenuation */
    noctilio_stereo_f32_t buf[256];
    for (int i = 0; i < 256; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = sinf(2.0f * (float)M_PI * 100.0f * t);
        buf[i].right = buf[i].left;
    }

    noctilio_biquad_process_stereo(&f, buf, 256);

    /* After settling, amplitude should be close to 1.0 */
    float peak = 0.0f;
    for (int i = 128; i < 256; i++) {
        float abs_l = buf[i].left < 0 ? -buf[i].left : buf[i].left;
        if (abs_l > peak) peak = abs_l;
    }
    assert(peak > 0.9f);
    PASS();
}

static void test_biquad_lowpass_reject(void) {
    /* Low Nyquist LPF should reject high frequencies */
    noctilio_biquad_t f;
    noctilio_biquad_design(&f, 0, 1000.0f, 0.707f, 0.0f, 48000.0f);
    noctilio_biquad_reset(&f);

    /* Feed a 10000 Hz tone — should be strongly attenuated */
    noctilio_stereo_f32_t buf[256];
    for (int i = 0; i < 256; i++) {
        float t = (float)i / 48000.0f;
        buf[i].left = sinf(2.0f * (float)M_PI * 10000.0f * t);
        buf[i].right = buf[i].left;
    }

    noctilio_biquad_process_stereo(&f, buf, 256);

    /* After settling, amplitude should be well below 0.5 */
    float peak = 0.0f;
    for (int i = 128; i < 256; i++) {
        float abs_l = buf[i].left < 0 ? -buf[i].left : buf[i].left;
        if (abs_l > peak) peak = abs_l;
    }
    assert(peak < 0.3f);
    PASS();
}

static void test_biquad_highpass(void) {
    /* High pass should reject DC */
    noctilio_biquad_t f;
    noctilio_biquad_design(&f, 1, 1000.0f, 0.707f, 0.0f, 48000.0f);
    noctilio_biquad_reset(&f);

    noctilio_stereo_f32_t buf[256];
    for (int i = 0; i < 256; i++) {
        buf[i].left = 1.0f; /* DC */
        buf[i].right = 1.0f;
    }

    noctilio_biquad_process_stereo(&f, buf, 256);

    /* After settling, output should be near zero */
    float peak = 0.0f;
    for (int i = 128; i < 256; i++) {
        float abs_l = buf[i].left < 0 ? -buf[i].left : buf[i].left;
        if (abs_l > peak) peak = abs_l;
    }
    assert(peak < 0.01f);
    PASS();
}

/* I11: a decaying tail must reach EXACT zero state within a bounded
 * number of silent samples, not crawl in denormal range forever. A
 * high-Q notch rings for tens of thousands of samples; without the
 * explicit per-call saturation-to-zero the TDF2 state sticks at a
 * non-zero denormal (rounding to the nearest bottom denormal instead of
 * decaying past it) and this assertion fails. */
static void test_denormal_tail_reaches_zero(void) {
  noctilio_biquad_t f;
  /* High-Q notch at 1 kHz: pole radius ~0.9935, so the tail is still
   * ~1e-38 (denormal territory) after ~13k silent samples and would
   * crawl below that without the flush. */
  noctilio_biquad_design(&f, NOCTILIO_BIQUAD_NOTCH, 1000.0f, 10.0f, 0.0f,
                         48000.0f);

  /* Impulse to excite the resonance. */
  noctilio_stereo_f32_t kick[1] = {{1.0f, -1.0f}};
  noctilio_biquad_process_stereo(&f, kick, 1);
  /* State must be non-trivial right after the kick (sanity: the test
   * actually exercises a decay, not a filter that stayed at rest). */
  assert(f.z1 != 0.0f || f.z2 != 0.0f);

  /* Two seconds of silence in DMA-sized chunks — bounded. The buffer is
   * re-zeroed every call: process_stereo is in-place, so a reused buffer
   * would re-feed the previous outputs as new input (a feedback loop that
   * sustains the tail and would fail the assertion for the wrong reason). */
  noctilio_stereo_f32_t silence[256];
  for (int c = 0; c < 375; c++) { /* 375 * 256 = 96000 frames */
    memset(silence, 0, sizeof(silence));
    noctilio_biquad_process_stereo(&f, silence, 256);
  }

  /* Exact zero, all four delays. Not "small": exactly 0.0f. */
  assert(f.z1 == 0.0f);
  assert(f.z2 == 0.0f);
  assert(f.z1_r == 0.0f);
  assert(f.z2_r == 0.0f);
  PASS();
}

static void test_biquad_reset(void) {
    noctilio_biquad_t f;
    noctilio_biquad_design(&f, 0, 1000.0f, 0.707f, 0.0f, 48000.0f);

    /* Process some data to create state */
    noctilio_stereo_f32_t buf[32];
    memset(buf, 0, sizeof(buf));
    noctilio_biquad_process_stereo(&f, buf, 32);

    /* Reset should zero the state */
    noctilio_biquad_reset(&f);
    assert(fabsf(f.z1) < 1e-10f);
    assert(fabsf(f.z2) < 1e-10f);
    assert(fabsf(f.z1_r) < 1e-10f);
    assert(fabsf(f.z2_r) < 1e-10f);
    PASS();
}

int main(void) {
    printf("test_biquad:\n");
    test_biquad_lowpass_passthrough();
    test_biquad_lowpass_reject();
    test_biquad_highpass();
    test_denormal_tail_reaches_zero();
    test_biquad_reset();
    printf("  All passed.\n");
    return 0;
}
