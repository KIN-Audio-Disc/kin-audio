/**
 * @file test_reinit.c
 * @brief Engine re-initialisation (worklist P1.5).
 *
 * g_noc is one global. What a host app does on every project load is
 * init → render → shutdown → init → render, and init on an engine that is
 * ALREADY initialised. Neither was tested.
 *
 * Covered here:
 *   1. three full shutdown → init cycles render byte-identically (the audio
 *      contract), and a render while shut down is ERR_STATE;
 *   2. init-on-inited: the CONTRACT (noctilio_playback.h, noctilio_init) is an
 *      IMPLICIT SHUTDOWN followed by a fresh init. Asserted here:
 *        - it returns OK and leaves a fully-initialised engine (all four
 *          scratch buffers present, every codec slot empty);
 *        - every codec the old engine had open is CLOSED — measured by
 *          counting open file descriptors around the call, so a regression
 *          fails here even in a build with no leak checker;
 *        - the render afterwards is byte-identical to a fresh init's;
 *        - a REJECTED init (bad config) leaves a running engine untouched.
 *      The four scratch buffers are covered by the same contract: the test
 *      deliberately frees nothing, so if init ever goes back to memset()ing
 *      over live state the abandoned blocks are a real leak and the ASan/LSan
 *      presets (host-debug, host-sse, host-neon) fail at exit. That path used
 *      to print a KNOWN DEFECT and clean up after the library; the fix in
 *      src/core/engine.c (`if (g_noc.initialised) noctilio_shutdown();`) is
 *      why it no longer has to.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h" /* g_noc: the engine's resource bookkeeping */

#include "noc_test_tmp.h"

#include <assert.h>
#include <dirent.h> /* /dev/fd: counting the codecs the engine still has open */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PASS() printf("  PASS: %s\n", __func__)

/* #defines: g_out is a static array and its bound must be an integer
 * constant expression. */
#define NOC_RI_BUF 256u
#define NOC_RI_BLOCKS 16u /* 4096 frames rendered */
#define NOC_RI_N (NOC_RI_BLOCKS * NOC_RI_BUF)

static const uint32_t k_sr = 48000;
static const uint32_t k_buf = NOC_RI_BUF;
static const uint32_t k_src_frames = 16384;
static const uint32_t k_blocks = NOC_RI_BLOCKS;
static const uint32_t k_n = NOC_RI_N;

static noctilio_stereo_f32_t g_out[2][NOC_RI_N];
static char g_wav[128];

