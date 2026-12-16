/**
 * @file mp3_embedded.c
 * @brief Embedded MP3 decoder — no stdio, no heap, caller-supplied instance.
 *
 * This is the DEVICE path of the codec layer. It is deliberately NOT wired
 * into `struct noctilio_codec_ctx` (src/codec/codec.c): that context is
 * built around a `FILE *` and a path, and this decoder must never see
 * either. The two live side by side — file WAV decode keeps its stdio,
 * embedded MP3 gets a read callback — and neither calls the other, which is
 * also why the web build leaves this file out: it is in WEB_EXCLUDED in
 * scripts/build-noctilio-wasm.mjs, nothing on the web side calls
 * noctilio_mp3_*, and that script's drift gate fails the build if a source
 * under src/ is in neither the engine list nor the exclusion list.
 *
 * Shape of the thing:
 *
 *   caller: static noctilio_mp3_instance_t inst;      <- 16 KiB, no malloc
 *   caller: noctilio_mp3_read_fn  read;               <- bytes from anywhere
 *   noctilio_mp3_open(&inst, read, user, &info);      <- first frame decoded
 *   noctilio_mp3_read(&inst, frames, n, &decoded);    <- interleaved S16
 *   noctilio_mp3_close(&inst);
 *
 * The MP3 implementation is vendored minimp3 (CC0, single file). It is
 * pulled in HERE, exactly once, as part of this translation unit:
 *
 *   - `cmake/link_all_check.cmake` compares the library source list against
 *     a recursive glob of every .c under `src/`, so a source outside `src/`
 *     cannot be listed
 *     without failing that gate; including it keeps the archive
 *     self-contained (one object, one definition site) for install
 *     consumers;
 *   - compiling `third_party/minimp3/minimp3.c` as a SECOND TU would define
 *     every `mp3dec_*` symbol twice and fail the link.
 *
 * No vendor type escapes this file: the public header sees only an opaque
 * byte-blob instance (include/noctilio/noctilio_mp3.h).
 *
 * Frame accounting here is integer-only (`uint32_t`). The float arithmetic
 * lives inside minimp3, where it belongs.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio_mp3.h"

#include <string.h>

/* The vendored decoder, compiled as part of this TU. Path is relative to
 * this file so no include directory has to know about third_party/ (the ARM
 * size gate compiles this file with only -Iinclude -Isrc). */
#include "../../third_party/minimp3/minimp3.c"

/* ── Sizing ───────────────────────────────────────────────────────────── */

/* Compressed-byte staging. Must hold the largest legal MPEG frame plus its
 * header: free-format frames go up to MAX_FREE_FORMAT_FRAME_SIZE (2,304 B),
 * so 4 KiB leaves slack and keeps the read callback coarse-grained. */
#define NOC_MP3_STAGE_BYTES 4096u

/* One decoded MPEG frame: at most 1,152 samples per channel, interleaved.
 * MINIMP3_MAX_SAMPLES_PER_FRAME is exactly 1152*2 int16. */
#define NOC_MP3_PCM_SAMPLES MINIMP3_MAX_SAMPLES_PER_FRAME

/* Lookahead before a decode is worth attempting.
 *
 * minimp3 CONFIRMS a frame by checking that the NEXT frame header sits at
 * `frame_size` bytes ahead (that is how it distinguishes a real frame from a
 * sync pattern in noise). Hand it a buffer that ends one or two bytes into
 * the next frame and it cannot confirm anything, so mp3d_find_frame()
 * reports "no frame here" and returns the WHOLE buffer as consumed — the
 * caller then throws away seconds of valid audio. (Observed: a 17,135-byte
 * 1 s fixture decoded as 30 of its 41 frames with a greedy 4 KiB stage.)
 *
 * So: only decode while a worst-case frame plus a header is still staged.
 * At EOF there is nothing more to wait for, and the tail is decoded as-is. */
#define NOC_MP3_LOOKAHEAD (MAX_FREE_FORMAT_FRAME_SIZE + HDR_SIZE)

/* ── Instance layout (private; the public type is a byte blob) ────────── */

struct noctilio_mp3_impl {
    /* Decoder state, supplied by the caller's instance — never malloc'd. */
    mp3dec_t             dec;
    mp3dec_frame_info_t  frame;

    /* Byte source. */
    noctilio_mp3_read_fn read;
    void                *user;

    /* Compressed-byte staging: [stage_pos, stage_len) is unconsumed. */
    uint8_t  stage[NOC_MP3_STAGE_BYTES];
    uint32_t stage_len;
    uint32_t stage_pos;

