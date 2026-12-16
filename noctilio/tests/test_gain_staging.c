/**
 * @file test_gain_staging.c
 * @brief Sample-level regression tests for gain staging across the engine.
 *
 * Regression for the -6.02 dB defect (measured, not theoretical). The
 * equal-power pan law was applied TWICE to stereo material — once per track
 * in noctilio_process() (src/core/mixer.c) and again on the master bus in
 * noctilio_bus_process() (src/core/bus.c). Each contributes 1/sqrt(2) ≈
 * 0.7071 at centre, so a full-scale centred STEREO render came out at 0.25
 * peak (0.5 · 0.7071 · 0.7071) — exactly -6.02 dB.
 *
 *   Measured before the fix:
 *     noctilio_bus_process alone: 0.5 DC in  -> 0.353553 out  (one pan law)
 *     full render path:           0.5 tone   -> 0.250000 peak (two pan laws)
 *
 * The fix keeps the equal-power pan law for MONO placement and adds an
 * attenuate-only BALANCE law (unity at centre, never above unity) for
 * stereo material — the master bus "pan" is a balance, and a track uses the
 * pan law only when its source is mono (channels == 1). A centred stereo
 * render is now exactly unity (0 dB).
 *
 * Every assertion here is on AUDIO SAMPLES, not API state.
 */

#include "noctilio/noctilio.h"

#include "noc_test_tmp.h"
#include "noctilio_internal.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const uint32_t k_sr = 48000;
static const uint32_t k_buf = 256;
static const uint32_t k_blocks = 2048; /* frames per generated file */

/* ── Helpers ──────────────────────────────────────────────────────────── */

/* Write a WAV whose L and R carry the SAME signal (i.e. mono content in a
 * stereo container — exactly what an upmixed mono source looks like at the
 * engine input). Returns the peak magnitude of the generated float buffer. */
static float write_tone_wav(const char *path, float amp, uint32_t frames) {
    noctilio_codec_ctx_t *enc;
    assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, k_sr, &enc) == NOCTILIO_OK);

    noctilio_stereo_f32_t *tone =
        (noctilio_stereo_f32_t *)malloc(frames * sizeof(*tone));
    assert(tone);

    float peak = 0.0f;
    for (uint32_t i = 0; i < frames; i++) {
        float t = (float)i / (float)k_sr;
        float s = amp * sinf(2.0f * (float)M_PI * 440.0f * t);
        tone[i].left = s;
        tone[i].right = s;
        if (s < 0.0f) s = -s;
        if (s > peak) peak = s;
    }

    assert(noctilio_encode_write(enc, tone, frames) == NOCTILIO_OK);
    noctilio_encode_close(enc);
    free(tone);
    return peak;
}

static noctilio_config_t make_cfg(void) {
    noctilio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = k_sr;
    cfg.buffer_frames = k_buf;
    cfg.max_tracks = 2;
    return cfg;
}

static float peak_of(const noctilio_stereo_f32_t *buf, uint32_t frames) {
    float peak = 0.0f;
    for (uint32_t i = 0; i < frames; i++) {
        float l = buf[i].left < 0.0f ? -buf[i].left : buf[i].left;
        float r = buf[i].right < 0.0f ? -buf[i].right : buf[i].right;
        if (l > peak) peak = l;
        if (r > peak) peak = r;
    }
    return peak;
}

static void energy_of(const noctilio_stereo_f32_t *buf, uint32_t frames,
                      double *e_left, double *e_right) {
    double l = 0.0, r = 0.0;
    for (uint32_t i = 0; i < frames; i++) {
        l += (double)buf[i].left * (double)buf[i].left;
        r += (double)buf[i].right * (double)buf[i].right;
    }
    *e_left = l;
    *e_right = r;
}

/* ── (a) Balance unity at centre ────────────────────────────────────────
 * This is THE regression test for the -6.02 dB bug: balance 0 must be a
 * bit-exact passthrough (gain exactly 1.0), not 0.7071. */

