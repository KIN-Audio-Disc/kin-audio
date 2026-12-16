/**
 * @file arena.c
 * @brief Static-arena variant — the four init scratch buffers, caller-owned.
 *
 * noctilio_init() used to malloc exactly four blocks: mix_buf_a, mix_buf_b,
 * bus_tape_buf and pitch_tmp (src/core/engine.c before the arena existed).
 * They are the render path's whole working set, and the first thing a host
 * with no heap trips over — init cannot even complete. (Not the ONLY thing:
 * the vocoder, the file codec and the spectrogram engine allocate on the
 * control path. docs/ARENA.md §9 names them; this TU is the four init
 * buffers.) This TU owns their layout so there is one definition of "how much
 * scratch the engine needs":
 *
 *   noctilio_arena_bytes(cfg)  the runtime query a host sizes its buffer with
 *   NOCTILIO_ARENA_SIZE(...)   the same arithmetic as a compile-time constant
 *   noc_scratch_apply()        the carve (arena) or the malloc (heap)
 *
 * The storage is relocated, not replaced: the same four pointers, the same
 * caps, the same contents. test_arena.c pins that with a golden render hash
 * captured before this file existed.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio_arena.h"
#include "noctilio_internal.h"

#include <stdlib.h>

/* ── Alignment invariants, checked at compile time ──────────────────────
 *
 * The rule is only sound if the alignment is a power of two and covers every
 * scalar the render path reads out of these regions. A wrong value here is a
 * misaligned access on the target, so it fails the build instead. */
_Static_assert(NOCTILIO_ARENA_ALIGN != 0u, "arena alignment must be non-zero");
_Static_assert((NOCTILIO_ARENA_ALIGN & (NOCTILIO_ARENA_ALIGN - 1u)) == 0u,
               "arena alignment must be a power of two");
_Static_assert(_Alignof(noctilio_stereo_f32_t) <= NOCTILIO_ARENA_ALIGN,
               "arena alignment must cover the frame type");
_Static_assert(_Alignof(double) <= NOCTILIO_ARENA_ALIGN,
               "arena alignment must cover double");
_Static_assert(_Alignof(void *) <= NOCTILIO_ARENA_ALIGN,
               "arena alignment must cover pointers");

/* ── Arena bookkeeping ────────────────────────────────────────────────────
 *
 * Empty base == heap mode. Written only by noc_scratch_apply/carve, cleared
 * only by noc_scratch_release, so a stale descriptor is not representable:
 * every path that removes the storage also clears the record. */
static noctilio_arena_t s_arena;

/* ── Layout ───────────────────────────────────────────────────────────────
 *
 * The frame counts live in noctilio_arena.h so a host can size a static
 * buffer; this is the only place they are turned into byte offsets. */
typedef struct {
    size_t   mix_a;   /* mix_buf_a: per-track decode scratch */
    size_t   mix_b;   /* mix_buf_b: resampled staging (distinct input) */
    size_t   tape;    /* bus_tape_buf: master tape-speed inner area */
    size_t   pitch;   /* pitch_tmp: vocoder feed/staging */
    uint32_t tape_frames;
    uint32_t pitch_frames;
} noc_layout_t;

static noc_layout_t noc_layout_of(const noctilio_config_t *config) {
    const size_t fb = sizeof(noctilio_stereo_f32_t);
    noc_layout_t l;

    l.mix_a = NOCTILIO_ARENA_ALIGN_UP(NOCTILIO_ARENA_MIX_FRAMES(config->buffer_frames) * fb);
    l.mix_b = l.mix_a;
    l.tape = NOCTILIO_ARENA_ALIGN_UP(NOCTILIO_ARENA_TAPE_FRAMES(config->buffer_frames) * fb);
    l.pitch = NOCTILIO_ARENA_ALIGN_UP(NOCTILIO_ARENA_PITCH_FRAMES(config->buffer_frames) * fb);
    /* The caps the render path uses are frame counts, unchanged: the padding
     * above only rounds the regions, it never shrinks what they hold. */
    l.tape_frames = (uint32_t)NOCTILIO_ARENA_TAPE_FRAMES(config->buffer_frames);
    l.pitch_frames = (uint32_t)NOCTILIO_ARENA_PITCH_FRAMES(config->buffer_frames);
    return l;
}

