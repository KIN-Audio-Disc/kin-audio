/**
 * @file test_window.c
 * @brief Tests for Noctilio window functions.
 */

#include "noctilio/noctilio.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

#define PASS() printf("  PASS: %s\n", __func__)

static void test_hann_endpoints(void) {
    float buf[64];
    noctilio_window_generate(NOCTILIO_WINDOW_HANN, buf, 64);

    /* Hann window: endpoints should be 0.0 */
    assert(fabsf(buf[0]) < 1e-6f);
    assert(fabsf(buf[63]) < 1e-6f);
    PASS();
}

static void test_hann_center(void) {
    float buf[64];
    noctilio_window_generate(NOCTILIO_WINDOW_HANN, buf, 64);

    /* Center should be ~1.0 (Hann on even-length has slight asymmetry) */
    assert(fabsf(buf[32] - 1.0f) < 0.01f);
    PASS();
}

static void test_hamming_endpoints(void) {
    float buf[64];
    noctilio_window_generate(NOCTILIO_WINDOW_HAMMING, buf, 64);

    /* Hamming: endpoints should be ~0.08 */
    assert(fabsf(buf[0] - 0.08f) < 0.01f);
    assert(fabsf(buf[63] - 0.08f) < 0.01f);
    PASS();
}

static void test_blackman_harris_endpoints(void) {
    float buf[256];
    noctilio_window_generate(NOCTILIO_WINDOW_BLACKMAN_HARRIS, buf, 256);

    /* Blackman-Harris: endpoints should be very close to 0 */
    assert(fabsf(buf[0]) < 0.001f);
    assert(fabsf(buf[255]) < 0.001f);
    PASS();
}

static void test_rectangular_all_ones(void) {
    float buf[32];
    noctilio_window_generate(NOCTILIO_WINDOW_RECTANGULAR, buf, 32);

    for (int i = 0; i < 32; i++) {
        assert(fabsf(buf[i] - 1.0f) < 1e-6f);
    }
    PASS();
}

static void test_window_symmetry(void) {
    /* All windows should be symmetric: buf[i] ≈ buf[n-1-i] */
    float buf[64];
    noctilio_window_type_t types[] = {
        NOCTILIO_WINDOW_HANN,
        NOCTILIO_WINDOW_HAMMING,
        NOCTILIO_WINDOW_BLACKMAN,
        NOCTILIO_WINDOW_BLACKMAN_HARRIS,
        NOCTILIO_WINDOW_KAISER,
    };

    for (int t = 0; t < 5; t++) {
        noctilio_window_generate(types[t], buf, 64);
        for (int i = 0; i < 32; i++) {
            assert(fabsf(buf[i] - buf[63 - i]) < 1e-5f);
        }
    }
    PASS();
}

static void test_kaiser_shape(void) {
    /* Odd length so a tap lands exactly on the window centre. */
    float buf[65];
    noctilio_window_generate(NOCTILIO_WINDOW_KAISER, buf, 65);

    /* Symmetry: buf[i] == buf[n-1-i] (mirror around the centre). */
    for (int i = 0; i < 65; i++) {
        assert(fabsf(buf[i] - buf[64 - i]) < 1e-6f);
    }

    /* Centre tap is exactly 1.0: at r == 0 the numerator evaluates
     * I0(beta) with the same routine and argument as the denominator. */
    assert(buf[32] == 1.0f);

    /* Peak at the centre, decaying monotonically toward both ends. */
    for (int i = 0; i < 65; i++) {
        assert(buf[i] <= buf[32]);
        if (i < 32)
            assert(buf[i] <= buf[i + 1]);
        if (i > 32)
            assert(buf[i] <= buf[i - 1]);
    }

    /* Endpoints equal, small and positive: I0(0)/I0(6) ~= 0.0149. */
    assert(buf[0] == buf[64]);
    assert(buf[0] > 0.0f && buf[0] < 0.02f);
    PASS();
}

/* Periodic window variants (for overlap-add resynthesis). Sampling at
 * x = i/n: the endpoint is implied (w[n] == w[0]) rather than stored. */
static void test_periodic_hann_shape(void) {
    float buf[64];
    noctilio_window_generate_periodic(NOCTILIO_WINDOW_HANN, buf, 64);

    /* w[0] == 0, last tap near zero but nonzero (endpoint implied). */
    assert(buf[0] == 0.0f);
    assert(buf[63] > 0.0f && buf[63] < 0.01f);
    /* Periodic symmetry: w[i] == w[n-i] (NOT w[n-1-i] like symmetric). */
    for (int i = 1; i < 64; i++)
        assert(fabsf(buf[i] - buf[64 - i]) < 1e-5f);
    /* Centre ~1.0. */
    assert(fabsf(buf[32] - 1.0f) < 1e-5f);
    PASS();
}

static void test_periodic_differs_from_symmetric(void) {
    float sym[64], per[64];
    noctilio_window_generate(NOCTILIO_WINDOW_HANN, sym, 64);
    noctilio_window_generate_periodic(NOCTILIO_WINDOW_HANN, per, 64);
    /* Same family, different sampling: last tap differs markedly. */
    assert(sym[63] == 0.0f);
    assert(per[63] > 0.0f);
    assert(fabsf(per[63] - sym[63]) > 0.001f);
    /* Interior taps agree closely (same shape, slightly shifted grid). */
    assert(fabsf(per[32] - sym[32]) < 0.02f);
    PASS();
}

static void test_periodic_hann_ola_flat(void) {
    /* The whole point of periodic windows: at hop n/4 the overlapping
     * frames sum to exactly 2.0 at every sample (WOLA: squares sum to
     * exactly 1.5). A symmetric window does NOT satisfy this. */
    enum { N = 2048, H = 512 };
    static float win[N];
    int pos, f;
    noctilio_window_generate_periodic(NOCTILIO_WINDOW_HANN, win, N);
    for (pos = 0; pos < N; pos++) {
        double s = 0.0, q = 0.0;
        for (f = 0; f < 4; f++) {
            int idx = pos - f * H;
            idx %= N;
            if (idx < 0)
                idx += N;
            s += win[idx];
            q += (double)win[idx] * (double)win[idx];
        }
        assert(fabs(s - 2.0) < 1e-5);
        assert(fabs(q - 1.5) < 1e-5);
    }
    PASS();
}

static void test_periodic_rectangular(void) {
    float buf[32];
    noctilio_window_generate_periodic(NOCTILIO_WINDOW_RECTANGULAR, buf, 32);
    for (int i = 0; i < 32; i++)
        assert(buf[i] == 1.0f);
    PASS();
}

static void test_periodic_null_guards(void) {
    float buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    /* NULL buffer / zero length: no crash, no write. */
    noctilio_window_generate_periodic(NOCTILIO_WINDOW_HANN, NULL, 8);
    noctilio_window_generate_periodic(NOCTILIO_WINDOW_HANN, buf, 0);
    for (int i = 0; i < 8; i++)
        assert(buf[i] == (float)(i + 1));
    PASS();
}

int main(void) {
    printf("test_window:\n");
    test_hann_endpoints();
    test_hann_center();
    test_hamming_endpoints();
    test_blackman_harris_endpoints();
    test_rectangular_all_ones();
    test_window_symmetry();
    test_kaiser_shape();
    test_periodic_hann_shape();
    test_periodic_differs_from_symmetric();
    test_periodic_hann_ola_flat();
    test_periodic_rectangular();
    test_periodic_null_guards();
    printf("  All passed.\n");
    return 0;
}