static void test_balance_unity_at_centre(void) {
    noctilio_stereo_f32_t buf[64];
    for (uint32_t i = 0; i < 64; i++) {
        buf[i].left = (float)(i % 7) * 0.1f - 0.3f;   /* incl. 0 and negatives */
        buf[i].right = (float)(i % 11) * 0.05f - 0.25f;
    }
    noctilio_stereo_f32_t orig[64];
    memcpy(orig, buf, sizeof(orig));

    noctilio_balance_stereo_f32(buf, 64, 0.0f);

    for (uint32_t i = 0; i < 64; i++) {
        /* Multiplying by exactly 1.0f is an IEEE identity: bit-identical. */
        assert(buf[i].left == orig[i].left);
        assert(buf[i].right == orig[i].right);
        assert(fabsf(buf[i].left - orig[i].left) < 1e-6f);
        assert(fabsf(buf[i].right - orig[i].right) < 1e-6f);
    }
    PASS();
}

/* ── (b) Balance attenuate-only ─────────────────────────────────────────
 * For every balance in [-1, 1] neither gain may exceed 1.0: no output
 * sample may ever be louder than its input. */

static void test_balance_attenuate_only(void) {
    for (float b = -1.0f; b <= 1.0f; b += 0.01f) {
        const noctilio_stereo_f32_t in = { 0.8f, -0.6f };
        noctilio_stereo_f32_t out = in;
        noctilio_balance_stereo_f32(&out, 1, b);

        /* Never above unity (tolerance only for float multiply rounding). */
        assert(fabsf(out.left) <= fabsf(in.left) + 1e-6f);
        assert(fabsf(out.right) <= fabsf(in.right) + 1e-6f);

        /* And it must match the analytic law exactly: */
        float lg = (b > 0.0f) ? (1.0f - b) : 1.0f;
        float rg = (b < 0.0f) ? (1.0f + b) : 1.0f;
        assert(lg <= 1.0f && rg <= 1.0f);
        assert(fabsf(out.left - in.left * lg) < 1e-6f);
        assert(fabsf(out.right - in.right * rg) < 1e-6f);
    }
    PASS();
}

/* ── (c) Balance extremes ───────────────────────────────────────────────
 * At +1 the left channel is ~0 and the right is unchanged; at -1 vice
 * versa. Also covers the clamp to [-1, 1]. */

static void test_balance_extremes(void) {
    const noctilio_stereo_f32_t orig[4] = {
        { 0.9f, -0.7f }, { -0.4f, 0.6f }, { 1.0f, 0.25f }, { -0.5f, -0.5f }
    };
    noctilio_stereo_f32_t buf[4];

    /* +1: left muted, right unchanged. */
    memcpy(buf, orig, sizeof(buf));
    noctilio_balance_stereo_f32(buf, 4, 1.0f);
    for (int i = 0; i < 4; i++) {
        assert(buf[i].left == 0.0f);
        assert(buf[i].right == orig[i].right);
    }

    /* -1: right muted, left unchanged. */
    memcpy(buf, orig, sizeof(buf));
    noctilio_balance_stereo_f32(buf, 4, -1.0f);
    for (int i = 0; i < 4; i++) {
        assert(buf[i].left == orig[i].left);
        assert(buf[i].right == 0.0f);
    }

    /* +0.5: left halved, right at unity. -0.5: vice versa. */
    memcpy(buf, orig, sizeof(buf));
    noctilio_balance_stereo_f32(buf, 4, 0.5f);
    for (int i = 0; i < 4; i++) {
        assert(fabsf(buf[i].left - 0.5f * orig[i].left) < 1e-6f);
        assert(buf[i].right == orig[i].right);
    }
    memcpy(buf, orig, sizeof(buf));
    noctilio_balance_stereo_f32(buf, 4, -0.5f);
    for (int i = 0; i < 4; i++) {
        assert(buf[i].left == orig[i].left);
        assert(fabsf(buf[i].right - 0.5f * orig[i].right) < 1e-6f);
    }

    /* Clamp: out-of-range balances behave as the nearest extreme. */
    memcpy(buf, orig, sizeof(buf));
    noctilio_balance_stereo_f32(buf, 4, 2.0f);
    for (int i = 0; i < 4; i++) {
        assert(buf[i].left == 0.0f);
        assert(buf[i].right == orig[i].right);
    }
    memcpy(buf, orig, sizeof(buf));
    noctilio_balance_stereo_f32(buf, 4, -2.0f);
    for (int i = 0; i < 4; i++) {
        assert(buf[i].left == orig[i].left);
        assert(buf[i].right == 0.0f);
    }
    PASS();
}

