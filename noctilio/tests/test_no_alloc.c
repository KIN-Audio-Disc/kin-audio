/**
 * @file test_no_alloc.c
 * @brief Gate for the "no heap on the render path" claim (worklist P1.6).
 *
 * src/noctilio_internal.h says "No heap here and none on the render path".
 * Until now that was enforced by review and a grep. This test interposes a
 * counting allocator (tests/noc_alloc_hook.c — it prints which mechanism it
 * used, because ASan builds must use the sanitizer's hooks rather than a
 * malloc override the sanitizer would shadow) and asserts:
 *
 *   1. the hook is LIVE — init allocates its scratch (count > 0). Without
 *      this, a broken hook would make the test pass vacuously;
 *   2. a deliberate malloc inside the gated window is seen (count == 1);
 *   3. every render path — plain, per-track pitch, bus tape speed, and a
 *      spectrogram push — allocates ZERO times.
 *
 * Anything that allocates is printed with its count and the test fails.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio/noctilio_tiles.h"

#include "noc_alloc_hook.h"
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
static const uint32_t k_buf = 256;
static const uint32_t k_frames = 8192;

static void write_tone_wav(const char *path, float freq, float amp,
                           uint32_t frames) {
  noctilio_codec_ctx_t *enc;
  noctilio_stereo_f32_t *tone =
      (noctilio_stereo_f32_t *)malloc(frames * sizeof(*tone));
  assert(tone);
  assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, k_sr, &enc) ==
         NOCTILIO_OK);
  for (uint32_t i = 0; i < frames; i++) {
    float s = amp * sinf(2.0f * (float)M_PI * freq * (float)i / (float)k_sr);
    tone[i].left = s;
    tone[i].right = s;
  }
  assert(noctilio_encode_write(enc, tone, frames) == NOCTILIO_OK);
  noctilio_encode_close(enc);
  free(tone);
}

static noctilio_config_t make_cfg(void) {
  noctilio_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.sample_rate = k_sr;
  cfg.buffer_frames = (uint16_t)k_buf;
  cfg.max_tracks = 2;
  return cfg;
}

/* Fails LOUDLY, with the count, when a gated section allocates. A bare
 * assert() would tell a future reader the line number but not the number. */
static void require_zero_alloc(size_t n, const char *what) {
  if (n != 0) {
    printf("  FAILED: %s allocated %zu time(s) (%zu byte(s) still live) — the "
           "render path must be heap-free\n",
           what, n, noc_alloc_hook_bytes_live());
    exit(1);
  }
}

/* Runs the gated section and reports; returns the allocation count seen. */
static size_t gated_render(noctilio_stereo_f32_t *out, uint32_t blocks) {
  noc_alloc_hook_reset();
  for (uint32_t b = 0; b < blocks; b++)
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  return noc_alloc_hook_allocs();
}

/* ── 1+2: the hook is live, and it sees a deliberate allocation ───────── */

static void test_hook_is_live(const char *wav) {
  noc_alloc_hook_enable(1);
  noc_alloc_hook_reset();

  noctilio_config_t cfg = make_cfg();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  const size_t init_allocs = noc_alloc_hook_allocs();

  /* The engine's own scratch (mix_buf_a/b, bus_tape_buf, pitch_tmp) is
   * allocated in init. If the hook is not intercepting, this is 0 and the
   * whole test would be a false green. */
  if (init_allocs == 0) {
    printf("  FAILED: the allocator hook saw ZERO allocations from "
           "noctilio_init() — it is not intercepting (%s), so a zero count "
           "on the render path would prove nothing.\n",
           noc_alloc_hook_mechanism());
    exit(1);
  }

  /* ... and it sees a deliberate allocation while the gate is on. The sink is
   * volatile and global so an optimising build cannot delete an unused
   * malloc/free pair and turn this check into a false failure. */
  noc_alloc_hook_reset();
  void *probe = malloc(16);
  {
    static void *volatile sink;
    sink = probe;
    if (sink)
      ((volatile unsigned char *)sink)[0] = 0xA5;
  }
  const size_t probe_allocs = noc_alloc_hook_allocs();
  free(probe);
  if (probe_allocs != 1) {
    printf("  FAILED: malloc(16) inside the gated window counted %zu "
           "allocation(s), expected 1\n",
           probe_allocs);
    exit(1);
  }

  assert(noctilio_track_load(0, wav) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  printf("  PASS: %s (init allocated %zu block(s); hook is live)\n", __func__,
         init_allocs);
}

/* ── 3: the render path allocates nothing ─────────────────────────────── */

static void test_render_allocates_nothing(const char *wav) {
  noctilio_stereo_f32_t out[k_buf];
  size_t n;

  /* Plain render. */
  n = gated_render(out, k_frames / k_buf);
  require_zero_alloc(n, "a plain render");

  /* Per-track pitch: the vocoder is created lazily on the first pitched
   * render, so this is the case most likely to allocate late. */
  assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);
  n = gated_render(out, k_frames / k_buf);
  require_zero_alloc(n, "a per-track-pitch render (lazy vocoder creation)");

  /* Bus tape speed: the resampler path with its own staging. */
  assert(noctilio_track_set_pitch(0, 0.0f) == NOCTILIO_OK);
  assert(noctilio_bus_set_speed(2.0f) == NOCTILIO_OK);
  n = gated_render(out, k_frames / k_buf);
  require_zero_alloc(n, "a bus-speed-2.0 render (resampler staging)");

  assert(noctilio_bus_set_speed(1.0f) == NOCTILIO_OK);
  PASS();
}

