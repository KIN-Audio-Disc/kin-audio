/**
 * @file noctilio_web_pcm.c
 * @brief Noctilio web runtime: freestanding libc shims, in-memory codec,
 * and the PCM track-load entry point for noctilio.wasm.
 *
 * This translation unit is what makes the web build import-free
 * (AudioWorklet-safe: instantiated with NO import object):
 *
 *  - Heap: a small first-fit allocator (malloc/calloc/free) over pages
 *    grown with the wasm memory.grow builtin. free() really frees
 *    (address-ordered free list with coalescing), so engine
 *    init/shutdown cycles and track reloads do not leak.
 *  - clock(): time is compiled OUT of the web build — this stub returns
 *    0, so the spectro stats accumulator stays 0 and no host clock is
 *    ever read. DSP output is unaffected (stats never feed audio).
 *  - Codec: the filesystem codec (src/codec/codec.c) is NOT compiled
 *    into the web build — no fopen, no file descriptors, no WASI. The
 *    noctilio_decode_* symbols are implemented here over an in-RAM PCM
 *    copy installed by nw_track_load_pcm. The engine consumes them
 *    through the same public/private boundary, so mixer/track logic is
 *    untouched and host-vs-web renders stay bit-identical. EOF is a named
 *    status here too (NOCTILIO_ERR_EOF with a valid partial count), and
 *    noctilio_decode_get_format has the same cursor-neutral contract as
 *    the host codec.
 *  - Transport: nw_track_load_pcm takes F32 interleaved PCM from JS
 *    (mono or stereo plus its sample rate), copies it onto the heap,
 *    and installs it exactly the way noctilio_track_load installs a
 *    decoded file (same defaults, same tape/vocoder reset).
 *
 * No DSP lives here: conversion uses plain copies, resampling/pitch run
 * in the engine when the track parameters ask for them.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include "noctilio_internal.h"

#include <string.h>
#include <time.h>

/* ═══════════════════════════════════════════════════════════════════════
 *  1. Heap — first-fit free list over memory.grow pages
 * ═══════════════════════════════════════════════════════════════════════
 *
 * The heap starts at the first page past the module's initial memory
 * (statics and the stack live below that line) and grows on demand. Each
 * block carries its total size; free blocks chain through their payload.
 * Sizes stay 8-aligned so every payload can hold doubles and i64s. */

#define NW_PAGE_BYTES 65536u
#define NW_ALIGN 8u

typedef struct nw_free {
    size_t size; /* whole block including this header */
    struct nw_free *next;
} nw_free_t;

static nw_free_t *nw_freelist;
static unsigned char *nw_brk;

static size_t nw_round(size_t n) {
    return (n + (NW_ALIGN - 1u)) & ~(size_t)(NW_ALIGN - 1u);
}

/** Extend the heap by at least n bytes. Returns the new region or NULL. */
static void *nw_more(size_t n) {
    size_t cur_pages = __builtin_wasm_memory_size(0);
    uintptr_t cur_end = (uintptr_t)cur_pages * (uintptr_t)NW_PAGE_BYTES;
    void *p;

    if (nw_brk == 0)
        nw_brk = (unsigned char *)cur_end;
    if ((uintptr_t)nw_brk + n > cur_end) {
        size_t delta = ((uintptr_t)nw_brk + n - cur_end + (NW_PAGE_BYTES - 1u)) / NW_PAGE_BYTES;
        if (__builtin_wasm_memory_grow(0, delta) == (size_t)-1)
            return 0;
    }
    p = nw_brk;
    nw_brk += n;
    return p;
}

void *malloc(size_t n) {
    size_t need;
    nw_free_t **pp;
    nw_free_t *b;

    if (n == 0)
        n = 1;
    need = nw_round(n) + sizeof(nw_free_t);

    /* First fit. */
    for (pp = &nw_freelist; *pp != 0; pp = &(*pp)->next) {
        size_t rem;
        b = *pp;
        if (b->size < need)
            continue;
        rem = b->size - need;
        if (rem >= sizeof(nw_free_t) + NW_ALIGN) {
            /* Split: keep the tail on the list. */
            nw_free_t *tail = (nw_free_t *)((unsigned char *)b + need);
            tail->size = rem;
            tail->next = b->next;
            *pp = tail;
            b->size = need;
        } else {
            *pp = b->next;
        }
        return (void *)(b + 1);
    }

    /* No fit: grow. */
    b = (nw_free_t *)nw_more(need);
    if (b == 0)
        return 0;
    b->size = need;
    return (void *)(b + 1);
}