/* ── (d) End-to-end default stereo render path is unity ─────────────────
 * This is the test that would have caught the original bug: source peak
 * 0.5, everything centred at 0 dB, render peak must be ~0.5 (unity), not
 * 0.25 (-6.02 dB). */

static void test_end_to_end_stereo_unity(void) {
    char path[128];
    noc_tmp_path(path, sizeof(path), "gs_unity.wav");
    const float amp = 0.5f;
    float src_peak = write_tone_wav(path, amp, k_blocks);
    assert(src_peak > 0.45f && src_peak < 0.55f); /* amplitude sanity */

    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, path) == NOCTILIO_OK);

    /* The WAV codec reports stereo; verify the classification the mixer
     * branches on is actually populated and reliable. */
    noctilio_track_t st;
    assert(noctilio_track_get_state(0, &st) == NOCTILIO_OK);
    assert(st.channels == 2);

    assert(noctilio_track_play(0) == NOCTILIO_OK);

    /* Everything centred at 0 dB: track balance 0, track volume 0 dB, bus
     * centre, bus volume 0 dB. */
    assert(noctilio_track_set_balance(0, 0.0f) == NOCTILIO_OK);
    assert(noctilio_track_set_volume(0, 0.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(0.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_volume(0.0f) == NOCTILIO_OK);

    /* Decode the first buffer directly — this is exactly the quantised PCM
     * the engine pulls from the codec, i.e. the true source of the render. */
    noctilio_stereo_f32_t ref[k_buf];
    noctilio_codec_ctx_t *dec;
    noctilio_meta_t meta;
    assert(noctilio_decode_open(path, NOCTILIO_CODEC_WAV, &dec, &meta) == NOCTILIO_OK);
    uint32_t got = 0;
    assert(noctilio_decode_read(dec, ref, k_buf, &got) == NOCTILIO_OK);
    assert(got == k_buf);
    noctilio_decode_close(dec);
    float ref_peak = peak_of(ref, k_buf);
    assert(ref_peak > 0.45f && ref_peak < 0.55f);

    /* Render. All gains in the chain are exactly 1.0 (0 dB track volume,
     * unity balance at centre, limiter below threshold, 0 dB master) — the
     * output must equal the decoded input sample-for-sample. */
    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    float peak = peak_of(out, k_buf);

    /* THE regression assertion: unity. 0.5 in -> ~0.5 out (it rendered at
     * 0.25 before the fix). FAILS against the pre-fix code. */
    assert(fabsf(peak - ref_peak) < 1e-6f); /* sample-exact vs. input */
    assert(peak > 0.45f);                    /* ~0.5, not ~0.25 */
    assert(peak < 0.55f);
    assert(fabsf(peak - amp) < 0.02f); /* unity vs. float source, to S16 q */

    noctilio_shutdown();
    remove(path);
    PASS();
}

/* ── Master-bus direct regression (measured evidence point) ─────────────
 * 0.5 DC through noctilio_bus_process at centre used to come out 0.353553
 * (one equal-power pan law, -3.01 dB). The bus control is now a balance:
 * it must pass at 0.5 (unity). */

static void test_bus_process_stereo_centre_unity(void) {
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(0.0f) == NOCTILIO_OK);

    noctilio_stereo_f32_t buf[16];
    for (int i = 0; i < 16; i++) {
        buf[i].left = 0.5f;
        buf[i].right = 0.5f;
    }
    noctilio_bus_process(buf, 16);

    for (int i = 0; i < 16; i++) {
        assert(fabsf(buf[i].left - 0.5f) < 1e-6f);
        assert(fabsf(buf[i].right - 0.5f) < 1e-6f);
        assert(buf[i].left > 0.45f); /* not the old 0.353553 */
    }
    noctilio_shutdown();
    PASS();
}