/* ── 3b: the spectrogram push path allocates nothing ──────────────────── */

static void test_spectro_push_allocates_nothing(void) {
  noctilio_spectro_config_t c;
  noctilio_stereo_f32_t in[k_buf];
  uint8_t tile[NOCTILIO_TILE_VALUES];
  noctilio_tile_view_t meta;

  memset(&c, 0, sizeof(c));
  c.sample_rate = k_sr;
  c.base_fft_size = 256;
  c.base_hop = 512;
  c.num_levels = 2;
  c.window = NOCTILIO_WINDOW_HANN;
  c.db_floor = NOCTILIO_DB_FLOOR_DEFAULT;
  c.db_ceil = NOCTILIO_DB_CEIL_DEFAULT;
  c.max_tiles = 5u;
  c.max_history_s = 0u;
  c.sram_budget_bytes = 0u; /* host build: no budget gate */

  /* init allocates by design — outside the gate. */
  assert(noctilio_spectro_init(&c) == NOCTILIO_OK);

  for (uint32_t i = 0; i < k_buf; i++) {
    float s = 0.25f * sinf(2.0f * (float)M_PI * 440.0f * (float)i / (float)k_sr);
    in[i].left = s;
    in[i].right = s;
  }

  /* 128 columns of hop 512 + one fft window = 65,280 frames before the
   * first time tile is complete (NOCTILIO_TILE_FRAMES = 128); at 256 frames
   * per push that is 255 pushes. */
  noc_alloc_hook_reset();
  for (uint32_t b = 0; b < 256u; b++) {
    for (uint32_t i = 0; i < k_buf; i++) {
      float s = 0.25f * sinf(2.0f * (float)M_PI * 440.0f *
                             (float)(b * k_buf + i) / (float)k_sr);
      in[i].left = s;
      in[i].right = s;
    }
    assert(noctilio_spectro_push(in, k_buf) == NOCTILIO_OK);
  }
  /* A tile comes back through the copy path too. */
  assert(noctilio_spectro_copy_tile(0, 0, 0, tile, &meta) == NOCTILIO_OK);
  require_zero_alloc(noc_alloc_hook_allocs(),
                     "the spectrogram push/copy path");

  noctilio_spectro_shutdown();
  PASS();
}

int main(void) {
  char wav[128];

  printf("test_no_alloc:\n");

  if (!noc_alloc_hook_available()) {
    printf("NOCTILIO_ALLOC_GATE_SKIPPED: %s\n", noc_alloc_hook_mechanism());
    return 77; /* CTest SKIP_RETURN_CODE */
  }
  noc_alloc_hook_install();
  printf("  allocator hook: %s\n", noc_alloc_hook_mechanism());

  noc_tmp_path(wav, sizeof(wav), "noalloc.wav");
  write_tone_wav(wav, 440.0f, 0.4f, k_frames);

  test_hook_is_live(wav);
  test_render_allocates_nothing(wav);
  test_spectro_push_allocates_nothing();

  noc_alloc_hook_enable(0);
  noctilio_shutdown();
  remove(wav);
  printf("NOCTILIO_ALLOC_GATE_OK mechanism=\"%s\" render_allocs=0\n",
         noc_alloc_hook_mechanism());
  printf("  All passed.\n");
  return 0;
}
