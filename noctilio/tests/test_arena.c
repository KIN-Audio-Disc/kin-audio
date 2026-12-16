/**
 * @file test_arena.c
 * @brief Static-arena variant: size query, refusals, golden render, purity.
 *
 * Four gates, in the order the contract asks for them:
 *
 *   1. SIZING — noctilio_arena_bytes(cfg) must equal the compile-time
 *      NOCTILIO_ARENA_SIZE() a host uses to declare the buffer in .bss, and
 *      must equal sizeof of the static buffer below. A host therefore needs
 *      no allocator and no runtime sizing to plan its SRAM.
 *
 *   2. REFUSALS — too small, misaligned, overlapping core state each return
 *      their own named error and leave the engine exactly as it was: a cold
 *      engine uninitialised, a running engine still running with the very same
 *      four scratch pointers. NOCTILIO_ERR_ARENA_* is not reused for two
 *      different mistakes.
 *
 *   3. GOLDEN RENDER — the FNV-1a 64 of a fixed scenario (decode, mix, master
 *      tape at 2.0 and 0.5, a +7 semitone track vocoder, bus gain and
 *      balance) was captured from the heap-only tree BEFORE src/core/arena.c
 *      existed. It is asserted both on the heap path (history did not move)
 *      and on the arena path (the storage moved, the DSP did not). The two
 *      runs also have to agree with each other, which is the part that does
 *      not depend on the constant.
 *
 *   4. PURITY — with the counting allocator live (tests/noc_alloc_hook.c),
 *      the arena lifecycle — init, render, shutdown — allocates ZERO times.
 *      That is the claim the arena exists to make, so it is measured, not
 *      asserted by inspection. The hook prints which mechanism it installed
 *      and the test proves the hook is live before it trusts a zero.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

/* The overlap refusal needs the REAL address of the engine state; that state
 * is g_noc (src/noctilio_internal.h), and test binaries already include src/
 * for exactly this kind of white-box check. */
#include "noctilio_internal.h"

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

/* ── Fixed scenario ───────────────────────────────────────────────────── */

/* Macros, not objects: NOCTILIO_ARENA_SIZE() sizes the static buffer below, and
 * a `static const` object is not an integer constant expression in C. */
#define K_SR 48000u
#define K_BUF 128u
#define K_FILE_FRAMES 8192u

/* The measured requirement for the base config (48 kHz, 128 frames, 2
 * tracks), restated ONCE so a layout change cannot pass silently. */
static const size_t k_base_bytes = 7744u;

/* FNV-1a 64 over the rendered F32 output, captured from the pre-arena tree
 * (same scenario, same compiler, heap path).
 *
 * PIN MOVED ONCE, DELIBERATELY (0x982c93821e6ff115 -> 0x6c33821e3c545977),
 * when the build started refusing multiply-add fusion (-ffp-contract=off,
 * CMakeLists.txt). The render is a chain of `acc += k * x` expressions, so a
 * compiler that fuses them rounds once where this source says twice: clang on
 * aarch64 fused and produced 0x982c93821e6ff115, while x86-64 (no FMA without
 * -mfma) and gcc-15 (no fusion) both produced the value below. The old pin was
 * a property of the compiler's contraction default — green on macOS, red on
 * every Linux CI leg. The value below is the contraction-free IEEE result,
 * measured identical under clang and gcc, -O0 and -O2, and all three
 * backends. Both storage variants still agree with each other, which is the
 * half of this assertion that does not depend on the constant at all.
 *
 * It is history, not a preference: if this changes, the DSP changed. */
#define K_GOLDEN_FNV1A64 0x6c33821e3c545977ull

/* A host that wants the scratch statically declares exactly this: a
 * NOCTILIO_ARENA_ALIGN-aligned array whose size is the compile-time form of
 * the same arithmetic the runtime query performs. No heap, no sizing code. */
static _Alignas(NOCTILIO_ARENA_ALIGN) unsigned char
    s_scratch[NOCTILIO_ARENA_SIZE(K_BUF, sizeof(noctilio_stereo_f32_t))];

/* True when [p, p+bytes) lies inside the static scratch buffer. */
static bool scratch_holds(const void *p, size_t bytes) {
  const unsigned char *b = (const unsigned char *)p;
  if (!b)
    return false;
  return b >= s_scratch && b + bytes <= s_scratch + sizeof(s_scratch);
}