    /* Decoded PCM not yet handed to the caller (partial drains). */
    int16_t  pcm[NOC_MP3_PCM_SAMPLES];
    uint32_t pcm_pending;   /* stereo frames left in pcm[] */
    uint32_t pcm_pos;       /* read cursor into pcm[], in stereo frames */

    /* Stream format, adopted from the first frame header. */
    uint32_t sample_rate;
    uint32_t bitrate_kbps;
    uint32_t frames_decoded;
    uint16_t frame_samples;
    uint8_t  channels;
    uint8_t  layer;

    uint8_t  open;
    uint8_t  starved;       /* decoder asked for more bytes than we had */
    uint8_t  eof;           /* the read callback reported end of stream */
};

/* The instance must fit the public blob, and be no more aligned than it.
 * If minimp3 ever grows, this is a compile error, not a heap fallback. */
_Static_assert(sizeof(struct noctilio_mp3_impl) <= NOCTILIO_MP3_INSTANCE_BYTES,
               "noctilio_mp3_instance_t is too small for the decoder; raise "
               "NOCTILIO_MP3_INSTANCE_BYTES and re-measure (third_party/README.md)");
_Static_assert(_Alignof(struct noctilio_mp3_impl) <= _Alignof(noctilio_mp3_instance_t),
               "noctilio_mp3_instance_t must be at least as aligned as the decoder");
/* The staging buffer must hold one maximum-size MPEG frame + header, plus
 * the lookahead needed to confirm it. */
_Static_assert(NOC_MP3_STAGE_BYTES > NOC_MP3_LOOKAHEAD,
               "staging buffer cannot hold the largest legal MPEG frame plus lookahead");
/* One MPEG frame is at most 1152 samples per channel; two channels. */
_Static_assert(NOC_MP3_PCM_SAMPLES >= 2 * 1152,
               "PCM scratch cannot hold one interleaved MPEG frame");

static struct noctilio_mp3_impl *noc_mp3_impl(noctilio_mp3_instance_t *inst) {
    return (struct noctilio_mp3_impl *)(void *)inst;
}

static const struct noctilio_mp3_impl *noc_mp3_impl_const(
    const noctilio_mp3_instance_t *inst) {
    return (const struct noctilio_mp3_impl *)(const void *)inst;
}

/* ── Byte source ──────────────────────────────────────────────────────── */

/**
 * Top up the staging buffer from the caller's read callback.
 *
 * Consumed bytes are compacted away first, so the buffer never grows past
 * NOC_MP3_STAGE_BYTES. `*eof` is set when the source reported end of
 * stream; that is a successful call with zero bytes, not an error.
 */
static noctilio_mp3_status_t noc_mp3_fill(struct noctilio_mp3_impl *impl, bool *eof) {
    uint32_t cap, got;

    *eof = false;

    if (impl->stage_pos > 0u) {
        uint32_t live = impl->stage_len - impl->stage_pos;
        if (live > 0u)
            memmove(impl->stage, impl->stage + impl->stage_pos, (size_t)live);
        impl->stage_len = live;
        impl->stage_pos = 0u;
    }

    cap = NOC_MP3_STAGE_BYTES - impl->stage_len;
    if (cap == 0u) {
        /* A "frame" larger than the staging buffer is not an MPEG frame.
         * Unreachable for a real stream (MAX_FREE_FORMAT_FRAME_SIZE is
         * 2,304 B), kept as a named refusal rather than an infinite loop. */
        return NOCTILIO_MP3_ERR_STREAM;
    }

    got = impl->read(impl->user, impl->stage + impl->stage_len, cap);
    if (got > cap)
        return NOCTILIO_MP3_ERR_IO; /* callback overran the buffer it was given */

    if (got == 0u) {
        *eof = true;
        return NOCTILIO_MP3_OK;
    }

    impl->stage_len += got;
    return NOCTILIO_MP3_OK;
}

/* ── One frame ────────────────────────────────────────────────────────── */

/**
 * Does this byte range begin with a well-formed MPEG audio frame header?
 *
 * This is the standard 11-bit-sync + reserved-field test, and it is the
 * whole difference between the two ways a stream can end:
 *   - a tail that starts with a header and produced no frame is a frame the
 *     stream ended INSIDE of (minimp3 confirms a frame by finding the next
 *     header after it, and the bytes after it are simply not there);
 *   - a tail that does not start with a header is trailing junk (an ID3v1
 *     tag, zero padding) and the stream ended cleanly.
 */
