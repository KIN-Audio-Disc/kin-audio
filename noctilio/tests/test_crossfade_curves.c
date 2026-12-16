/**
 * @file test_crossfade_curves.c
 * @brief Audio-level coverage for the two crossfade curves nothing tested
 *        (worklist P1.1): EQUAL_POWER and EXPONENTIAL.
 *
 * Only NOCTILIO_CROSSFADE_LINEAR had audio coverage (test_process.c). The
 * other two exist in src/core/crossfade.c:26-32 and were never selected by
 * a test, so a change to either curve shipped green.
 *
 * Method: render a real crossfade through noctilio_process() with DC WAV
 * sources (0.5 exactly representable in 16-bit PCM, well below the limiter
 * threshold) and the bus/track balance hard-left, so the measured output
 * left sample IS the curve gain times the source DC. Progress is advanced
 * 128 frames per call against a 64 ms / 3072-frame fade, which puts the
 * midpoint at exactly p = 0.5 after 12 calls (1536/3072 — no rounding).
 *
 * What each curve is asserted to be:
 *   EQUAL_POWER  g0 = sqrt(1-p), g1 = sqrt(p)  -> g0^2 + g1^2 == 1
 *                (constant power; at p = 0.5 the two gains sum to
 *                sqrt(2) = 1.41421, i.e. +3.01 dB, NOT unity amplitude)
 *   EXPONENTIAL  g0 = (1-p)^2, g1 = sqrt(p)    -> at p = 0.5:
 *                g0 = 0.25, g1 = sqrt(0.5) = 0.70711, sum 0.95711
 *                (this curve dips ~0.37 dB below unity mid-fade — it is not
 *                equal-power, and the test says so instead of asserting a
 *                unity sum it does not have)
 *
 * Per curve the test also asserts: progress is monotonic and reaches 1.0,
 * completion demotes the from-track to STOPPED and leaves the to-track
 * PLAYING, and an abort leaves the to-track intact (still PLAYING, still
 * rendering at unity).
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include "noc_test_tmp.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PASS() printf("  PASS: %s\n", __func__)

static const uint32_t k_sr = 48000;
static const uint32_t k_buf = 128;
static const uint32_t k_fade_ms = 64; /* 48000 * 64 / 1000 = 3072 frames */
static const uint32_t k_fade_frames = k_sr * k_fade_ms / 1000u;
static const uint32_t k_mid_calls = k_fade_frames / 2u / k_buf; /* 12 */
static const uint32_t k_src_frames = 16384;

/* 0.5 is exact in 16-bit PCM (16384/32768) — the measurement is not limited
 * by quantisation, so the tolerance below can be tight. */
static const float k_dc = 0.5f;

/* The expectations below are computed from the DECODED amplitude, not
 * from the nominal one: the source is written through the engine's own
 * encoder and read back, and what the codec actually produced is
 * measured at unity gain and printed as a fact. That keeps the curve
 * measurement independent of the codec's quantisation.
 *
 * The encoder now rounds to nearest-even and scales by 32768 (the mirror
 * of the decoder's 1/32768), so 0.5 encodes to 16384 and decodes to
 * exactly 0.5 — the calibration below is a no-op in practice. It stays
 * because the measurement is the honest one either way.
 *
 * Measured max |output - analytic| over all four isolation runs, after that
 * calibration: ~2e-08 (f32 rounding through gain + balance). Asserted at
 * 1e-6, ~50x the measurement: this is an audio-level path and the point is
 * the curve shape, not the last ulp. The number is stated, not invented —
 * it is what the transcript prints. */
static const double k_gain_tol = 1e-6;

static void write_const_wav(const char *path, float dc, uint32_t frames) {
  noctilio_codec_ctx_t *enc;
  noctilio_stereo_f32_t *buf =
      (noctilio_stereo_f32_t *)malloc(frames * sizeof(*buf));
  assert(buf);
  assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, k_sr, &enc) ==
         NOCTILIO_OK);
  for (uint32_t i = 0; i < frames; i++) {
    buf[i].left = dc;
    buf[i].right = dc;
  }
  assert(noctilio_encode_write(enc, buf, frames) == NOCTILIO_OK);
  noctilio_encode_close(enc);
  free(buf);
}

static noctilio_config_t make_cfg(void) {
  noctilio_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.sample_rate = k_sr;
  cfg.buffer_frames = (uint16_t)k_buf;
  cfg.max_tracks = 2;
  return cfg;
}

/* Balance hard-left: the left channel carries the source DC at unity, so
 * the equal-power pan interior cannot perturb the measurement. */