static noctilio_config_t base_cfg(void) {
  noctilio_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.sample_rate = K_SR;
  cfg.buffer_frames = (uint16_t)K_BUF;
  cfg.max_tracks = 2;
  return cfg;
}

static uint64_t fnv_frames(uint64_t h, const noctilio_stereo_f32_t *f,
                            uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    float v[2];
    v[0] = f[i].left;
    v[1] = f[i].right;
    for (int k = 0; k < 2; k++) {
      uint32_t u;
      /* Sample VALUES, big-endian through a byte counter: endian-independent,
       * same discipline as test_mp3_embedded's PCM hash. */
      memcpy(&u, &v[k], sizeof(u));
      for (int b = 3; b >= 0; b--) {
        h ^= (uint64_t)((u >> (8 * b)) & 0xffu);
        h *= 1099511628211ull;
      }
    }
  }
  return h;
}

static void write_tone_wav(const char *path) {
  noctilio_codec_ctx_t *enc;
  noctilio_stereo_f32_t tone[K_FILE_FRAMES];

  assert(noctilio_encode_open(path, NOCTILIO_CODEC_WAV, K_SR, &enc) ==
         NOCTILIO_OK);
  for (uint32_t i = 0; i < K_FILE_FRAMES; i++) {
    float t = (float)i / (float)K_SR;
    tone[i].left = 0.5f * sinf(2.0f * (float)M_PI * 440.0f * t);
    tone[i].right = 0.4f * sinf(2.0f * (float)M_PI * 660.0f * t + 0.4f);
  }
  assert(noctilio_encode_write(enc, tone, K_FILE_FRAMES) == NOCTILIO_OK);
  noctilio_encode_close(enc);
}

/* The scenario. Both storage variants run THIS, so the comparison is of
 * storage only. Returns the FNV-1a 64 of every frame rendered. */
static uint64_t run_scenario(const char *wav, bool arena_mode) {
  noctilio_config_t cfg = base_cfg();
  noctilio_arena_t arena;
  noctilio_stereo_f32_t out[K_BUF];
  uint64_t h = 1469598103934665603ull;

  assert(noctilio_is_initialised() == false);
  write_tone_wav(wav);

  if (arena_mode) {
    arena.base = s_scratch;
    arena.bytes = sizeof(s_scratch);
    assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_OK);
    assert(noctilio_arena_active());
  } else {
    assert(noctilio_init(&cfg) == NOCTILIO_OK);
    assert(!noctilio_arena_active());
  }

  assert(noctilio_track_load(0, wav) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);

  /* 1. Defaults: direct decode path, 2048 frames. */
  for (uint32_t b = 0; b < 2048u / K_BUF; b++) {
    assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);
    h = fnv_frames(h, out, K_BUF);
  }

  /* 2. Master tape speed 2.0 (bus resampler inner loop), 1024 frames. */
  assert(noctilio_bus_set_speed(2.0f) == NOCTILIO_OK);
  for (uint32_t b = 0; b < 1024u / K_BUF; b++) {
    assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);
    h = fnv_frames(h, out, K_BUF);
  }

  /* 3. Master tape speed 0.5, 1024 frames. */
  assert(noctilio_bus_set_speed(0.5f) == NOCTILIO_OK);
  for (uint32_t b = 0; b < 1024u / K_BUF; b++) {
    assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);
    h = fnv_frames(h, out, K_BUF);
  }

  /* 4. Track pitch +7 semitones (vocoder: pitch_tmp staging), speed back to
   *    1.0, 1024 frames. */
  assert(noctilio_bus_set_speed(1.0f) == NOCTILIO_OK);
  assert(noctilio_track_set_pitch(0, 7.0f) == NOCTILIO_OK);
  for (uint32_t b = 0; b < 1024u / K_BUF; b++) {
    assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);
    h = fnv_frames(h, out, K_BUF);
  }

  /* 5. Bus gain -6 dB + balance 0.5, 512 frames. */
  assert(noctilio_track_set_pitch(0, 0.0f) == NOCTILIO_OK);
  assert(noctilio_bus_set_volume(-6.0f) == NOCTILIO_OK);
  assert(noctilio_bus_set_balance(0.5f) == NOCTILIO_OK);
  for (uint32_t b = 0; b < 512u / K_BUF; b++) {
    assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);
    h = fnv_frames(h, out, K_BUF);
  }

  noctilio_shutdown();
  assert(noctilio_is_initialised() == false);
  assert(noctilio_arena_active() == false);
  remove(wav);
  return h;
}

