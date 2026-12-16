/**
 * @file test_events.c
 * @brief Sticky, drainable completion-event mask (stage 1a).
 *
 * The engine used to expose completions only through ambiguous state:
 * noctilio_crossfade_progress() reads 1.0 both when a fade finished and when
 * none is active, and natural EOF demotes a track to STOPPED exactly like a
 * manual stop. This test drives real renders against the public mask API and
 * asserts that the bits distinguish the cases, are sticky until drained,
 * are one-shot per completion, and carry no stale state across a source
 * change or a lifecycle boundary.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include "noc_test_tmp.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

#define k_sr 48000u
#define k_buf 128u
#define k_fade_ms 64u                    /* 3072 frames */
#define k_fade_frames (k_sr * k_fade_ms / 1000u)
#define k_long_frames 16384u
#define k_short_frames 256u

static noctilio_config_t make_cfg(void) {
  noctilio_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.sample_rate = k_sr;
  cfg.buffer_frames = (uint16_t)k_buf;
  cfg.max_tracks = 2u;
  return cfg;
}

static void write_wav(const char *path, uint32_t frames, float dc) {
  noctilio_codec_ctx_t *enc = NULL;
  noctilio_stereo_f32_t *buf = (noctilio_stereo_f32_t *)malloc(frames * sizeof(*buf));
  assert(buf);
  assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, k_sr, &enc) == NOCTILIO_OK);
  for (uint32_t i = 0; i < frames; i++) {
    buf[i].left = dc;
    buf[i].right = dc;
  }
  assert(noctilio_encode_write(enc, buf, frames) == NOCTILIO_OK);
  noctilio_encode_close(enc);
  free(buf);
}

/* ── In-memory WAV for the source-backed loader ───────────────────────── */

static noctilio_codec_instance_t g_instance;
static uint8_t g_mem_wav[64u + k_short_frames * 4u];
static size_t g_mem_len;

typedef struct {
  const uint8_t *data;
  size_t len;
  size_t pos;
} mem_source_t;

static uint32_t mem_read(void *user, uint8_t *dst, uint32_t capacity) {
  mem_source_t *s = (mem_source_t *)user;
  uint32_t n = capacity < (s->len - s->pos) ? capacity : (uint32_t)(s->len - s->pos);
  memcpy(dst, s->data + s->pos, n);
  s->pos += n;
  return n;
}

static void put16(uint8_t *b, size_t *n, uint16_t v) {
  b[(*n)++] = (uint8_t)v;
  b[(*n)++] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *b, size_t *n, uint32_t v) {
  b[(*n)++] = (uint8_t)v;
  b[(*n)++] = (uint8_t)(v >> 8);
  b[(*n)++] = (uint8_t)(v >> 16);
  b[(*n)++] = (uint8_t)(v >> 24);
}

static void build_mem_wav(void) {
  size_t n = 0u;
  uint32_t data_bytes = k_short_frames * 4u;
  memcpy(g_mem_wav + n, "RIFF", 4); n += 4u;
  put32(g_mem_wav, &n, 36u + data_bytes);
  memcpy(g_mem_wav + n, "WAVE", 4); n += 4u;
  memcpy(g_mem_wav + n, "fmt ", 4); n += 4u;
  put32(g_mem_wav, &n, 16u);
  put16(g_mem_wav, &n, 1u);  /* PCM */
  put16(g_mem_wav, &n, 2u);  /* stereo */
  put32(g_mem_wav, &n, k_sr);
  put32(g_mem_wav, &n, k_sr * 4u);
  put16(g_mem_wav, &n, 4u);
  put16(g_mem_wav, &n, 16u);
  memcpy(g_mem_wav + n, "data", 4); n += 4u;
  put32(g_mem_wav, &n, data_bytes);
  for (uint32_t i = 0; i < k_short_frames; i++) {
    put16(g_mem_wav, &n, 16384u); /* 0.5, exact in S16 */
    put16(g_mem_wav, &n, 16384u);
  }
  g_mem_len = n;
}

static mem_source_t fresh_mem_source(void) {
  mem_source_t s;
  s.data = g_mem_wav;
  s.len = g_mem_len;
  s.pos = 0u;
  return s;
}

static void init_long_pair(char *p0, size_t cap0, char *p1, size_t cap1) {
  noctilio_config_t cfg = make_cfg();
  noc_tmp_path(p0, cap0, "events_long0.wav");
  noc_tmp_path(p1, cap1, "events_long1.wav");
  write_wav(p0, k_long_frames, 0.25f);
  write_wav(p1, k_long_frames, 0.25f);
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0u, p0) == NOCTILIO_OK);
  assert(noctilio_track_load(1u, p1) == NOCTILIO_OK);
  assert(noctilio_track_play(0u) == NOCTILIO_OK);
}