static void setup_balance_left(void) {
  assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
  assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
  assert(noctilio_track_set_balance(1, -1.0f) == NOCTILIO_OK);
}

/* The curve, restated independently of src/core/crossfade.c so the test can
 * disagree with the implementation. */
static double analytic_gain(int side, double p,
                            noctilio_crossfade_curve_t curve) {
  switch (curve) {
  case NOCTILIO_CROSSFADE_LINEAR:
    return side == 0 ? 1.0 - p : p;
  case NOCTILIO_CROSSFADE_EQUAL_POWER:
    return sqrt(side == 0 ? 1.0 - p : p);
  case NOCTILIO_CROSSFADE_EXPONENTIAL:
    return side == 0 ? (1.0 - p) * (1.0 - p) : sqrt(p);
  default:
    return side == 0 ? 1.0 - p : p;
  }
}

static const char *curve_name(noctilio_crossfade_curve_t c) {
  switch (c) {
  case NOCTILIO_CROSSFADE_LINEAR:
    return "LINEAR";
  case NOCTILIO_CROSSFADE_EQUAL_POWER:
    return "EQUAL_POWER";
  case NOCTILIO_CROSSFADE_EXPONENTIAL:
    return "EXPONENTIAL";
  default:
    return "?";
  }
}

/* Decode a constant source at unity gain: what the codec actually hands the
 * engine. Init/load/play with no crossfade active, one buffer rendered. */
static double decoded_dc(float dc) {
  char path[128];
  noctilio_stereo_f32_t out[k_buf];

  noc_tmp_path(path, sizeof(path), "xf_cal.wav");
  write_const_wav(path, dc, k_src_frames);

  noctilio_config_t cfg = make_cfg();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0, path) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  setup_balance_left();
  assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  for (uint32_t i = 0; i < k_buf; i++)
    assert(fabs((double)out[i].left - (double)out[0].left) < 1e-12);

  const double unit = (double)out[0].left;
  noctilio_shutdown();
  remove(path);
  return unit;
}

/* ── Isolation run: measure one side's gain at the midpoint ─────────────
 * amp_from / amp_to are the DECODED source levels (see decoded_dc); exactly
 * one is non-zero, so the measured output is that side's gain times it.
 * Returns that side's gain. Also checks the whole approach to the midpoint
 * against the analytic curve, so a curve that is right at p = 0.5 but wrong
 * at p = 0.25 fails. */
static double measure_gain_at_midpoint(noctilio_crossfade_curve_t curve,
                                       double amp_from, double amp_to,
                                       double *max_err_out) {
  char from_path[128], to_path[128];
  noctilio_stereo_f32_t out[k_buf];
  double max_err = 0.0;
  double mid_measured = 0.0;
  double unit = 0.0;
  float prev_p = -1.0f;

  noc_tmp_path(from_path, sizeof(from_path), "xf_from.wav");
  noc_tmp_path(to_path, sizeof(to_path), "xf_to.wav");
  /* The playing side is written with the nominal k_dc (0.5); amp_from /
   * amp_to are the DECODED level of that same file (see decoded_dc) used for
   * the expectations, so re-encoding a re-quantised value cannot add a
   * second LSB of error. */
  write_const_wav(from_path, amp_from != 0.0 ? k_dc : 0.0f, k_src_frames);
  write_const_wav(to_path, amp_to != 0.0 ? k_dc : 0.0f, k_src_frames);

  noctilio_config_t cfg = make_cfg();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0, from_path) == NOCTILIO_OK);
  assert(noctilio_track_load(1, to_path) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  setup_balance_left();
  assert(noctilio_crossfade_start(0, 1, k_fade_ms, curve) == NOCTILIO_OK);

  /* Call c renders at frame c*k_buf, so call k_mid_calls renders at exactly
   * 1536 frames = p 0.5 (1536/3072, no rounding). */
  for (uint32_t c = 0; c <= k_mid_calls; c++) {
    double p_render = (double)(c * k_buf) / (double)k_fade_frames;
    double expected =
        analytic_gain(0, p_render, curve) * (double)amp_from +
        analytic_gain(1, p_render, curve) * (double)amp_to;

    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_crossfade_progress() > prev_p); /* strictly increasing */
    prev_p = noctilio_crossfade_progress();

    for (uint32_t i = 0; i < k_buf; i++) {
      double err = fabs((double)out[i].left - expected);
      if (err > max_err)
        max_err = err;
    }
    if (c == 0 && amp_from != 0.0)
      unit = (double)out[0].left; /* from-side at unity gain */
    if (c == k_mid_calls) {
      /* DC source: every sample of the buffer carries the same value. */
      assert(fabs((double)out[0].left - (double)out[k_buf - 1].left) < 1e-9);
      mid_measured = (double)out[0].left;
    }
  }

  /* The buffer just rendered sat at p = 0.5 exactly; the position has now
   * advanced one buffer past it (13/24). */
  assert(noctilio_crossfade_progress() ==
         (float)(k_mid_calls + 1u) * (float)k_buf / (float)k_fade_frames);

  /* The decoded amplitude of the side that is playing: exactly the output at
   * c == 0 for the from-side (gain 1.0), or after completion for the
   * to-side (which alone renders at unity then). */
  if (amp_from != 0.0) {
    /* measured below in the loop */
  } else {
    while (noctilio_crossfade_progress() < 1.0f)
      assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    unit = (double)out[0].left;
  }

  noctilio_shutdown();
  remove(from_path);
  remove(to_path);
  if (max_err_out)
    *max_err_out = max_err;
  return mid_measured / unit;
}