/* ── 1. Size query == compile-time sizing ─────────────────────────────── */

static void test_size_query_and_static_sizing(void) {
  noctilio_config_t cfg = base_cfg();
  const size_t need = noctilio_arena_bytes(&cfg);

  printf("  base config (%u Hz, %u frames, 2 tracks): %zu bytes\n", K_SR, K_BUF,
         need);

  /* The three spellings of the requirement must agree: the runtime query,
   * the compile-time macro, and the static array a host would declare. */
  assert(need == NOCTILIO_ARENA_SIZE(K_BUF, sizeof(noctilio_stereo_f32_t)));
  assert(need == sizeof(s_scratch));
  assert(need == k_base_bytes);

  /* The requirement is a function of buffer_frames only: rate and track count
   * do not enter it (the four regions are frame counts). */
  cfg = base_cfg();
  cfg.sample_rate = NOCTILIO_MAX_SAMPLE_RATE;
  cfg.max_tracks = 1;
  assert(noctilio_arena_bytes(&cfg) == need);

  /* A shorter buffer needs less; a longer one needs more. */
  cfg = base_cfg();
  cfg.buffer_frames = 64;
  assert(noctilio_arena_bytes(&cfg) < need);
  cfg.buffer_frames = 256;
  assert(noctilio_arena_bytes(&cfg) > need);
  printf("  (256 frames: %zu bytes)\n", noctilio_arena_bytes(&cfg));

  /* Invalid configs — exactly the ones noctilio_init() rejects — have no
   * requirement to report. */
  assert(noctilio_arena_bytes(NULL) == 0);
  cfg = base_cfg();
  cfg.sample_rate = 0;
  assert(noctilio_arena_bytes(&cfg) == 0);
  cfg = base_cfg();
  cfg.buffer_frames = 0;
  assert(noctilio_arena_bytes(&cfg) == 0);
  PASS();
}

/* ── 2. The carve: the engine's scratch IS the caller's buffer ────────── */

static void test_arena_holds_engine_scratch(void) {
  noctilio_config_t cfg = base_cfg();
  noctilio_arena_t arena;

  arena.base = s_scratch;
  arena.bytes = sizeof(s_scratch);
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_OK);
  assert(noctilio_is_initialised());
  assert(noctilio_arena_active());

  /* Every one of the four buffers used to be a malloc; now each one is a
   * region of the caller's array, at the arena alignment. */
  assert(scratch_holds(g_noc.mix_buf_a, (size_t)K_BUF * sizeof(noctilio_stereo_f32_t)));
  assert(scratch_holds(g_noc.mix_buf_b, (size_t)K_BUF * sizeof(noctilio_stereo_f32_t)));
  assert(scratch_holds(g_noc.bus_tape_buf,
                       (size_t)g_noc.bus_tape_cap * sizeof(noctilio_stereo_f32_t)));
  assert(scratch_holds(g_noc.pitch_tmp,
                       (size_t)g_noc.pitch_tmp_cap * sizeof(noctilio_stereo_f32_t)));
  assert(((uintptr_t)g_noc.mix_buf_a % NOCTILIO_ARENA_ALIGN) == 0u);
  assert(((uintptr_t)g_noc.mix_buf_b % NOCTILIO_ARENA_ALIGN) == 0u);
  assert(((uintptr_t)g_noc.bus_tape_buf % NOCTILIO_ARENA_ALIGN) == 0u);
  assert(((uintptr_t)g_noc.pitch_tmp % NOCTILIO_ARENA_ALIGN) == 0u);
  /* The caps the render path reads are unchanged by the relocation. */
  assert(g_noc.bus_tape_cap == K_BUF * 4u + 8u);
  assert(g_noc.pitch_tmp_cap == K_BUF + 64u);

  /* Shutdown does not free caller memory (a free of a static object is a
   * sanitizer abort, so this is also an ASan-level proof) and drops the
   * record. */
  noctilio_shutdown();
  assert(!noctilio_is_initialised());
  assert(!noctilio_arena_active());
  assert(g_noc.mix_buf_a == NULL);
  assert(g_noc.mix_buf_b == NULL);
  assert(g_noc.bus_tape_buf == NULL);
  assert(g_noc.pitch_tmp == NULL);
  assert(g_noc.bus_tape_cap == 0);
  assert(g_noc.pitch_tmp_cap == 0);
  PASS();
}

