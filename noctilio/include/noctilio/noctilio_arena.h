/**
 * @file noctilio_arena.h
 * @brief Static-arena variant: the caller supplies the engine's scratch.
 *
 * noctilio_init() mallocs the four render-path scratch buffers at init
 * (mix_buf_a, mix_buf_b, bus_tape_buf, pitch_tmp). On a host with a heap that
 * is the right trade. On a target where the heap is forbidden — leafOS boots
 * integer-only with a static map — it is not a trade at all, it is a
 * disqualification.
 *
 * This header is the answer: the caller owns one buffer, noctilio carves the
 * same four regions out of it, and nothing on the init / render / shutdown
 * path allocates. `noctilio_arena_bytes(cfg)` reports the requirement, and
 * the NOCTILIO_ARENA_SIZE macro form of the same arithmetic is a compile-time
 * constant, so a host can declare the buffer in .bss:
 *
 *     static _Alignas(NOCTILIO_ARENA_ALIGN) unsigned char s_scratch[
 *         NOCTILIO_ARENA_SIZE(128u, sizeof(noctilio_stereo_f32_t))];
 *
 *     noctilio_arena_t arena = { s_scratch, sizeof s_scratch };
 *     noctilio_init_with_arena(&cfg, &arena);
 *
 * The contract, in four lines:
 *   - the engine never allocates an arena buffer and never frees one;
 *   - the buffer must be NOCTILIO_ARENA_ALIGN-aligned;
 *   - the buffer must not overlap the engine's own state (the singleton);
 *   - a refused arena changes nothing: the engine stays exactly as it was,
 *     uninitialised on a cold init, still running on a re-init.
 *
 * SCOPE. This covers the four init scratch buffers — the engine's whole
 * render-path working set. It is not a claim that the library never
 * allocates: the vocoder (noctilio_track_set_pitch / noctilio_bus_set_pitch),
 * the file codec (noctilio_track_load) and the spectrogram engine still
 * allocate on the control path. docs/ARENA.md §9 names each one and what a
 * heap-free host does instead; §8 says exactly what the gates prove.
 *
 * docs/ARENA.md carries the requirement, the alignment rule, the layout table
 * and why leafOS needs this. The storage moves; the DSP does not.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifndef NOCTILIO_ARENA_H
#define NOCTILIO_ARENA_H

#include <stddef.h>
#include <stdint.h>

#include "noctilio/noctilio_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Alignment rule ───────────────────────────────────────────────────────
 *
 * 16 bytes: a whole number of noctilio_stereo_f32_t (8), and at least the
 * alignment of every scalar the render path loads from these regions —
 * including double/uint64_t on the 32-bit ARM target (8) with headroom for a
 * vector load. Every region is padded up to this multiple, so a 16-aligned
 * base keeps all four sub-buffers aligned. A base that is not a multiple of
 * this is refused with NOCTILIO_ERR_ARENA_MISALIGNED. */
#define NOCTILIO_ARENA_ALIGN 16u

/** Round n up to the arena alignment. */
#define NOCTILIO_ARENA_ALIGN_UP(n)                                           \
    (((size_t)(n) + (size_t)(NOCTILIO_ARENA_ALIGN - 1u)) &                   \
     ~((size_t)NOCTILIO_ARENA_ALIGN - 1u))

/* ── Layout ───────────────────────────────────────────────────────────────
 *
 * One definition, used both by noctilio_arena_bytes() (runtime query) and by
 * a host that wants the number at compile time. The frame counts are the ones
 * noctilio_init() allocated before the arena existed; they are not new
 * policy:
 *   mix     — one DMA half-transfer, the per-track decode scratch;
 *   tape    — 4x the chunk (max bus speed) plus the interpolation neighbour
 *             and the progress guard;
 *   pitch   — one chunk plus the feed slack.
 * mix appears twice (mix_buf_a and mix_buf_b: the resampler output must be
 * distinct from its input). */
#define NOCTILIO_ARENA_MIX_FRAMES(frames) ((size_t)(frames))
#define NOCTILIO_ARENA_TAPE_FRAMES(frames) ((size_t)(frames) * 4u + 8u)
#define NOCTILIO_ARENA_PITCH_FRAMES(frames) ((size_t)(frames) + 64u)

/**
 * Bytes required for `frames` frames of `frame_bytes` (sizeof of the frame
 * type). An integer constant expression when both arguments are: a host sizes
 * a static buffer with it. noctilio_arena_bytes() evaluates the same macro
 * with sizeof(noctilio_stereo_f32_t), and tests/test_arena.c asserts the two
 * agree for several configs, so neither can drift from the other.
 */