/* ── Range overlap (overflow-free) ────────────────────────────────────────
 *
 * Subtraction form: `up + un` can wrap for a caller-supplied size, and a
 * wrapped bound would silently report "no overlap". */
static bool noc_ranges_overlap(const void *a, size_t an, const void *b, size_t bn) {
    const uintptr_t ap = (uintptr_t)a;
    const uintptr_t bp = (uintptr_t)b;

    if (an == 0u || bn == 0u)
        return false;
    if (ap <= bp)
        return (bp - ap) < an;
    return (ap - bp) < bn;
}

/* ── Size query ───────────────────────────────────────────────────────── */

size_t noctilio_arena_bytes(const noctilio_config_t *config) {
    noc_layout_t l;

    if (!config || config->sample_rate == 0u || config->buffer_frames == 0u)
        return 0;

    l = noc_layout_of(config);
    return l.mix_a + l.mix_b + l.tape + l.pitch;
}

/* ── Validation (pure) ────────────────────────────────────────────────── */

noctilio_err_t noc_scratch_check(const noctilio_config_t *config,
                                 const noctilio_arena_t *arena) {
    if (!config || config->sample_rate == 0u || config->buffer_frames == 0u)
        return NOCTILIO_ERR_PARAM;
    if (!arena)
        return NOCTILIO_OK; /* heap mode */

    if (!arena->base)
        return NOCTILIO_ERR_PARAM;
    /* Overlap is checked BEFORE alignment: a pointer into the engine
     * singleton is usually not 16-aligned either, so "misaligned" would be a
     * misleading name for it. The range check does not care about alignment. */
    /* The engine singleton IS the core state: the tracks, the codec handles,
     * the tape phases, the pitch spills and the four scratch pointers all
     * live in it. An arena overlapping it would have the carve overwrite live
     * engine state (and the render path overwrite the caller's buffer)
     * — refused before a single byte is written. The arena's own descriptor is
     * checked too: carving over it would corrupt the record that keeps
     * noctilio_shutdown() from freeing caller memory. */
    if (noc_ranges_overlap(arena->base, arena->bytes, &g_noc, sizeof(g_noc)) ||
        noc_ranges_overlap(arena->base, arena->bytes, &s_arena, sizeof(s_arena)))
        return NOCTILIO_ERR_ARENA_OVERLAP;
    if (((uintptr_t)arena->base & (uintptr_t)(NOCTILIO_ARENA_ALIGN - 1u)) != 0u)
        return NOCTILIO_ERR_ARENA_MISALIGNED;
    if (arena->bytes < noctilio_arena_bytes(config))
        return NOCTILIO_ERR_ARENA_TOO_SMALL;

    return NOCTILIO_OK;
}

/* ── Carve (arena mode) ───────────────────────────────────────────────── */

static noctilio_err_t noc_scratch_carve(const noctilio_config_t *config,
                                        const noctilio_arena_t *arena) {
    const noc_layout_t l = noc_layout_of(config);
    const size_t need = l.mix_a + l.mix_b + l.tape + l.pitch;
    unsigned char *base = (unsigned char *)arena->base;

    /* Belt and braces: apply() is only reached after check() passed, but a
     * too-small buffer must never be carved. */
    if (arena->bytes < need)
        return NOCTILIO_ERR_ARENA_TOO_SMALL;

    /* Offsets, not pointer arithmetic on a typed pointer: each region starts
     * on a multiple of NOCTILIO_ARENA_ALIGN from an aligned base. */
    g_noc.mix_buf_a = (noctilio_stereo_f32_t *)base;
    g_noc.mix_buf_b = (noctilio_stereo_f32_t *)(base + l.mix_a);
    g_noc.bus_tape_buf = (noctilio_stereo_f32_t *)(base + l.mix_a + l.mix_b);
    g_noc.pitch_tmp = (noctilio_stereo_f32_t *)(base + l.mix_a + l.mix_b + l.tape);
    g_noc.bus_tape_cap = l.tape_frames;
    g_noc.pitch_tmp_cap = l.pitch_frames;

    s_arena = *arena;
    return NOCTILIO_OK;
}