/* ── 3. Refusals ──────────────────────────────────────────────────────── */

/* A refusal must be a NON-event: uninitialised stays uninitialised, and
 * nothing is half-attached. */
static void require_cold_and_untouched(void) {
  assert(!noctilio_is_initialised());
  assert(!noctilio_arena_active());
  assert(g_noc.mix_buf_a == NULL);
  assert(g_noc.mix_buf_b == NULL);
  assert(g_noc.bus_tape_buf == NULL);
  assert(g_noc.pitch_tmp == NULL);
}

static void test_refuse_too_small(void) {
  noctilio_config_t cfg = base_cfg();
  noctilio_arena_t arena;

  arena.base = s_scratch;
  arena.bytes = sizeof(s_scratch) - 1u; /* one byte short of the requirement */
  assert(noctilio_arena_bytes(&cfg) == sizeof(s_scratch));
  assert(noctilio_init_with_arena(&cfg, &arena) ==
         NOCTILIO_ERR_ARENA_TOO_SMALL);
  require_cold_and_untouched();

  /* A zero-byte arena is too small, not a heap request. */
  arena.bytes = 0;
  assert(noctilio_init_with_arena(&cfg, &arena) ==
         NOCTILIO_ERR_ARENA_TOO_SMALL);
  require_cold_and_untouched();
  PASS();
}

static void test_refuse_misaligned(void) {
  noctilio_config_t cfg = base_cfg();
  noctilio_arena_t arena;

  /* Every offset below the alignment is refused; one beyond it is fine
   * (checked in the re-init test). */
  for (size_t off = 1; off < NOCTILIO_ARENA_ALIGN; off++) {
    arena.base = s_scratch + off;
    arena.bytes = sizeof(s_scratch) - off;
    if (((uintptr_t)arena.base % NOCTILIO_ARENA_ALIGN) != 0u)
      assert(noctilio_init_with_arena(&cfg, &arena) ==
             NOCTILIO_ERR_ARENA_MISALIGNED);
    require_cold_and_untouched();
  }
  PASS();
}

static void test_refuse_overlap_with_core_state(void) {
  noctilio_config_t cfg = base_cfg();
  noctilio_arena_t arena;

  /* The engine singleton IS the core state. An arena over it would have the
   * carve overwrite live tracks/codec handles and the render path write into
   * engine bookkeeping. */
  arena.base = (void *)&g_noc;
  arena.bytes = sizeof(g_noc);
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_ERR_ARENA_OVERLAP);
  require_cold_and_untouched();

  /* Partial overlap counts too: a buffer that starts before the singleton and
   * runs into it. */
  arena.base = (void *)((unsigned char *)&g_noc - 64);
  arena.bytes = 256u;
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_ERR_ARENA_OVERLAP);
  require_cold_and_untouched();
  PASS();
}

static void test_refuse_bad_arguments(void) {
  noctilio_config_t cfg = base_cfg();
  noctilio_arena_t arena;

  /* No arena at all is a caller bug: noctilio_init() is the heap request. */
  assert(noctilio_init_with_arena(&cfg, NULL) == NOCTILIO_ERR_PARAM);
  require_cold_and_untouched();

  /* No buffer at all. */
  arena.base = NULL;
  arena.bytes = sizeof(s_scratch);
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_ERR_PARAM);
  require_cold_and_untouched();

  /* The config checks noctilio_init() already made still come first: a bad
   * config is PARAM, never an arena error. */
  cfg.sample_rate = 0;
  arena.base = s_scratch;
  arena.bytes = sizeof(s_scratch);
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_ERR_PARAM);
  require_cold_and_untouched();
  assert(noctilio_init_with_arena(NULL, &arena) == NOCTILIO_ERR_PARAM);
  require_cold_and_untouched();
  PASS();
}

/* A refused arena must not disturb an engine that is already running: same
 * four pointers, still initialised, still rendering. */