/* ── (e) Mono still pans ────────────────────────────────────────────────
 * A mono source is placed with the equal-power PAN LAW (the mixer calls
 * noctilio_pan_stereo_f32 for tracks with channels == 1). A hard-left pan
 * must put essentially all energy in the left channel, and the law must
 * still BE the equal-power law — at centre it attenuates by 1/sqrt(2)
 * (which the unity-at-centre balance law would not). The wiring is then
 * verified end-to-end through noctilio_process with a hard-left pan. */

static void test_mono_still_pans(void) {
    /* An upmixed mono source: identical L/R. */
    noctilio_stereo_f32_t mono[256];
    for (uint32_t i = 0; i < 256; i++) {
        float t = (float)i / (float)k_sr;
        float s = 0.6f * sinf(2.0f * (float)M_PI * 330.0f * t);
        mono[i].left = s;
        mono[i].right = s;
    }

    /* Pan law, hard left: left = mono at unity, right = 0. The right
     * channel must carry essentially no energy — a clearly higher L/R
     * ratio. */
    noctilio_stereo_f32_t buf[256];
    memcpy(buf, mono, sizeof(buf));
    noctilio_pan_stereo_f32(buf, 256, -1.0f);
    double e_l = 0.0, e_r = 0.0;
    energy_of(buf, 256, &e_l, &e_r);
    assert(e_l > 1e-3);                                /* signal present */
    assert(e_r < 1e-12);                               /* fully panned */
    assert(e_l / (e_r + 1e-30) > 1e6);                 /* L >> R */

    /* The generator must still BE the equal-power pan law (not a balance):
     * at centre it scales mono by 0.7071 on both channels. */
    memcpy(buf, mono, sizeof(buf));
    noctilio_pan_stereo_f32(buf, 256, 0.0f);
    for (uint32_t i = 0; i < 256; i++) {
        assert(fabsf(buf[i].left - 0.70710678f * mono[i].left) < 1e-3f);
        assert(fabsf(buf[i].right - 0.70710678f * mono[i].right) < 1e-3f);
    }

    /* End-to-end: mono content in the default stereo path, hard-left pan on
     * both the track and the bus — the render must place virtually all
     * energy in the left channel (per-track placement wiring intact, and
     * the bus balance also attenuates only the opposite channel). */
    char path[128];
    noc_tmp_path(path, sizeof(path), "gs_pan.wav");
    write_tone_wav(path, 0.5f, k_blocks);
    noctilio_config_t cfg = make_cfg();
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(noctilio_track_load(0, path) == NOCTILIO_OK);
    assert(noctilio_track_play(0) == NOCTILIO_OK);
    assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
    assert(noctilio_track_set_volume(0, 0.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
    assert(noctilio_bus_set_volume(0.0f) == NOCTILIO_OK);

    noctilio_stereo_f32_t out[k_buf];
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    energy_of(out, k_buf, &e_l, &e_r);
    assert(e_l > 1e-3);
    assert(e_r < 1e-12);
    assert(e_l / (e_r + 1e-30) > 1e6);

    noctilio_shutdown();
    remove(path);
    PASS();
}

int main(void) {
    printf("test_gain_staging:\n");
    test_balance_unity_at_centre();
    test_balance_attenuate_only();
    test_balance_extremes();
    test_end_to_end_stereo_unity();
    test_bus_process_stereo_centre_unity();
    test_mono_still_pans();
    printf("  All passed.\n");
    return 0;
}