/* ── Allocate (heap mode) ─────────────────────────────────────────────────
 *
 * Byte-for-byte the allocation noctilio_init() made before the arena: same
 * four sizes (the UNALIGNED ones — the padding in noc_layout_of() exists only
 * so the four arena regions can share one aligned base), same order, same
 * failure unwind (a partial failure leaves the pointers NULL and the engine
 * uninitialised, exactly as before). Only the frame-count arithmetic moved,
 * and it moved into the macros noctilio_arena.h owns, so the sizes cannot
 * drift from the size query. */
static noctilio_err_t noc_scratch_malloc(const noctilio_config_t *config) {
    const size_t fb = sizeof(noctilio_stereo_f32_t);
    const size_t mix_bytes = NOCTILIO_ARENA_MIX_FRAMES(config->buffer_frames) * fb;

    g_noc.mix_buf_a = (noctilio_stereo_f32_t *)malloc(mix_bytes);
    if (!g_noc.mix_buf_a)
        return NOCTILIO_ERR_NOMEM;

    g_noc.mix_buf_b = (noctilio_stereo_f32_t *)malloc(mix_bytes);
    if (!g_noc.mix_buf_b) {
        free(g_noc.mix_buf_a);
        g_noc.mix_buf_a = NULL;
        return NOCTILIO_ERR_NOMEM;
    }

    g_noc.bus_tape_cap = (uint32_t)NOCTILIO_ARENA_TAPE_FRAMES(config->buffer_frames);
    g_noc.bus_tape_buf =
        (noctilio_stereo_f32_t *)malloc((size_t)g_noc.bus_tape_cap * sizeof(*g_noc.bus_tape_buf));
    if (!g_noc.bus_tape_buf) {
        free(g_noc.mix_buf_a);
        g_noc.mix_buf_a = NULL;
        free(g_noc.mix_buf_b);
        g_noc.mix_buf_b = NULL;
        g_noc.bus_tape_cap = 0;
        return NOCTILIO_ERR_NOMEM;
    }

    g_noc.pitch_tmp_cap = (uint32_t)NOCTILIO_ARENA_PITCH_FRAMES(config->buffer_frames);
    g_noc.pitch_tmp =
        (noctilio_stereo_f32_t *)malloc((size_t)g_noc.pitch_tmp_cap * sizeof(*g_noc.pitch_tmp));
    if (!g_noc.pitch_tmp) {
        free(g_noc.mix_buf_a);
        g_noc.mix_buf_a = NULL;
        free(g_noc.mix_buf_b);
        g_noc.mix_buf_b = NULL;
        free(g_noc.bus_tape_buf);
        g_noc.bus_tape_buf = NULL;
        g_noc.bus_tape_cap = 0;
        g_noc.pitch_tmp_cap = 0;
        return NOCTILIO_ERR_NOMEM;
    }

    return NOCTILIO_OK;
}

/* ── Attach / release ─────────────────────────────────────────────────── */

noctilio_err_t noc_scratch_apply(const noctilio_config_t *config,
                                 const noctilio_arena_t *arena) {
    noctilio_err_t err;

    if (!config || config->sample_rate == 0u || config->buffer_frames == 0u)
        return NOCTILIO_ERR_PARAM;

    if (!arena)
        return noc_scratch_malloc(config);

    err = noc_scratch_check(config, arena);
    if (err != NOCTILIO_OK)
        return err;
    return noc_scratch_carve(config, arena);
}

void noc_scratch_release(void) {
    /* Heap mode frees; arena mode must not (the caller owns that memory, and
     * free() on it would corrupt the caller's allocator). */
    if (!s_arena.base) {
        free(g_noc.mix_buf_a);
        free(g_noc.mix_buf_b);
        free(g_noc.bus_tape_buf);
        free(g_noc.pitch_tmp);
    }

    g_noc.mix_buf_a = NULL;
    g_noc.mix_buf_b = NULL;
    g_noc.bus_tape_buf = NULL;
    g_noc.bus_tape_cap = 0;
    g_noc.pitch_tmp = NULL;
    g_noc.pitch_tmp_cap = 0;

    s_arena.base = NULL;
    s_arena.bytes = 0;
}

/* ── Introspection ────────────────────────────────────────────────────── */

bool noctilio_arena_active(void) {
    return s_arena.base != NULL;
}
