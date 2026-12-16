/**
 * @file test_render_192k.c
 * @brief End-to-end render coverage at 192 kHz (worklist P1.3).
 *
 * The EQ and limiter were already exercised at 192 kHz (test_bus.c); the
 * render path, its tape resampler and the spectrogram were not. This test
 * mirrors the 48 kHz invariants (test_process.c) at 192 kHz and adds a
 * spectrogram push at the same rate plus one at 96 kHz:
 *
 *   - the tone renders sample-accurately (same 0.02 band as 48 kHz — the
 *     rate-1.0 tape path must be a straight copy at ANY rate);
 *   - no NaN / Inf anywhere in the output;
 *   - bounded gain (|sample| <= 1.0, the limiter's brick wall is -0.3 dBFS);
 *   - the exact frame count is produced and the source cursor agrees;
 *   - noctilio_spectro_init/push accept 192000 and 96000 and publish a tile
 *     whose peak lands on the expected bin.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"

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

/* #defines: the static render buffer below needs an integer constant
 * expression for its bound. */
#define NOC_192_BUF 512u
#define NOC_192_BLOCKS 32u /* 16384 frames rendered */
#define NOC_192_FRAMES (NOC_192_BLOCKS * NOC_192_BUF)

static const uint32_t k_sr = 192000;
static const uint32_t k_buf = NOC_192_BUF;
static const uint32_t k_src_frames = 32768;
static const uint32_t k_blocks = NOC_192_BLOCKS;
static const float k_freq = 1000.0f;
static const float k_amp = 0.5f;

static void write_tone_wav(const char *path, uint32_t sr, float freq,
                           float amp, uint32_t frames) {
  noctilio_codec_ctx_t *enc;
  noctilio_stereo_f32_t *tone =
      (noctilio_stereo_f32_t *)malloc(frames * sizeof(*tone));
  assert(tone);
  assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, sr, &enc) ==
         NOCTILIO_OK);
  for (uint32_t i = 0; i < frames; i++) {
    float s = amp * sinf(2.0f * (float)M_PI * freq * (float)i / (float)sr);
    tone[i].left = s;
    tone[i].right = s;
  }
  assert(noctilio_encode_write(enc, tone, frames) == NOCTILIO_OK);
  noctilio_encode_close(enc);
  free(tone);
}

static float tone_l(uint32_t frame) {
  return k_amp * sinf(2.0f * (float)M_PI * k_freq * (float)frame / (float)k_sr);
}

static noctilio_config_t make_cfg(void) {
  noctilio_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.sample_rate = k_sr;
  cfg.buffer_frames = (uint16_t)k_buf;
  cfg.max_tracks = 2;
  return cfg;
}

static void setup_balance_left(void) {
  assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
  assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
}

/* ── The render path at 192 kHz ───────────────────────────────────────── */

static void test_render_192k(const char *wav) {
  static noctilio_stereo_f32_t out[NOC_192_FRAMES];
  const uint32_t n = k_blocks * k_buf;
  float peak = 0.0f;

  noctilio_config_t cfg = make_cfg();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0, wav) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  setup_balance_left();

  for (uint32_t b = 0; b < k_blocks; b++)
    assert(noctilio_process(out + b * k_buf, k_buf) == NOCTILIO_OK);

  /* Frame count: every frame requested was produced, and the source cursor
   * (speed 1.0, no pitch) tracks it exactly. */
  assert(noctilio_track_position_frames(0) == n);

  for (uint32_t i = 0; i < n; i++) {
    float l = out[i].left, r = out[i].right;
    /* No NaN / Inf: the classic 192 kHz failure is a filter coefficient
     * computed at a rate it was never designed for. */
    assert(!isnan(l) && !isnan(r) && !isinf(l) && !isinf(r));
    /* Bounded gain: the limiter is a -0.3 dBFS brick wall, so anything
     * above unity is a broken limiter or a runaway EQ. */
    assert(fabsf(l) <= 1.0f && fabsf(r) <= 1.0f);
    if (fabsf(l) > peak)
      peak = fabsf(l);
    /* Sample-accurate at rate 1.0, exactly as the 48 kHz test asserts. */
    assert(fabsf(l - tone_l(i)) < 0.02f);
  }

  /* Not silence: the peak has to be near the source amplitude. */
  assert(peak > 0.4f && peak <= 0.6f);

  noctilio_shutdown();
  printf("    render 192 kHz: %u frames, peak %.4f, no NaN/Inf, |x| <= 1\n", n,
         (double)peak);
  PASS();
}

/* ── The spectrogram at 192 kHz and 96 kHz ────────────────────────────── */

static void spectro_accepts(uint32_t sr, const char *tag) {
  noctilio_spectro_config_t c;
  noctilio_stereo_f32_t in[k_buf];
  uint8_t tile[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta;
  /* bin 32 of the 256-point level-0 FFT: bin = freq * fft / sr */
  const float freq = (float)sr / 8.0f;

  memset(&c, 0, sizeof(c));
  c.sample_rate = sr;
  c.base_fft_size = 256;
  c.base_hop = 512;
  c.num_levels = 2;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 5u;
  c.max_history_s = 0u;
  c.sram_budget_bytes = 0u; /* host: the budget gate is test_size_budget */

  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);

  /* 128 columns of hop 512 + one window = 65,280 frames before the first
   * time tile is complete (NOCTILIO_TILE_FRAMES = 128). */
  for (uint32_t b = 0; b < 128u; b++) {
    for (uint32_t i = 0; i < k_buf; i++) {
      uint32_t frame = b * k_buf + i;
      float s = 0.3f * cosf(2.0f * (float)M_PI * freq * (float)frame / (float)sr);
      in[i].left = s;
      in[i].right = s;
    }
    assert(noctilio_spectro_push(in, k_buf) == NOCTILIO_OK);
  }

  /* A tile comes back, and its peak is where the tone is. */
  assert(noctilio_spectro_copy_tile(0, 0, 0, tile, &meta) == NOCTILIO_OK);
  assert(meta.bins_used == NOCTILIO_TILE_BINS);
  assert(tile[32u * NOCTILIO_TILE_FRAMES] > 200u);
  noctilio_spectro_shutdown();
  printf("    spectro %s: push accepted, tile bin 32 = %u\n", tag,
         tile[32u * NOCTILIO_TILE_FRAMES]);
}

static void test_spectro_at_high_rates(void) {
  spectro_accepts(192000u, "192 kHz");
  spectro_accepts(96000u, "96 kHz");
  PASS();
}

int main(void) {
  char wav[128];

  printf("test_render_192k:\n");
  noc_tmp_path(wav, sizeof(wav), "render192k.wav");
  write_tone_wav(wav, k_sr, k_freq, k_amp, k_src_frames);

  test_render_192k(wav);
  test_spectro_at_high_rates();

  remove(wav);
  printf("  All passed.\n");
  return 0;
}