static void write_tone_wav(void) {
  noctilio_codec_ctx_t *enc;
  noctilio_stereo_f32_t *tone =
      (noctilio_stereo_f32_t *)malloc(k_src_frames * sizeof(*tone));
  assert(tone);
  assert(noctilio_encode_open(g_wav, NOCTILIO_CODEC_WAV, k_sr, &enc) ==
         NOCTILIO_OK);
  for (uint32_t i = 0; i < k_src_frames; i++) {
    float s = 0.5f * sinf(2.0f * (float)M_PI * 440.0f * (float)i / (float)k_sr);
    tone[i].left = s;
    tone[i].right = s * 0.5f;
  }
  assert(noctilio_encode_write(enc, tone, k_src_frames) == NOCTILIO_OK);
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

static void load_and_play(void) {
  assert(noctilio_track_load(0, g_wav) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  assert(noctilio_bus_set_balance(-1.0f) == NOCTILIO_OK);
  assert(noctilio_track_set_balance(0, -1.0f) == NOCTILIO_OK);
}

/* init + load + play + render k_n frames into `out`. */
static void init_render(noctilio_stereo_f32_t *out) {
  noctilio_config_t cfg = make_cfg();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_is_initialised());
  load_and_play();
  for (uint32_t b = 0; b < k_blocks; b++)
    assert(noctilio_process(out + b * k_buf, k_buf) == NOCTILIO_OK);
}

static void assert_same(const noctilio_stereo_f32_t *a,
                        const noctilio_stereo_f32_t *b, const char *what) {
  if (memcmp(a, b, (size_t)k_n * sizeof(*a)) != 0) {
    size_t i = 0;
    while (i < k_n && a[i].left == b[i].left && a[i].right == b[i].right)
      i++;
    printf("  FAILED: %s differs at frame %zu: L %.9g vs %.9g | R %.9g vs "
           "%.9g\n",
           what, i, (double)a[i].left, (double)b[i].left, (double)a[i].right,
           (double)b[i].right);
    exit(1);
  }
}

/* ── 1. shutdown → init cycles ────────────────────────────────────────── */

static void test_shutdown_init_cycles(void) {
  init_render(g_out[0]);
  noctilio_shutdown();
  assert(!noctilio_is_initialised());

  /* A render while shut down is STATE + silence, and does not corrupt the
   * next init. */
  {
    noctilio_stereo_f32_t tmp[k_buf];
    memset(tmp, 0x5A, sizeof(tmp));
    assert(noctilio_process(tmp, k_buf) == NOCTILIO_ERR_STATE);
  }

  init_render(g_out[1]);
  assert_same(g_out[0], g_out[1], "second init");
  noctilio_shutdown();

  /* Third cycle, rendered into the first buffer to prove nothing depends on
   * the destination address. */
  init_render(g_out[0]);
  assert_same(g_out[0], g_out[1], "third init");
  noctilio_shutdown();
  printf("    three shutdown/init cycles: renders byte-identical\n");
  PASS();
}

/* ── 2. init on an already-initialised engine ─────────────────────────── */

/* Open file descriptors, so "did the re-init close the codecs?" is a
 * measurement and not an assumption. /dev/fd exists on the hosts this suite
 * runs on (macOS, Linux); where it does not, the sub-check says so out loud
 * instead of passing silently. Returns -1 when unavailable. */
static long count_open_fds(void) {
  DIR *d = opendir("/dev/fd");
  long n = 0;
  struct dirent *e;
  if (!d)
    return -1;
  while ((e = readdir(d)) != NULL)
    n++;
  closedir(d);
  return n;
}

static void test_init_on_inited(void) {
  noctilio_config_t cfg = make_cfg();
  long fds_loaded, fds_after;
  size_t open_codecs = 0;

  init_render(g_out[0]);
  assert(noctilio_is_initialised());

  /* Open a SECOND codec so the descriptor count is unambiguous (two tracks,
   * two FILE*s the old engine would have orphaned). */
  assert(noctilio_track_load(1, g_wav) == NOCTILIO_OK);
  assert(g_noc.codec_ctx[0] && g_noc.codec_ctx[1]);

  /* Init AGAIN without shutting down. The contract (noctilio_playback.h →
   * noctilio_init) is an IMPLICIT SHUTDOWN first: the two open codecs must be
   * CLOSED by this call, and the descriptor count is how that is measured. */
  fds_loaded = count_open_fds();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  fds_after = count_open_fds();
  assert(noctilio_is_initialised());

  /* A fresh init state: no codec left open, every scratch buffer allocated. */
  for (uint8_t t = 0; t < NOCTILIO_MAX_TRACKS; t++) {
    if (g_noc.codec_ctx[t])
      open_codecs++;
  }
  assert(open_codecs == 0);
  assert(g_noc.mix_buf_a && g_noc.mix_buf_b);
  assert(g_noc.bus_tape_buf && g_noc.pitch_tmp);

  if (fds_loaded >= 0 && fds_after >= 0) {
    printf("    open fds: %ld with two codecs loaded, %ld after "
           "init-on-inited (codecs closed by the implicit shutdown)\n",
           fds_loaded, fds_after);
    /* Two codecs were open; both must be closed. Asserting the DELTA, not an
     * absolute count, keeps the check independent of the harness's own fds. */
    assert(fds_after == fds_loaded - 2);
  } else {
    printf("    open-fd count unavailable here (/dev/fd missing): the "
           "codec-close half of the re-init contract is unmeasured\n");
  }

  /* Rendering after an init-on-inited is byte-identical to a fresh init —
   * the audio contract, unchanged by the fix. */
  load_and_play();
  for (uint32_t b = 0; b < k_blocks; b++)
    assert(noctilio_process(g_out[1] + b * k_buf, k_buf) == NOCTILIO_OK);
  assert_same(g_out[0], g_out[1], "init-on-inited render");

  /* The other half of the documented contract: a REJECTED init does not touch
   * a running engine (it returns before any shutdown). */
  {
    noctilio_config_t bad = make_cfg();
    noc_engine_t live = g_noc;
    bad.sample_rate = 0;
    assert(noctilio_init(&bad) == NOCTILIO_ERR_PARAM);
    assert(noctilio_init(NULL) == NOCTILIO_ERR_PARAM);
    assert(noctilio_is_initialised());
    assert(g_noc.mix_buf_a == live.mix_buf_a);
    assert(g_noc.mix_buf_b == live.mix_buf_b);
    assert(g_noc.bus_tape_buf == live.bus_tape_buf);
    assert(g_noc.pitch_tmp == live.pitch_tmp);
    assert(g_noc.config.sample_rate == live.config.sample_rate);
    for (uint8_t t = 0; t < NOCTILIO_MAX_TRACKS; t++)
      assert(g_noc.codec_ctx[t] == live.codec_ctx[t]);
    printf("    a rejected init (bad config) left the running engine "
           "untouched\n");
  }

  noctilio_shutdown();
  PASS();
}

int main(void) {
  printf("test_reinit:\n");
  noc_tmp_path(g_wav, sizeof(g_wav), "reinit.wav");
  write_tone_wav();

  test_shutdown_init_cycles();
  test_init_on_inited();

  remove(g_wav);
  printf("  All passed.\n");
  return 0;
}