static void test_refusal_leaves_running_engine_intact(void) {
  char wav[128];
  noctilio_config_t cfg = base_cfg();
  noctilio_stereo_f32_t out[K_BUF];
  noctilio_arena_t arena;
  noctilio_stereo_f32_t *a, *b, *t, *p;

  noc_tmp_path(wav, sizeof(wav), "arena_running.wav");
  write_tone_wav(wav);
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(noctilio_track_load(0, wav) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);

  a = g_noc.mix_buf_a;
  b = g_noc.mix_buf_b;
  t = g_noc.bus_tape_buf;
  p = g_noc.pitch_tmp;

  /* Three refusals in a row on a live engine. */
  arena.base = s_scratch;
  arena.bytes = sizeof(s_scratch) - 1u;
  assert(noctilio_init_with_arena(&cfg, &arena) ==
         NOCTILIO_ERR_ARENA_TOO_SMALL);
  arena.base = s_scratch + 1;
  arena.bytes = sizeof(s_scratch) - 1u;
  assert(noctilio_init_with_arena(&cfg, &arena) ==
         NOCTILIO_ERR_ARENA_MISALIGNED);
  arena.base = (void *)&g_noc;
  arena.bytes = sizeof(g_noc);
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_ERR_ARENA_OVERLAP);

  /* Still the same running engine, still heap-backed, still rendering. */
  assert(noctilio_is_initialised());
  assert(!noctilio_arena_active());
  assert(g_noc.mix_buf_a == a);
  assert(g_noc.mix_buf_b == b);
  assert(g_noc.bus_tape_buf == t);
  assert(g_noc.pitch_tmp == p);
  assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);

  noctilio_shutdown();
  remove(wav);
  PASS();
}

/* ── 4. Golden render: storage moved, DSP did not ─────────────────────── */

static void test_golden_render_unchanged(void) {
  char wav[128];
  uint64_t heap_hash, arena_hash;

  noc_tmp_path(wav, sizeof(wav), "arena_golden.wav");

  heap_hash = run_scenario(wav, false);
  arena_hash = run_scenario(wav, true);

  printf("  golden fnv1a64: heap=0x%016llx arena=0x%016llx (committed "
         "0x%016llx)\n",
         (unsigned long long)heap_hash, (unsigned long long)arena_hash,
         (unsigned long long)K_GOLDEN_FNV1A64);

  /* History: the heap path still renders what it rendered before the arena
   * existed. */
  assert(heap_hash == K_GOLDEN_FNV1A64);
  /* Relocation: the arena path renders the SAME bytes. This pair is the
   * claim that does not depend on the constant being right. */
  assert(arena_hash == heap_hash);
  PASS();
}

/* ── 5. Purity: the arena lifecycle allocates nothing ─────────────────── */

/* Reports, and only fails, when the gated section allocated. A bare assert()
 * would name the line but not the count — and the count is the evidence. */
static void require_zero_alloc(size_t n, const char *what) {
  if (n != 0) {
    printf("  FAILED: %s allocated %zu time(s) (%zu byte(s) live) — the arena "
           "path must be heap-free\n",
           what, n, noc_alloc_hook_bytes_live());
    exit(1);
  }
}

static int g_alloc_gate_skipped;