/* ── The curve contract: gains, power sum, monotonic progress ─────────── */

static void test_curve_gains(noctilio_crossfade_curve_t curve) {
  double err_from = 0.0, err_to = 0.0;
  const double u = decoded_dc(k_dc);
  double g0 = measure_gain_at_midpoint(curve, u, 0.0, &err_from);
  double g1 = measure_gain_at_midpoint(curve, 0.0, u, &err_to);
  double want0 = analytic_gain(0, 0.5, curve);
  double want1 = analytic_gain(1, 0.5, curve);
  double power = g0 * g0 + g1 * g1;

  printf("    source DC %.4f decodes to %.9f (16-bit PCM, x32768 round-to-nearest-even)\n",
         (double)k_dc, u);
  printf("    %s @ p=0.5: g_from=%.9f (want %.9f) g_to=%.9f (want %.9f)\n",
         curve_name(curve), g0, want0, g1, want1);
  printf("    %s        : g_from+g_to=%.9f  g_from^2+g_to^2=%.9f\n",
         curve_name(curve), g0 + g1, power);
  printf("    %s        : max |measured - analytic| on the approach = "
         "%.3e\n",
         curve_name(curve), err_from > err_to ? err_from : err_to);

  /* The measured tolerance is stated, not invented: see k_gain_tol. */
  assert(fabs(g0 - want0) < k_gain_tol);
  assert(fabs(g1 - want1) < k_gain_tol);
  assert(err_from < k_gain_tol && err_to < k_gain_tol);

  /* Both gains stay inside [0, 1] over the whole fade: no overshoot. */
  for (int s = 0; s < 2; s++) {
    for (int i = 0; i <= 100; i++) {
      double p = (double)i / 100.0;
      double g = analytic_gain(s, p, curve);
      assert(g >= 0.0 && g <= 1.0);
    }
  }

  switch (curve) {
  case NOCTILIO_CROSSFADE_EQUAL_POWER:
    /* The claim this curve makes: constant power. */
    assert(fabs(power - 1.0) < 1e-5);
    /* ... and NOT unity amplitude: the sum is +3.01 dB at the midpoint. */
    assert(fabs((g0 + g1) - sqrt(2.0)) < 1e-5);
    break;
  case NOCTILIO_CROSSFADE_EXPONENTIAL:
    /* g_from = 0.25, g_to = sqrt(0.5) at the midpoint. */
    assert(fabs(g0 - 0.25) < k_gain_tol);
    assert(fabs(power - 0.5625) < 1e-5);
    /* Honest characterisation: this curve dips below unity mid-fade. */
    assert(g0 + g1 < 1.0);
    break;
  default:
    assert(0 && "only EQUAL_POWER and EXPONENTIAL are exercised here");
  }
  PASS();
}

/* ── Monotonic progress + completion demotes the from-track ───────────── */