static bool noc_mp3_is_frame_start(const uint8_t *p, uint32_t n) {
    uint8_t version, layer, bitrate, srate;

    if (n < 4u || p[0] != 0xFFu || (p[1] & 0xE0u) != 0xE0u)
        return false;

    version = (uint8_t)((p[1] >> 3) & 0x3u); /* 1 = reserved */
    layer = (uint8_t)((p[1] >> 1) & 0x3u);   /* 0 = reserved */
    if (version == 1u || layer == 0u)
        return false;

    bitrate = (uint8_t)((p[2] >> 4) & 0xFu); /* 15 = bad */
    srate = (uint8_t)((p[2] >> 2) & 0x3u);   /* 3 = reserved */
    if (bitrate == 15u || srate == 3u)
        return false;

    return true;
}

/**
 * Ensure at least one decoded PCM frame is pending, or explain why not.
 *
 * Returns NOCTILIO_MP3_OK with impl->pcm_pending > 0 when a frame is ready,
 * NOCTILIO_MP3_OK with *ended == true at a clean end of stream (stream
 * ended on a frame boundary), or a named failure:
 *   ERR_TRUNCATED — the source ended mid-frame,
 *   ERR_STREAM    — the source never yielded a decodable frame,
 *   ERR_IO        — the read callback misbehaved.
 *
 * A truncated or unparseable tail is a STOP, never silence: nothing is
 * emitted for a frame that did not decode.
 */
static noctilio_mp3_status_t noc_mp3_next_frame(struct noctilio_mp3_impl *impl,
                                                bool *ended) {
    *ended = false;

    while (impl->pcm_pending == 0u) {
        if (impl->stage_len > impl->stage_pos) {
            uint32_t avail = impl->stage_len - impl->stage_pos;

            if (avail > NOC_MP3_LOOKAHEAD || impl->eof) {
                int samples = mp3dec_decode_frame(
                    &impl->dec, impl->stage + impl->stage_pos, (int)avail, impl->pcm,
                    &impl->frame);

                if (samples > 0) {
                    uint32_t n = (uint32_t)samples; /* per channel */

                    impl->starved = 0u;
                    impl->stage_pos += (uint32_t)impl->frame.frame_bytes;

                    /* Adopt the stream format from the frame header. */
                    impl->sample_rate = (uint32_t)impl->frame.hz;
                    impl->bitrate_kbps = (uint32_t)impl->frame.bitrate_kbps;
                    impl->frame_samples = (uint16_t)samples;
                    impl->channels = (uint8_t)impl->frame.channels;
                    impl->layer = (uint8_t)impl->frame.layer;

                    if (impl->frame.channels == 1) {
                        /* Upmix in place, back to front so nothing is
                         * overwritten before it is read: the API promises
                         * interleaved stereo regardless of source layout. */
                        uint32_t i = n;
                        while (i-- > 0u) {
                            impl->pcm[i * 2u] = impl->pcm[i];
                            impl->pcm[i * 2u + 1u] = impl->pcm[i];
                        }
                    }

                    impl->pcm_pending = n;
                    impl->pcm_pos = 0u;
                    break;
                }

                if (impl->frame.frame_bytes > 0) {
                    uint32_t dropped = (uint32_t)impl->frame.frame_bytes;

                    /* At EOF, bytes the decoder could not turn into a frame
                     * are the tail of the stream. If that tail begins with a
                     * frame header, the stream ended inside a frame: report
                     * it instead of calling the cut a clean end. Trailing
                     * junk (an ID3v1 tag, padding) does not begin with a
                     * header and is dropped silently, as it should be. */
                    if (impl->eof && dropped == avail &&
                        noc_mp3_is_frame_start(impl->stage + impl->stage_pos, avail))
                        return NOCTILIO_MP3_ERR_TRUNCATED;

                    /* Bytes consumed without a frame: junk ahead of a sync
                     * word, or the scan that looks for the next one. Drop
                     * them and look again — this is minimp3's resync, and it
                     * is bounded by the bytes actually in the buffer. */
                    impl->stage_pos += dropped;
                    continue;
                }

                /* A header was found but the frame is not complete yet. */
                impl->starved = 1u;
            }
        }

        /* Nothing staged, or not enough lookahead to confirm a frame:
         * top up. This is also where the END of the stream is discovered —
         * but a discovery is not a decision: the bytes already staged are
         * still decoded first (impl->eof is what lets the step above decode
         * a tail shorter than the lookahead), and only an EMPTY stage ends
         * the stream. Returning at the first EOF report dropped the last
         * five frames of the 1 s fixture — the bytes were in the buffer and
         * were never looked at. */
        if (!impl->eof) {
            bool eof = false;
            noctilio_mp3_status_t st = noc_mp3_fill(impl, &eof);
            if (st != NOCTILIO_MP3_OK)
                return st;
            if (eof)
                impl->eof = 1u;
            continue;
        }

        /* End of stream, nothing left to decode. */
        if (impl->starved)
            return NOCTILIO_MP3_ERR_TRUNCATED;
        if (impl->frames_decoded == 0u)
            return NOCTILIO_MP3_ERR_STREAM;
        *ended = true;
        return NOCTILIO_MP3_OK;
    }

    return NOCTILIO_MP3_OK;
}