#define NOCTILIO_ARENA_SIZE(frames, frame_bytes)                             \
    (NOCTILIO_ARENA_ALIGN_UP(NOCTILIO_ARENA_MIX_FRAMES(frames) *             \
                             (size_t)(frame_bytes)) +                        \
     NOCTILIO_ARENA_ALIGN_UP(NOCTILIO_ARENA_MIX_FRAMES(frames) *             \
                             (size_t)(frame_bytes)) +                        \
     NOCTILIO_ARENA_ALIGN_UP(NOCTILIO_ARENA_TAPE_FRAMES(frames) *            \
                             (size_t)(frame_bytes)) +                        \
     NOCTILIO_ARENA_ALIGN_UP(NOCTILIO_ARENA_PITCH_FRAMES(frames) *           \
                             (size_t)(frame_bytes)))

/* ── Caller-supplied scratch ──────────────────────────────────────────── */

/**
 * The caller's buffer. `base` must be NOCTILIO_ARENA_ALIGN-aligned and the
 * range [base, base+bytes) must not overlap the engine's own state.
 * Ownership stays with the caller for the whole engine lifetime: the engine
 * writes it, never frees it.
 */
typedef struct {
    void  *base;
    size_t bytes;
} noctilio_arena_t;

/* ── Host-facing API ──────────────────────────────────────────────────── */

/**
 * Bytes of caller scratch `config` requires. This is the number to size the
 * buffer with — either as a static NOCTILIO_ARENA_SIZE array (compile time) or
 * from this query (runtime). Returns 0 when `config` is NULL or invalid
 * (sample_rate == 0 or buffer_frames == 0), i.e. exactly the configs
 * noctilio_init() itself rejects with NOCTILIO_ERR_PARAM.
 *
 * Base config (48 kHz, 128 frames, 2 tracks): 7744 bytes.
 */
size_t noctilio_arena_bytes(const noctilio_config_t *config);

/**
 * Initialise the engine on caller-supplied scratch instead of the heap.
 *
 * Same lifecycle contract as noctilio_init(): on an already-initialised
 * engine this is an implicit shutdown followed by a fresh init. Refusals —
 * a NULL/invalid `arena`, a misaligned base, a range that overlaps the engine
 * singleton, or too few bytes — return a named error and change NOTHING: a
 * cold engine stays uninitialised (never half-configured) and a running
 * engine keeps running on its existing storage.
 *
 * Returns NOCTILIO_OK, or:
 *   NOCTILIO_ERR_PARAM              config/arena NULL or invalid
 *   NOCTILIO_ERR_ARENA_OVERLAP      range intersects the engine singleton
 *   NOCTILIO_ERR_ARENA_MISALIGNED   base % NOCTILIO_ARENA_ALIGN != 0
 *   NOCTILIO_ERR_ARENA_TOO_SMALL    bytes < noctilio_arena_bytes(config)
 *
 * Checked in that order: a pointer into the engine state is reported as the
 * overlap it is, not as misalignment.
 */
noctilio_err_t noctilio_init_with_arena(const noctilio_config_t *config,
                                        const noctilio_arena_t *arena);

/**
 * True while the engine's scratch is the caller's arena (set by
 * noctilio_init_with_arena, cleared by noctilio_shutdown and by a subsequent
 * heap noctilio_init). A host uses it to prove which path is live; the engine
 * never needs it.
 */
bool noctilio_arena_active(void);

/* ── Library-internal ─────────────────────────────────────────────────────
 *
 * Called only by the lifecycle functions in src/core/engine.c. Declared here
 * rather than in src/noctilio_internal.h because noctilio_arena.h is the
 * single owner of the layout: the size query, the carve and the release must
 * not be able to disagree. A host never calls these.
 *
 * Split in two so a refusal can happen BEFORE the engine is touched:
 * noc_scratch_check() is pure (no writes), noc_scratch_apply() is the carve
 * or malloc. That ordering is what makes "a refused arena changes nothing"
 * true rather than aspirational. */

/** Validate `arena` (NULL = heap mode) against `config`. No side effects. */
noctilio_err_t noc_scratch_check(const noctilio_config_t *config,
                                 const noctilio_arena_t *arena);

/** Attach scratch: carve `arena` (NULL = malloc) into g_noc. Call only after
 * noc_scratch_check() returned NOCTILIO_OK and after the engine singleton has
 * been memset. On failure nothing is attached and the engine stays
 * uninitialised. */
noctilio_err_t noc_scratch_apply(const noctilio_config_t *config,
                                 const noctilio_arena_t *arena);

/** Release the attached scratch: frees it in heap mode, is a no-op on a
 * caller arena, and NULLs the four pointers either way. */
void noc_scratch_release(void);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_ARENA_H */