/* ── DONE appears only when a fade actually finishes ─────────────────── */

static void test_xfade_done_one_shot(void) {
  char p0[128], p1[128];
  noctilio_stereo_f32_t out[k_buf];
  uint32_t calls = 0u;
  uint32_t mask = 0u;

  init_long_pair(p0, sizeof(p0), p1, sizeof(p1));
  assert(noctilio_drain_events() == 0u); /* idle engine: no bits */
  assert(noctilio_crossfade_start(0u, 1u, k_fade_ms, NOCTILIO_CROSSFADE_LINEAR) ==
         NOCTILIO_OK);
  assert(noctilio_drain_events() == 0u); /* start alone is not completion */

  while (noctilio_crossfade_progress() < 1.0f) {
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    mask = noctilio_drain_events();
    if (calls + 1u < k_fade_frames / k_buf)
      assert(mask == 0u); /* no bits on any pre-completion render */
    calls++;
    assert(calls <= k_fade_frames / k_buf);
  }
  assert(calls == k_fade_frames / k_buf);
  assert(mask == (uint32_t)NOCTILIO_EVENT_CROSSFADE_DONE);
  assert(noctilio_drain_events() == 0u); /* consecutive drain: zero */

  /* No repeat on later renders, and progress alone still reads 1.0. */
  for (uint32_t c = 0u; c < 3u; c++) {
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_drain_events() == 0u);
  }
  assert(noctilio_crossfade_progress() == 1.0f);
  {
    noctilio_track_t s0, s1;
    assert(noctilio_track_get_state(0u, &s0) == NOCTILIO_OK);
    assert(noctilio_track_get_state(1u, &s1) == NOCTILIO_OK);
    assert(s0.state == NOCTILIO_TRACK_STOPPED);
    assert(s1.state == NOCTILIO_TRACK_PLAYING);
  }

  noctilio_shutdown();
  remove(p0);
  remove(p1);
  PASS();
}

static void test_abort_does_not_raise_done(void) {
  char p0[128], p1[128];
  noctilio_stereo_f32_t out[k_buf];

  init_long_pair(p0, sizeof(p0), p1, sizeof(p1));
  assert(noctilio_crossfade_start(0u, 1u, k_fade_ms, NOCTILIO_CROSSFADE_LINEAR) ==
         NOCTILIO_OK);
  for (uint32_t c = 0u; c < 3u; c++) {
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_drain_events() == 0u);
  }
  noctilio_crossfade_abort();
  assert(noctilio_drain_events() == 0u); /* abort is not completion */
  for (uint32_t c = 0u; c < 3u; c++) {
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_drain_events() == 0u);
  }
  assert(noctilio_crossfade_progress() == 1.0f); /* reads done, but no event */

  noctilio_shutdown();
  remove(p0);
  remove(p1);
  PASS();
}

/* ── Natural EOF raises a track bit exactly once ──────────────────────── */

static void test_eof_once_per_render(void) {
  char path[128];
  noctilio_stereo_f32_t out[k_buf];
  noctilio_config_t cfg = make_cfg();
  uint32_t hits = 0u;

  noc_tmp_path(path, sizeof(path), "events_short.wav");
  write_wav(path, k_short_frames, 0.5f);
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0u, path) == NOCTILIO_OK);
  assert(noctilio_track_play(0u) == NOCTILIO_OK);
  assert(noctilio_drain_events() == 0u);

  for (uint32_t c = 0u; c < 8u; c++) {
    noctilio_track_t s;
    uint32_t m;
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    m = noctilio_drain_events();
    if (c < 2u)
      assert(m == 0u); /* 256-frame source is still playing */
    assert((m & ~(uint32_t)NOCTILIO_EVENT_TRACK0_EOF) == 0u);
    if (m & (uint32_t)NOCTILIO_EVENT_TRACK0_EOF) {
      hits++;
      assert(noctilio_drain_events() == 0u);
    }
    assert(noctilio_track_get_state(0u, &s) == NOCTILIO_OK);
    if (hits > 0u)
      assert(s.state == NOCTILIO_TRACK_STOPPED);
  }
  assert(hits == 1u); /* one transition, never re-fired */

  noctilio_shutdown();
  remove(path);
  PASS();
}