/* ── Public API ───────────────────────────────────────────────────────── */

noctilio_mp3_status_t noctilio_mp3_open(noctilio_mp3_instance_t *inst,
                                        noctilio_mp3_read_fn read, void *user,
                                        noctilio_mp3_info_t *info) {
    struct noctilio_mp3_impl *impl;
    noctilio_mp3_status_t st;
    bool ended = false;

    if (!inst || !read)
        return NOCTILIO_MP3_ERR_PARAM;

    impl = noc_mp3_impl(inst);
    memset(impl, 0, sizeof(*impl));
    impl->read = read;
    impl->user = user;
    mp3dec_init(&impl->dec);

    /* Decode the first frame here: the caller needs the sample rate and
     * channel count BEFORE it can configure an I2S ring, and the frame is
     * held for the first read. */
    st = noc_mp3_next_frame(impl, &ended);
    if (st != NOCTILIO_MP3_OK)
        return st;
    if (ended)
        return NOCTILIO_MP3_ERR_STREAM; /* source had no frame at all */

    impl->open = 1u;

    if (info) {
        info->sample_rate = impl->sample_rate;
        info->bitrate_kbps = impl->bitrate_kbps;
        info->frames = 0u;
        info->frame_samples = impl->frame_samples;
        info->channels = impl->channels;
        info->layer = impl->layer;
    }

    return NOCTILIO_MP3_OK;
}

noctilio_mp3_status_t noctilio_mp3_read(noctilio_mp3_instance_t *inst,
                                        noctilio_stereo_s16_t *out,
                                        uint32_t max_frames, uint32_t *decoded) {
    struct noctilio_mp3_impl *impl;

    if (!inst || !out || !decoded || max_frames == 0u)
        return NOCTILIO_MP3_ERR_PARAM;

    *decoded = 0u;

    impl = noc_mp3_impl(inst);
    if (!impl->open)
        return NOCTILIO_MP3_ERR_INSTANCE;

    for (;;) {
        uint32_t produced = *decoded;
        uint32_t room, n;
        bool ended = false;
        noctilio_mp3_status_t st;

        if (produced == max_frames)
            return NOCTILIO_MP3_OK;

        st = noc_mp3_next_frame(impl, &ended);
        if (st != NOCTILIO_MP3_OK)
            return st; /* *decoded keeps whatever was produced before the stop */
        if (ended)
            return NOCTILIO_MP3_OK; /* *decoded == frames produced, 0 == clean EOF */

        /* Drain pending PCM, in whole stereo frames. */
        room = max_frames - produced;
        n = (impl->pcm_pending < room) ? impl->pcm_pending : room;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t s = (impl->pcm_pos + i) * 2u;
            out[produced + i].left = impl->pcm[s];
            out[produced + i].right = impl->pcm[s + 1u];
        }

        impl->pcm_pos += n;
        impl->pcm_pending -= n;
        impl->frames_decoded += n;
        *decoded = produced + n;
    }
}

noctilio_mp3_status_t noctilio_mp3_get_info(const noctilio_mp3_instance_t *inst,
                                            noctilio_mp3_info_t *info) {
    const struct noctilio_mp3_impl *impl;

    if (!inst || !info)
        return NOCTILIO_MP3_ERR_PARAM;

    impl = noc_mp3_impl_const(inst);
    if (!impl->open)
        return NOCTILIO_MP3_ERR_INSTANCE;

    info->sample_rate = impl->sample_rate;
    info->bitrate_kbps = impl->bitrate_kbps;
    info->frames = impl->frames_decoded;
    info->frame_samples = impl->frame_samples;
    info->channels = impl->channels;
    info->layer = impl->layer;
    return NOCTILIO_MP3_OK;
}

void noctilio_mp3_close(noctilio_mp3_instance_t *inst) {
    if (!inst)
        return;
    /* Nothing to release: no allocation was ever made. Zeroing makes a
     * use-after-close a named NOCTILIO_MP3_ERR_INSTANCE instead of a read
     * through stale decoder state. */
    memset(inst, 0, sizeof(*inst));
}