static void test_arena_lifecycle_allocates_nothing(void) {
  char wav[128];
  noctilio_config_t cfg = base_cfg();
  noctilio_arena_t arena;
  noctilio_stereo_f32_t out[K_BUF];
  size_t n;

  if (!noc_alloc_hook_available()) {
    printf("  SKIP: %s (%s)\n", __func__, noc_alloc_hook_mechanism());
    g_alloc_gate_skipped = 1;
    return;
  }
  noc_alloc_hook_install();
  noc_alloc_hook_enable(1);

  /* The hook must be LIVE before a zero means anything. The heap path is the
   * proof: it allocates the same four blocks the arena replaces. */
  noc_alloc_hook_reset();
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  if (noc_alloc_hook_allocs() == 0) {
    printf("  FAILED: the heap init allocated ZERO blocks — the hook is not "
           "intercepting (%s), so a zero on the arena path proves nothing\n",
           noc_alloc_hook_mechanism());
    exit(1);
  }
  noctilio_shutdown();

  /* A deliberate allocation inside the gated window must be seen. */
  noc_alloc_hook_reset();
  {
    static void *volatile sink;
    void *probe = malloc(16);
    sink = probe;
    if (sink)
      ((volatile unsigned char *)sink)[0] = 0xA5;
    n = noc_alloc_hook_allocs();
    free(probe);
  }
  if (n != 1) {
    printf("  FAILED: malloc(16) inside the gated window counted %zu "
           "allocation(s), expected 1\n",
           n);
    exit(1);
  }

  /* 1. Arena init: the four blocks now come from the caller's buffer. */
  noc_tmp_path(wav, sizeof(wav), "arena_purity.wav");
  write_tone_wav(wav);

  arena.base = s_scratch;
  arena.bytes = sizeof(s_scratch);
  noc_alloc_hook_reset();
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_OK);
  require_zero_alloc(noc_alloc_hook_allocs(), "noctilio_init_with_arena");

  /* 2. Render: same gate test_no_alloc applies to the heap build, here on the
   *    arena build. Track load happens OUTSIDE the gate: opening the file
   *    codec is a control-path allocation and is not part of this change. */
  assert(noctilio_track_load(0, wav) == NOCTILIO_OK);
  assert(noctilio_track_play(0) == NOCTILIO_OK);
  noc_alloc_hook_reset();
  for (uint32_t b = 0; b < 4096u / K_BUF; b++)
    assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);
  require_zero_alloc(noc_alloc_hook_allocs(), "a render on the arena");

  /* 3. Shutdown: closes the codec (frees are expected) but must allocate
   *    nothing and must not free the caller's buffer. */
  noc_alloc_hook_reset();
  noctilio_shutdown();
  require_zero_alloc(noc_alloc_hook_allocs(), "noctilio_shutdown on the arena");

  noc_alloc_hook_enable(0);
  remove(wav);
  printf("  PASS: %s (init + render + shutdown allocated 0 times; hook: %s)\n",
         __func__, noc_alloc_hook_mechanism());
}

/* ── 6. Re-init contract on caller memory ─────────────────────────────── */

static void test_reinit_on_arena(void) {
  noctilio_config_t cfg = base_cfg();
  noctilio_arena_t arena;
  noctilio_stereo_f32_t out[K_BUF];

  arena.base = s_scratch;
  arena.bytes = sizeof(s_scratch);

  /* Twice in a row, without an explicit shutdown: the re-init contract is
   * shutdown-then-init, and the arena must survive it. */
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_OK);
  assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_OK);
  assert(noctilio_arena_active());
  assert(noctilio_process(out, K_BUF) == NOCTILIO_OK);

  /* A smaller config re-inits on the same buffer; a larger one is refused
   * without touching the running engine. */
  cfg.buffer_frames = 96;
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_OK);
  assert(noctilio_process(out, 96) == NOCTILIO_OK);
  cfg.buffer_frames = 256;
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_ERR_ARENA_TOO_SMALL);
  assert(noctilio_is_initialised());
  assert(noctilio_arena_active());

  noctilio_shutdown();

  /* Arena -> heap -> the record is gone and the heap is live again. */
  cfg = base_cfg();
  assert(noctilio_init_with_arena(&cfg, &arena) == NOCTILIO_OK);
  assert(noctilio_arena_active());
  assert(noctilio_init(&cfg) == NOCTILIO_OK);
  assert(!noctilio_arena_active());
  assert(!scratch_holds(g_noc.mix_buf_a, 1));
  noctilio_shutdown();
  PASS();
}

/* ── main ─────────────────────────────────────────────────────────────── */

int main(void) {
  printf("test_arena: static-arena variant (noctilio_arena.h)\n");

  test_size_query_and_static_sizing();
  test_arena_holds_engine_scratch();
  test_refuse_too_small();
  test_refuse_misaligned();
  test_refuse_overlap_with_core_state();
  test_refuse_bad_arguments();
  test_refusal_leaves_running_engine_intact();
  test_golden_render_unchanged();
  test_reinit_on_arena();
  test_arena_lifecycle_allocates_nothing();

  printf("test_arena: all checks passed\n");
  /* A platform with no allocator hook skips the purity half loudly rather than
   * reporting a green it did not measure. */
  if (g_alloc_gate_skipped) {
    printf("NOCTILIO_ALLOC_GATE_SKIPPED: no counting allocator on this "
           "platform\n");
    return 77;
  }
  return 0;
}
