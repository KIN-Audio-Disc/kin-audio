/**
 * @file test_fft.c
 * @brief Tests for Noctilio FFT.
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

static void test_fft_plan_create(void) {
    noctilio_fft_plan_t *plan = noctilio_fft_plan_create(64);
    assert(plan != NULL);
    assert(plan->n == 64);
    assert(plan->log2_n == 6);
    noctilio_fft_plan_destroy(plan);
    PASS();
}

static void test_fft_plan_invalid(void) {
    /* Non-power-of-2 should fail */
    assert(noctilio_fft_plan_create(0) == NULL);
    assert(noctilio_fft_plan_create(3) == NULL);
    assert(noctilio_fft_plan_create(7) == NULL);
    assert(noctilio_fft_plan_create(8193) == NULL);
    PASS();
}

static void test_fft_dc(void) {
    noctilio_fft_plan_t *plan = noctilio_fft_plan_create(8);
    assert(plan != NULL);

    /* DC signal: all real = 1, all imag = 0 */
    float data[16] = { 1,0, 1,0, 1,0, 1,0, 1,0, 1,0, 1,0, 1,0 };

    noctilio_fft_forward(plan, data);

    /* FFT of DC: bin 0 = N (=8), all others = 0 */
    assert(fabsf(data[0] - 8.0f) < 1e-5f); /* real part of bin 0 */
    assert(fabsf(data[1]) < 1e-5f);         /* imag part of bin 0 */

    for (int k = 1; k < 8; k++) {
        assert(fabsf(data[k*2]) < 1e-5f);   /* real */
        assert(fabsf(data[k*2+1]) < 1e-5f); /* imag */
    }

    noctilio_fft_plan_destroy(plan);
    PASS();
}

static void test_fft_sine_frequency(void) {
    noctilio_fft_plan_t *plan = noctilio_fft_plan_create(64);
    assert(plan != NULL);

    /* Single-bin sinusoid at bin 4 */
    float data[128];
    for (int i = 0; i < 64; i++) {
        data[i*2]   = cosf(2.0f * (float)M_PI * 4.0f * i / 64.0f);
        data[i*2+1] = sinf(2.0f * (float)M_PI * 4.0f * i / 64.0f);
    }

    noctilio_fft_forward(plan, data);

    /* Bin 4 should have magnitude N=64 */
    float mag_bin4 = sqrtf(data[8]*data[8] + data[9]*data[9]);
    assert(fabsf(mag_bin4 - 64.0f) < 1e-3f);

    /* Other bins should be ~0 */
    for (int k = 0; k < 64; k++) {
        if (k == 4) continue;
        float mag = sqrtf(data[k*2]*data[k*2] + data[k*2+1]*data[k*2+1]);
        assert(mag < 0.1f);
    }

    noctilio_fft_plan_destroy(plan);
    PASS();
}

static void test_fft_roundtrip(void) {
    noctilio_fft_plan_t *plan = noctilio_fft_plan_create(32);
    assert(plan != NULL);

    float orig[64];
    float data[64];

    /* Random-ish signal */
    for (int i = 0; i < 32; i++) {
        orig[i*2]   = (float)(i % 7) / 7.0f - 0.5f;
        orig[i*2+1] = (float)(i % 5) / 5.0f - 0.5f;
    }
    memcpy(data, orig, sizeof(data));

    noctilio_fft_forward(plan, data);
    noctilio_fft_inverse(plan, data);

    /* Should recover original signal */
    for (int i = 0; i < 64; i++) {
        assert(fabsf(data[i] - orig[i]) < 1e-4f);
    }

    noctilio_fft_plan_destroy(plan);
    PASS();
}

int main(void) {
    printf("test_fft:\n");
    test_fft_plan_create();
    test_fft_plan_invalid();
    test_fft_dc();
    test_fft_sine_frequency();
    test_fft_roundtrip();
    printf("  All passed.\n");
    return 0;
}