static void test_mask_is_sticky_without_draining(void) {
  char path[128];
  noctilio_stereo_f32_t out[k_buf];
  noctilio_config_t cfg = make_cfg();

  noc_tmp_path(path, sizeof(path), "events_sticky.wav");
  write_wav(path, k_short_frames, 0.5f);
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0u, path) == NOCTILIO_OK);
  assert(noctilio_track_play(0u) == NOCTILIO_OK);

  /* Render well past the end without polling: the bit survives every chunk. */
  for (uint32_t c = 0u; c < 6u; c++)
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  assert(noctilio_drain_events() == (uint32_t)NOCTILIO_EVENT_TRACK0_EOF);
  assert(noctilio_drain_events() == 0u);

  noctilio_shutdown();
  remove(path);
  PASS();
}

/* ── A manual stop is not an EOF ──────────────────────────────────────── */

static void test_manual_stop_no_eof(void) {
  char path[128];
  noctilio_stereo_f32_t out[k_buf];
  noctilio_config_t cfg = make_cfg();

  noc_tmp_path(path, sizeof(path), "events_stop.wav");
  write_wav(path, k_long_frames, 0.5f);
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0u, path) == NOCTILIO_OK);
  assert(noctilio_track_play(0u) == NOCTILIO_OK);
  for (uint32_t c = 0u; c < 3u; c++) {
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_drain_events() == 0u);
  }
  assert(noctilio_track_stop(0u) == NOCTILIO_OK);
  assert(noctilio_drain_events() == 0u);
  for (uint32_t c = 0u; c < 3u; c++) {
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
    assert(noctilio_drain_events() == 0u);
  }
  {
    noctilio_track_t s;
    assert(noctilio_track_get_state(0u, &s) == NOCTILIO_OK);
    assert(s.state == NOCTILIO_TRACK_STOPPED); /* same state as EOF, no bit */
  }

  noctilio_shutdown();
  remove(path);
  PASS();
}

/* ── No stale bit across loaders, init or shutdown ────────────────────── */

static void test_source_change_clears_pending(void) {
  char short_path[128], long_path[128];
  noctilio_stereo_f32_t out[k_buf];
  noctilio_config_t cfg = make_cfg();
  mem_source_t src;

  noc_tmp_path(short_path, sizeof(short_path), "events_clear_short.wav");
  noc_tmp_path(long_path, sizeof(long_path), "events_clear_long.wav");
  write_wav(short_path, k_short_frames, 0.5f);
  write_wav(long_path, k_long_frames, 0.5f);
  build_mem_wav();

  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0u, short_path) == NOCTILIO_OK);
  assert(noctilio_track_play(0u) == NOCTILIO_OK);
  for (uint32_t c = 0u; c < 4u; c++)
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  assert(noctilio_drain_events() == (uint32_t)NOCTILIO_EVENT_TRACK0_EOF);

  /* Pending bit is discarded by the caller-owned source loader too. */
  src = fresh_mem_source();
  assert(noctilio_track_load_source(0u, &g_instance, mem_read, &src) == NOCTILIO_OK);
  assert(noctilio_drain_events() == 0u);

  /* ... and by the path loader. */
  assert(noctilio_track_play(0u) == NOCTILIO_OK);
  for (uint32_t c = 0u; c < 4u; c++)
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  assert(noctilio_drain_events() == (uint32_t)NOCTILIO_EVENT_TRACK0_EOF);
  assert(noctilio_track_load(0u, long_path) == NOCTILIO_OK);
  assert(noctilio_drain_events() == 0u);

  /* Re-init (implicit shutdown + fresh state) clears a pending bit. */
  assert(noctilio_track_load(0u, short_path) == NOCTILIO_OK);
  assert(noctilio_track_play(0u) == NOCTILIO_OK);
  for (uint32_t c = 0u; c < 4u; c++)
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  assert(noctilio_drain_events() == (uint32_t)NOCTILIO_EVENT_TRACK0_EOF);
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_drain_events() == 0u);

  /* Shutdown clears it as well. */
  assert(noctilio_track_load(0u, short_path) == NOCTILIO_OK);
  assert(noctilio_track_play(0u) == NOCTILIO_OK);
  for (uint32_t c = 0u; c < 4u; c++)
    assert(noctilio_process(out, k_buf) == NOCTILIO_OK);
  assert(noctilio_drain_events() == (uint32_t)NOCTILIO_EVENT_TRACK0_EOF);
  noctilio_shutdown();
  assert(noctilio_drain_events() == 0u);

  remove(short_path);
  remove(long_path);
  PASS();
}

int main(void) {
  printf("test_events:\n");
  test_xfade_done_one_shot();
  test_abort_does_not_raise_done();
  test_eof_once_per_render();
  test_mask_is_sticky_without_draining();
  test_manual_stop_no_eof();
  test_source_change_clears_pending();
  printf("  All passed.\n");
  return 0;
}