void free(void *ptr) {
    nw_free_t *b;
    nw_free_t **pp;

    if (ptr == 0)
        return;
    b = ((nw_free_t *)ptr) - 1;

    /* Address-ordered insert so neighbours can coalesce. */
    for (pp = &nw_freelist; *pp != 0 && *pp < b; pp = &(*pp)->next)
        ;
    b->next = *pp;
    *pp = b;

    /* Coalesce with the next block. */
    if (b->next != 0 && (unsigned char *)b + b->size == (unsigned char *)b->next) {
        b->size += b->next->size;
        b->next = b->next->next;
    }
    /* Coalesce with the previous block: find the predecessor again. */
    for (pp = &nw_freelist; *pp != 0 && *pp != b; pp = &(*pp)->next) {
        nw_free_t *prev = *pp;
        if ((unsigned char *)prev + prev->size == (unsigned char *)b) {
            prev->size += b->size;
            prev->next = b->next;
            break;
        }
    }
}

void *calloc(size_t nmemb, size_t size) {
    size_t total;
    void *p;

    if (size != 0 && nmemb > (size_t)-1 / size)
        return 0; /* overflow */
    total = nmemb * size;
    p = malloc(total);
    if (p != 0 && total != 0)
        memset(p, 0, total);
    return p;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  2. Clock — compiled out
 * ═══════════════════════════════════════════════════════════════════════
 *
 * spectro.c times its stats through clock() (the non-POSIX fallback —
 * wasm defines neither __unix__ nor __APPLE__). The web build reads no
 * host clock: this stub returns 0, so stat_ns accumulates 0 and the
 * samples_clock_ns / realtime_load readouts stay 0. Deterministic, and
 * audio-identical — stats never feed the render path. */

clock_t clock(void) {
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 *  3. In-memory codec — the filesystem stays out of the web build
 * ═══════════════════════════════════════════════════════════════════════
 *
 * src/codec/codec.c is excluded from the web link, so this TU provides
 * the other definition of the opaque codec context: a heap copy of the
 * JS-supplied PCM plus a read cursor. decode_read mirrors the host WAV
 * semantics (cap at the stream end, mono upmixed L = R = sample). */

struct noctilio_codec_ctx {
    uint32_t sample_rate;
    uint8_t channels; /* 1 = mono (upmixed), 2 = stereo */
    uint32_t position_frames; /* read cursor */
    uint32_t total_frames; /* stream length */
    float *pcm; /* heap copy: total_frames * channels interleaved F32 */
};

noctilio_err_t noctilio_decode_open(const char *path, noctilio_codec_type_t type,
                                    noctilio_codec_ctx_t **ctx, noctilio_meta_t *meta) {
    (void)type;
    (void)meta;
    if (path == 0 || ctx == 0)
        return NOCTILIO_ERR_PARAM;
    /* No filesystem on the web: stage PCM with nw_track_load_pcm. */
    return NOCTILIO_ERR_NOT_IMPLEMENTED;
}

noctilio_err_t noctilio_decode_read(noctilio_codec_ctx_t *ctx, noctilio_stereo_f32_t *out,
                                    uint32_t max_frames, uint32_t *decoded) {
    uint32_t remaining;
    uint32_t want;
    uint32_t i;

    if (ctx == 0 || out == 0 || decoded == 0)
        return NOCTILIO_ERR_PARAM;
    *decoded = 0;
    if (ctx->pcm == 0)
        return NOCTILIO_ERR_CODEC;

    remaining = (ctx->position_frames < ctx->total_frames)
        ? ctx->total_frames - ctx->position_frames
        : 0u;
    want = (max_frames < remaining) ? max_frames : remaining;

    if (ctx->channels == 1) {
        for (i = 0; i < want; i++) {
            float s = ctx->pcm[ctx->position_frames + i];
            out[i].left = s;
            out[i].right = s;
        }
    } else {
        for (i = 0; i < want; i++) {
            out[i].left = ctx->pcm[(ctx->position_frames + i) * 2u];
            out[i].right = ctx->pcm[(ctx->position_frames + i) * 2u + 1u];
        }
    }

    /* The host file codec reports a short final read as a named EOF with
     * the frames it did decode — never OK with a zero count. Keep that
     * contract here so the mixer's EOF handling is identical on web. */
    ctx->position_frames += want;
    *decoded = want;
    return (want < max_frames || remaining == 0u) ? NOCTILIO_ERR_EOF : NOCTILIO_OK;
}

noctilio_err_t noctilio_decode_get_format(const noctilio_codec_ctx_t *ctx,
                                          noctilio_meta_t *meta) {
    if (ctx == 0 || meta == 0)
        return NOCTILIO_ERR_PARAM;
    if (ctx->pcm == 0)
        return NOCTILIO_ERR_STATE;

    memset(meta, 0, sizeof(*meta));
    meta->sample_rate = ctx->sample_rate;
    meta->channels = ctx->channels;
    /* The web source is F32 from JS, not an S16 file — report 32 bits, not
     * the host WAV's 16, and derive duration the same way as the host. */
    meta->bit_depth = 32u;
    meta->frames = ctx->total_frames;
    if (ctx->sample_rate > 0u)
        meta->duration_ms = (uint32_t)(((uint64_t)ctx->total_frames * 1000u) /
                                       ctx->sample_rate);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_decode_seek(noctilio_codec_ctx_t *ctx, uint32_t frame_pos) {
    if (ctx == 0)
        return NOCTILIO_ERR_STATE;
    /* Same contract as the file codec: the cursor is set, no clamping. */
    ctx->position_frames = frame_pos;
    return NOCTILIO_OK;
}

void noctilio_decode_close(noctilio_codec_ctx_t *ctx) {
    if (ctx == 0)
        return;
    if (ctx->pcm != 0)
        free(ctx->pcm);
    free(ctx);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  4. Transport — nw_track_load_pcm
 * ═══════════════════════════════════════════════════════════════════════ */

int32_t nw_track_load_pcm(uint32_t track_id, uint32_t pcm_ptr, uint32_t frames,
                           uint32_t sample_rate, uint32_t channels) {
    size_t floats;
    float *copy;
    noctilio_codec_ctx_t *c;
    noctilio_track_t *t;
    const float *src;

    if (!noctilio_is_initialised())
        return (int32_t)NOCTILIO_ERR_STATE;
    if (track_id >= (uint32_t)NOCTILIO_MAX_TRACKS)
        return (int32_t)NOCTILIO_ERR_PARAM;
    if (pcm_ptr == 0u || frames == 0u)
        return (int32_t)NOCTILIO_ERR_PARAM;
    if (channels != 1u && channels != 2u)
        return (int32_t)NOCTILIO_ERR_PARAM;
    if (sample_rate == 0u)
        return (int32_t)NOCTILIO_ERR_PARAM;

    /* Copy out of linear memory through the exported memory base, exactly
     * like the other boundary copies in noctilio_web_abi.c. The heap copy
     * owns the samples from here on, so the caller's staging area (e.g.
     * the scratch region) is free to reuse immediately. */
    floats = (size_t)frames * (size_t)channels;
    copy = (float *)malloc(floats * sizeof(float));
    if (copy == 0)
        return (int32_t)NOCTILIO_ERR_NOMEM;
    src = (const float *)(uintptr_t)pcm_ptr;
    memcpy(copy, src, floats * sizeof(float));

    c = (noctilio_codec_ctx_t *)malloc(sizeof(*c));
    if (c == 0) {
        free(copy);
        return (int32_t)NOCTILIO_ERR_NOMEM;
    }

    /* Install exactly the way noctilio_track_load installs a decoded
     * file (see src/core/track.c): close the previous codec, same
     * defaults (0 dB, centre, rate 1.0, pitch 0), cursor at zero, length
     * from the stream — sample-exact, no duration derivation. */
    if (g_noc.codec_ctx[track_id] != 0) {
        noctilio_decode_close(g_noc.codec_ctx[track_id]);
        g_noc.codec_ctx[track_id] = 0;
    }
    c->sample_rate = sample_rate;
    c->channels = (uint8_t)channels;
    c->position_frames = 0;
    c->total_frames = frames;
    c->pcm = copy;
    g_noc.codec_ctx[track_id] = c;

    t = &g_noc.tracks[track_id];
    t->state = NOCTILIO_TRACK_STOPPED;
    t->sample_rate = sample_rate;
    t->channels = (uint8_t)channels;
    t->volume_dB = 0.0f;
    t->balance = 0.0f;
    t->rate = 1.0f;
    t->pitch_semitones = 0.0f;
    t->position_frames = 0;
    t->length_frames = frames;

    /* A new source starts with a clean tape phase and no vocoder, same
     * as the file path. */
    noc_tape_reset((uint8_t)track_id);
    noc_pitch_track_destroy((uint8_t)track_id);

    return (int32_t)NOCTILIO_OK;
}