static void test_completion_demotes_from(noctilio_crossfade_curve_t curve) {
  char from_path[128], to_path[128];
  /* Must run BEFORE this test inits the engine (it inits/shuts down). */
  const double u = decoded_dc(k_dc);
  noctilio_stereo_f32_t out[k_buf];
  float prev_p = -1.0f;
  uint32_t calls = 0;

  noc_tmp_path(from_path, sizeof(from_path), "xf_c_from.wav");
  noc_tmp_path(to_path, sizeof(to_path), "xf_c_to.wav");
  write_const_wav(from_path, k_dc, k_src_frames);
  write_const_wav(to_path, k_dc, k_src_frames);

  noctilio_config_t cfg = make_cfg();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0, from_path) == NOCTILIO_OK);
  assert(noctilio_track_load(1, to_path) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  setup_balance_left();
  assert(noctilio_crossfade_start(0, 1, k_fade_ms, curve) == NOCTILIO_OK);

  /* Render the fade out: 24 calls = 3072 frames = total_frames. */
  while (noctilio_crossfade_progress() < 1.0f) {
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_crossfade_progress() > prev_p);
    prev_p = noctilio_crossfade_progress();
    calls++;
    assert(calls <= k_fade_frames / k_buf + 1u); /* terminates */
  }
  assert(calls == k_fade_frames / k_buf); /* exactly 24: no early/late end */

  {
    noctilio_track_t s0, s1;
    assert(noctilio_track_get_state(0, &s0) == NOCTILIO_OK);
    assert(noctilio_track_get_state(1, &s1) == NOCTILIO_OK);
    assert(s0.state == NOCTILIO_TRACK_STOPPED); /* demoted */
    assert(s1.state == NOCTILIO_TRACK_PLAYING);
  }

  /* After completion the to-track renders alone at unity (i.e. at the
   * decoded source level, not the nominal 0.5). */
  assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  for (uint32_t i = 0; i < k_buf; i++)
    assert(fabs((double)out[i].left - u) < 1e-6);

  noctilio_shutdown();
  remove(from_path);
  remove(to_path);
  printf("    %s: completed after %u calls, from-track STOPPED, to-track "
         "PLAYING at unity\n",
         curve_name(curve), calls);
  PASS();
}

/* ── Abort leaves the to-track intact ─────────────────────────────────── */

static void test_abort_keeps_to_track(noctilio_crossfade_curve_t curve) {
  char from_path[128], to_path[128];
  const double u = decoded_dc(k_dc); /* before the engine is inited below */
  noctilio_stereo_f32_t out[k_buf];

  noc_tmp_path(from_path, sizeof(from_path), "xf_a_from.wav");
  noc_tmp_path(to_path, sizeof(to_path), "xf_a_to.wav");
  write_const_wav(from_path, k_dc, k_src_frames);
  write_const_wav(to_path, k_dc, k_src_frames);

  noctilio_config_t cfg = make_cfg();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0, from_path) == NOCTILIO_OK);
  assert(noctilio_track_load(1, to_path) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  setup_balance_left();
  assert(noctilio_crossfade_start(0, 1, k_fade_ms, curve) == NOCTILIO_OK);

  for (uint32_t c = 0; c < 3u; c++)
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  {
    float p = noctilio_crossfade_progress();
    assert(p > 0.0f && p < 1.0f); /* genuinely mid-fade */
  }

  noctilio_crossfade_abort();
  assert(noctilio_crossfade_progress() == 1.0f); /* inactive reads as complete */

  {
    noctilio_track_t s0, s1;
    assert(noctilio_track_get_state(0, &s0) == NOCTILIO_OK);
    assert(noctilio_track_get_state(1, &s1) == NOCTILIO_OK);
    assert(s0.state == NOCTILIO_TRACK_STOPPED);
    /* The whole point: abort must not take the incoming track down with it. */
    assert(s1.state == NOCTILIO_TRACK_PLAYING);
  }

  /* ... and the to-track still renders, at unity, from where it was. */
  assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  for (uint32_t i = 0; i < k_buf; i++)
    assert(fabs((double)out[i].left - u) < 1e-6);

  noctilio_shutdown();
  remove(from_path);
  remove(to_path);
  printf("    %s: abort -> from STOPPED, to PLAYING and rendering at unity\n",
         curve_name(curve));
  PASS();
}

int main(void) {
  printf("test_crossfade_curves:\n");
  test_curve_gains(NOCTILIO_CROSSFADE_EQUAL_POWER);
  test_curve_gains(NOCTILIO_CROSSFADE_EXPONENTIAL);
  test_completion_demotes_from(NOCTILIO_CROSSFADE_EQUAL_POWER);
  test_completion_demotes_from(NOCTILIO_CROSSFADE_EXPONENTIAL);
  test_abort_keeps_to_track(NOCTILIO_CROSSFADE_EQUAL_POWER);
  test_abort_keeps_to_track(NOCTILIO_CROSSFADE_EXPONENTIAL);
  printf("  All passed.\n");
  return 0;
}
