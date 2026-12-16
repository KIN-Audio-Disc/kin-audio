/**
 * @file codec.c
 * @brief Noctilio codec decode/encode stubs.
 *
 * One translation unit, one `struct noctilio_codec_ctx` covering both
 * directions (decode cursor + encode count side by side). Merged verbatim
 * from decode.c / encode.c (Phase 4a internal restructure — no behaviour
 * change); the two former definitions had different layouts behind the one
 * public opaque typedef, so any future shared helper would have had to be
 * written twice.
 *
 * Supports: WAV (S16 PCM), Opus (to be implemented).
 *
 * MP3 is NOT handled here and must not be: this context is built around a
 * `FILE *` and a path, and the MP3 decoder is the embedded, device-side one
 * (include/noctilio/noctilio_mp3.h, src/codec/mp3_embedded.c) — caller-
 * supplied instance, caller-supplied read callback, no stdio, no heap. The
 * two are separate translation units that never call each other, which is
 * also why the web build leaves both files out (scripts/build-noctilio-wasm.mjs
 * WEB_EXCLUDED) and therefore gains no decoder it cannot drive: nothing on
 * the web side calls noctilio_mp3_*. A path-based MP3 open keeps returning
 * NOCTILIO_ERR_NOT_IMPLEMENTED and says where to look instead.
 *
 * The generic decoder ALSO has a device-ready entry point:
 * noctilio_decode_open_source() runs the same WAV S16 decoder from a
 * caller-owned instance and a read callback — no path, no stdio, no heap.
 * It does not change the MP3 boundary: MP3 bytes handed to it are rejected
 * as CODEC; MP3 stays on noctilio_mp3_* with its own instance type.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Codec context (single definition for both directions) ────────────── */

/* Fixed staging for the source path: the largest frame read is 256 stereo
 * S16 frames = 1024 bytes; the header parse needs no more. Always inside
 * the caller's instance, never allocated. */
#define NOC_CODEC_STAGING_BYTES 2048u

struct noctilio_codec_ctx {
    noctilio_codec_type_t type;
    uint32_t sample_rate;
    uint8_t  channels;
    uint32_t position_frames;   /* decode: read cursor */
    uint32_t total_frames;      /* decode: stream length, when known */
    uint32_t frames_written;    /* encode: frames written so far */
    FILE    *fp;                /* file handle (path decode/encode only) */
    void    *codec_data;        /* codec-specific decode/encode state */
    /* WAV decode: byte offset and size of the data chunk (decode_seek
     * MUST add the offset — the old code sought from byte 0 and silently
     * misaligned every post-seek read by the header length), bytes per
     * frame (channels * bits/8), and the parsed bit depth. */
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t bytes_per_frame;
    uint16_t bits_per_sample;
    bool is_decoder;            /* set only by a successful decode open */

    /* Caller-owned source decode. `source` is false for every path-based
     * context, so the old fopen/calloc path is bit-identical to before. */
    bool source;
    noctilio_codec_read_fn read;
    void *user;
    uint32_t staging_cursor;    /* bytes currently in staging */
    bool source_eof;            /* callback returned 0: no further reads */
    uint8_t staging[NOC_CODEC_STAGING_BYTES];
};

_Static_assert(sizeof(struct noctilio_codec_ctx) <= NOCTILIO_CODEC_INSTANCE_BYTES,
               "noctilio_codec_instance_t cannot hold the source decoder context");
_Static_assert(_Alignof(struct noctilio_codec_ctx) <= _Alignof(noctilio_codec_instance_t),
               "noctilio_codec_instance_t is insufficiently aligned for the decoder");

/* ── Auto-detect codec from file extension ────────────────────────────── */

static noctilio_codec_type_t detect_codec(const char *path) {
    if (!path)
        return NOCTILIO_CODEC_NONE;

    /* Find last '.' in path */
    const char *ext = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '.')
            ext = p + 1;
    }
    if (!ext)
        return NOCTILIO_CODEC_NONE;

    /* Suffix table: same case-insensitive matching semantics and same
     * return values as the former goto ladder. Matching compares at most
     * `len` chars and stops at NUL, so a short/empty extension matches by
     * prefix (e.g. "file." yields MP3) and trailing chars are ignored —
     * quirks preserved verbatim for zero behaviour change. */
    static const struct {
        const char *suffix;
        uint8_t len;
        noctilio_codec_type_t type;
    } table[] = {
        {"mp3", 3, NOCTILIO_CODEC_MP3},
        {"flac", 4, NOCTILIO_CODEC_FLAC},
        {"opus", 4, NOCTILIO_CODEC_OPUS},
        {"wav", 3, NOCTILIO_CODEC_WAV},
    };

    for (size_t k = 0; k < sizeof(table) / sizeof(table[0]); k++) {
        bool match = true;
        for (uint8_t i = 0; i < table[k].len; i++) {
            if (ext[i] == '\0')
                break;
            char c = ext[i];
            if (c >= 'A' && c <= 'Z')
                c += 32;
            if (c != table[k].suffix[i]) {
                match = false;
                break;
            }
        }
        if (match)
            return table[k].type;
    }
    return NOCTILIO_CODEC_NONE;
}

/* ── Decode ───────────────────────────────────────────────────────────── */

/* Little-endian field readers for the RIFF parse. */
static uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ── Caller-owned byte source (no stdio, no allocation) ──────────────── */

/**
 * Fill exactly @p n bytes through the callback. A short return means "more
 * later", so keep asking; 0 is EOF and leaves the destination partly
 * filled. A callback that over-reports its byte count is an IO contract
 * violation, never data. No FILE *, no buffer allocation: @p dst is either
 * the context's fixed staging or a small caller-of-this-helper array.
 */
static noctilio_err_t source_read_exact(noctilio_codec_ctx_t *c, uint8_t *dst,
                                        uint32_t n) {
    if (c->source_eof)
        return NOCTILIO_ERR_EOF;
    for (uint32_t got = 0; got < n;) {
        uint32_t capacity = n - got;
        uint32_t r = c->read(c->user, dst + got, capacity);
        if (r > capacity)
            return NOCTILIO_ERR_IO;
        if (r == 0u) {
            c->source_eof = true;
            return NOCTILIO_ERR_EOF;
        }
        got += r;
    }
    return NOCTILIO_OK;
}

/* The source parser and the file parser make the SAME format decisions.
 * Only the byte transport differs (callback vs fread/fseek). */
static noctilio_err_t source_parse_err(noctilio_err_t e) {
    return (e == NOCTILIO_ERR_IO) ? NOCTILIO_ERR_IO : NOCTILIO_ERR_CODEC;
}

/**
 * RIFF/WAVE header over the byte source: 12-byte header, chunk walk, fmt
 * core, data chunk. Unknown chunks (and fmt extensions plus the odd-size
 * pad byte) are consumed with a fixed 64-byte discard buffer — forward-only,
 * so no seek is needed or invented. `data_offset` stays 0: a source has no
 * byte-addressed cursor.
 */
static noctilio_err_t parse_wav_header_source(noctilio_codec_ctx_t *c,
                                              uint16_t *channels_out,
                                              uint32_t *sr_out,
                                              uint16_t *bits_out,
                                              uint32_t *data_size_out) {
    uint8_t *hdr = c->staging;
    noctilio_err_t err = source_read_exact(c, hdr, 12u);
    if (err)
        return source_parse_err(err);
    if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0)
        return NOCTILIO_ERR_CODEC;

    bool have_fmt = false;
    uint16_t format = 0, channels = 0, bits = 0;
    uint32_t sample_rate = 0, data_size = 0;

    for (;;) {
        uint8_t chunk_hdr[8];
        err = source_read_exact(c, chunk_hdr, sizeof(chunk_hdr));
        if (err) {
            if (err == NOCTILIO_ERR_IO)
                return NOCTILIO_ERR_IO;
            break; /* EOF: no more chunks, validated below */
        }
        uint32_t size = rd_u32le(chunk_hdr + 4);

        if (memcmp(chunk_hdr, "fmt ", 4) == 0) {
            if (size < 16u)
                return NOCTILIO_ERR_CODEC;
            err = source_read_exact(c, c->staging, 16u);
            if (err)
                return source_parse_err(err);
            format = rd_u16le(c->staging);
            channels = rd_u16le(c->staging + 2);
            sample_rate = rd_u32le(c->staging + 4);
            bits = rd_u16le(c->staging + 14);
            have_fmt = true;

            uint32_t rest = size - 16u;
            if (rest & 1u)
                rest++;
            uint8_t discard[64];
            while (rest > 0u) {
                uint32_t n = (rest > sizeof(discard)) ? (uint32_t)sizeof(discard) : rest;
                err = source_read_exact(c, discard, n);
                if (err)
                    return source_parse_err(err);
                rest -= n;
            }
        } else if (memcmp(chunk_hdr, "data", 4) == 0) {
            data_size = size;
            break; /* audio starts here; trailing chunks irrelevant */
        } else {
            uint64_t skip = (uint64_t)size + (size & 1u);
            uint8_t discard[64];
            while (skip > 0u) {
                uint32_t n = (skip > sizeof(discard)) ? (uint32_t)sizeof(discard)
                                                      : (uint32_t)skip;
                err = source_read_exact(c, discard, n);
                if (err)
                    return source_parse_err(err);
                skip -= n;
            }
        }
    }

    if (!have_fmt || data_size == 0u)
        return NOCTILIO_ERR_CODEC;
    if (format != 1u) /* PCM only (same rule as the file parser) */
        return NOCTILIO_ERR_CODEC;
    if (bits != 16u)
        return NOCTILIO_ERR_CODEC;
    if (channels != 1u && channels != 2u)
        return NOCTILIO_ERR_CODEC;
    if (sample_rate == 0u)
        return NOCTILIO_ERR_CODEC;

    *channels_out = channels;
    *sr_out = sample_rate;
    *bits_out = bits;
    *data_size_out = data_size;
    return NOCTILIO_OK;
}

/**
 * Decode up to @p want stereo frames from the byte source into @p out.
 * Staging is the context's fixed buffer; all bytes are interpreted with
 * rd_u16le and converted by the same noctilio_s16_to_f32 / mono-upmix
 * arithmetic as the file path. Returns IO only for a callback contract
 * violation; a dry source yields a short @p frames_read with OK here (the
 * caller turns that into NOCTILIO_ERR_EOF, as on the path decoder).
 */
static noctilio_err_t source_read_frames(noctilio_codec_ctx_t *c,
                                         noctilio_stereo_f32_t *out,
                                         uint32_t want,
                                         uint32_t *frames_read) {
    uint32_t frames = 0u;
    while (frames < want && !c->source_eof) {
        uint32_t chunk = want - frames;
        if (chunk > 256u)
            chunk = 256u;
        uint32_t need = chunk * c->bytes_per_frame;

        c->staging_cursor = 0u;
        while (c->staging_cursor < need) {
            uint32_t capacity = need - c->staging_cursor;
            uint32_t r = c->read(c->user, c->staging + c->staging_cursor, capacity);
            if (r > capacity)
                return NOCTILIO_ERR_IO;
            if (r == 0u) {
                c->source_eof = true;
                break;
            }
            c->staging_cursor += r;
        }

        uint32_t n = c->staging_cursor / c->bytes_per_frame;
        if (c->channels == 1u) {
            for (uint32_t i = 0u; i < n; i++) {
                float s = (float)(int16_t)rd_u16le(c->staging + 2u * i) *
                          (1.0f / 32768.0f);
                out[frames + i].left = s;
                out[frames + i].right = s;
            }
        } else {
            noctilio_stereo_s16_t s16_buf[256];
            for (uint32_t i = 0u; i < n; i++) {
                s16_buf[i].left = (int16_t)rd_u16le(c->staging + 4u * i);
                s16_buf[i].right = (int16_t)rd_u16le(c->staging + 4u * i + 2u);
            }
            noctilio_s16_to_f32(out + frames, s16_buf, n);
        }
        frames += n;
    }
    *frames_read = frames;
    return NOCTILIO_OK;
}

/**
 * Parse a RIFF/WAVE header honestly: walk the chunk list, read the fmt
 * chunk (format tag, channels, sample rate, bits per sample) and locate
 * the data chunk (offset + size). Unknown chunks (fact, LIST, ...) are
 * skipped, including the odd-size pad byte. Returns OK with the stream
 * format filled in, or NOCTILIO_ERR_CODEC for malformed input (bad magic,
 * truncated header, missing fmt/data) and for unsupported WAV variants
 * (non-PCM format tag, bit depths other than 16, channel counts other
 * than 1/2, zero sample rate).
 */
static noctilio_err_t parse_wav_header(FILE *fp, uint16_t *channels_out, uint32_t *sr_out,
                                       uint16_t *bits_out, uint32_t *data_off_out,
                                       uint32_t *data_size_out) {
    uint8_t hdr[12];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr))
        return NOCTILIO_ERR_CODEC;
    if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0)
        return NOCTILIO_ERR_CODEC;

    bool have_fmt = false;
    uint16_t format = 0, channels = 0, bits = 0;
    uint32_t sample_rate = 0;
    uint32_t data_off = 0, data_size = 0;

    for (;;) {
        uint8_t chunk_hdr[8];
        if (fread(chunk_hdr, 1, sizeof(chunk_hdr), fp) != sizeof(chunk_hdr))
            break; /* EOF: stop scanning */
        uint32_t size = rd_u32le(chunk_hdr + 4);

        if (memcmp(chunk_hdr, "fmt ", 4) == 0) {
            /* fmt needs at least the 16-byte PCM core. */
            if (size < 16)
                return NOCTILIO_ERR_CODEC;
            uint8_t fmt[16];
            if (fread(fmt, 1, sizeof(fmt), fp) != sizeof(fmt))
                return NOCTILIO_ERR_CODEC;
            format = rd_u16le(fmt);
            channels = rd_u16le(fmt + 2);
            sample_rate = rd_u32le(fmt + 4);
            bits = rd_u16le(fmt + 14);
            have_fmt = true;
            /* Skip any fmt extension bytes plus the odd-size pad. */
            uint32_t rest = size - 16u;
            if (rest & 1u)
                rest++;
            if (rest > 0 && fseek(fp, (long)rest, SEEK_CUR) != 0)
                return NOCTILIO_ERR_CODEC;
        } else if (memcmp(chunk_hdr, "data", 4) == 0) {
            long off = ftell(fp);
            if (off < 0)
                return NOCTILIO_ERR_CODEC;
            data_off = (uint32_t)off;
            data_size = size;
            break; /* audio starts here; trailing chunks irrelevant */
        } else {
            /* Unknown chunk: skip body plus odd-size pad. */
            uint32_t skip = size + (size & 1u);
            if (fseek(fp, (long)skip, SEEK_CUR) != 0)
                return NOCTILIO_ERR_CODEC;
        }
    }

    if (!have_fmt || data_size == 0)
        return NOCTILIO_ERR_CODEC;
    if (format != 1) /* PCM only: 3 = IEEE float, 6/7 = ALAW/MULAW, ... */
        return NOCTILIO_ERR_CODEC;
    if (bits != 16)
        return NOCTILIO_ERR_CODEC;
    if (channels != 1 && channels != 2)
        return NOCTILIO_ERR_CODEC;
    if (sample_rate == 0)
        return NOCTILIO_ERR_CODEC;

    *channels_out = channels;
    *sr_out = sample_rate;
    *bits_out = bits;
    *data_off_out = data_off;
    *data_size_out = data_size;
    return NOCTILIO_OK;
}

/* One duration formula for both open and the read-only format query: a
 * later query can never disagree with what open reported. Pure field copy
 * from the context — no seek, read or allocation. */
static void fill_decode_meta(const noctilio_codec_ctx_t *c, noctilio_meta_t *meta) {
    memset(meta, 0, sizeof(*meta));
    meta->sample_rate = c->sample_rate;
    meta->channels = c->channels;
    meta->bit_depth = (uint8_t)c->bits_per_sample;
    meta->frames = c->total_frames;
    if (c->sample_rate > 0)
        meta->duration_ms = (uint32_t)((uint64_t)c->total_frames * 1000u /
                                       c->sample_rate);
}

noctilio_err_t noctilio_decode_open(const char *path,
                                    noctilio_codec_type_t type,
                                    noctilio_codec_ctx_t **ctx,
                                    noctilio_meta_t *meta) {
    if (!path || !ctx) return NOCTILIO_ERR_PARAM;

    noctilio_codec_type_t detected = (type != NOCTILIO_CODEC_NONE)
        ? type : detect_codec(path);

    FILE *fp = fopen(path, "rb");
    if (!fp) return NOCTILIO_ERR_IO;

    /* Lossy/container codecs are declared by the enum but have no decoder
     * reachable from a PATH: say so loudly instead of returning fake
     * metadata and garbage samples (audit I10). Unknown extensions (NONE)
     * fall through to the WAV parse, which rejects non-RIFF content.
     *
     * MP3 is the interesting one: the library DOES decode MP3, but only
     * through noctilio_mp3_* (a caller-supplied instance plus a read
     * callback — no path, no FILE *, no heap). Routing it from here would
     * mean giving the embedded decoder a file handle, which the device path
     * must never have, so this stays a refusal and the caller uses the
     * embedded API directly. */
    if (detected == NOCTILIO_CODEC_MP3 || detected == NOCTILIO_CODEC_FLAC ||
        detected == NOCTILIO_CODEC_OPUS) {
        fclose(fp);
        return NOCTILIO_ERR_NOT_IMPLEMENTED;
    }

    noctilio_codec_ctx_t *c = (noctilio_codec_ctx_t *)calloc(1, sizeof(*c));
    if (!c) { fclose(fp); return NOCTILIO_ERR_NOMEM; }

    c->type = NOCTILIO_CODEC_WAV;
    c->fp = fp;

    uint16_t channels = 0, bits = 0;
    uint32_t sample_rate = 0, data_off = 0, data_size = 0;
    if (parse_wav_header(fp, &channels, &sample_rate, &bits, &data_off, &data_size) !=
        NOCTILIO_OK) {
        fclose(fp);
        free(c);
        return NOCTILIO_ERR_CODEC;
    }

    c->sample_rate = sample_rate;
    c->channels = (uint8_t)channels;
    c->bits_per_sample = bits;
    c->data_offset = data_off;
    c->data_size = data_size;
    c->bytes_per_frame = (uint32_t)channels * (uint32_t)(bits / 8u);
    c->total_frames = data_size / c->bytes_per_frame;
    c->position_frames = 0;
    c->is_decoder = true;
    if (fseek(fp, (long)data_off, SEEK_SET) != 0) {
        fclose(fp);
        free(c);
        return NOCTILIO_ERR_IO;
    }

    if (meta)
        fill_decode_meta(c, meta);

    *ctx = c;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_decode_open_source(noctilio_codec_instance_t *instance,
                                           noctilio_codec_read_fn read,
                                           void *user,
                                           noctilio_meta_t *meta) {
    if (!instance || !read)
        return NOCTILIO_ERR_PARAM;

    /* Every byte of the context lives in the caller's instance. No calloc,
     * no fopen, no path: the static assert above proves the fit. */
    memset(instance->bytes, 0, sizeof(instance->bytes));
    noctilio_codec_ctx_t *c = (noctilio_codec_ctx_t *)instance->bytes;
    c->source = true;
    c->read = read;
    c->user = user;

    uint16_t channels = 0u, bits = 0u;
    uint32_t sample_rate = 0u, data_size = 0u;
    noctilio_err_t err = parse_wav_header_source(c, &channels, &sample_rate,
                                                 &bits, &data_size);
    if (err) {
        memset(instance->bytes, 0, sizeof(instance->bytes));
        return err;
    }

    c->type = NOCTILIO_CODEC_WAV;
    c->sample_rate = sample_rate;
    c->channels = (uint8_t)channels;
    c->bits_per_sample = bits;
    c->data_offset = 0u; /* forward-only: no byte-addressed cursor */
    c->data_size = data_size;
    c->bytes_per_frame = (uint32_t)channels * (uint32_t)(bits / 8u);
    c->total_frames = data_size / c->bytes_per_frame;
    c->position_frames = 0u;
    c->is_decoder = true;

    if (meta)
        fill_decode_meta(c, meta);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_decode_get_format(const noctilio_codec_ctx_t *ctx,
                                          noctilio_meta_t *meta) {
    if (!ctx || !meta) return NOCTILIO_ERR_PARAM;
    /* An encoder shares this context type but has no parsed stream format;
     * never invent one for it. A closed/freed context is the caller's bug,
     * as with every other decode call. */
    if (!ctx->is_decoder || ctx->type != NOCTILIO_CODEC_WAV)
        return NOCTILIO_ERR_STATE;
    if (ctx->source ? !ctx->read : !ctx->fp)
        return NOCTILIO_ERR_STATE;

    fill_decode_meta(ctx, meta);
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_decode_read(noctilio_codec_ctx_t *ctx,
                                    noctilio_stereo_f32_t *out,
                                    uint32_t max_frames,
                                    uint32_t *decoded) {
    if (!ctx || !out || !decoded) return NOCTILIO_ERR_PARAM;

    *decoded = 0;

    /* S16 PCM WAV decode. Reads are capped at the data chunk end so a
     * trailing chunk (or file EOF) can never leak non-audio bytes into
     * the stream. Mono is upmixed (L = R = sample). Both transports end in
     * the same frame accounting and the same EOF/IO statuses below. */
    if (ctx->source ? !ctx->read : !ctx->fp) return NOCTILIO_ERR_CODEC;
    if (ctx->type != NOCTILIO_CODEC_WAV) return NOCTILIO_ERR_CODEC;

    uint32_t remaining =
        (ctx->position_frames < ctx->total_frames) ? ctx->total_frames - ctx->position_frames : 0u;
    uint32_t want = (max_frames < remaining) ? max_frames : remaining;

    uint32_t frames_read = 0u;
    noctilio_err_t transport_err = NOCTILIO_OK;

    if (ctx->source) {
        transport_err = source_read_frames(ctx, out, want, &frames_read);
    } else {
        noctilio_stereo_s16_t s16_buf[256];
        int16_t mono_buf[256];

        /* A short read is EOF, not silence and not a zero count: keep
         * reading until `want` is filled or the source actually runs dry.
         * Every frame obtained is written to `out` and counted. */
        while (frames_read < want) {
            uint32_t chunk = want - frames_read;
            if (chunk > 256) chunk = 256;

            if (ctx->channels == 1) {
                size_t n = fread(mono_buf, sizeof(int16_t), chunk, ctx->fp);
                if (n == 0) break; /* source ended (or errored — checked below) */
                for (size_t i = 0; i < n; i++) {
                    float s = (float)mono_buf[i] * (1.0f / 32768.0f);
                    out[frames_read + (uint32_t)i].left = s;
                    out[frames_read + (uint32_t)i].right = s;
                }
                frames_read += (uint32_t)n;
            } else {
                size_t n = fread(s16_buf, sizeof(noctilio_stereo_s16_t), chunk, ctx->fp);
                if (n == 0) break; /* source ended (or errored — checked below) */

                noctilio_s16_to_f32(out + frames_read, s16_buf, (uint32_t)n);
                frames_read += (uint32_t)n;
            }
        }
        /* A real I/O failure is never reported as EOF. */
        if (ferror(ctx->fp))
            transport_err = NOCTILIO_ERR_IO;
    }

    ctx->position_frames += frames_read;
    *decoded = frames_read;

    if (transport_err)
        return transport_err; /* IO: the partial count above stays valid */

    /* Filled the request -> clean OK. Short read, or already at the end of
     * the declared stream -> EOF with the frames we did decode (possibly 0). */
    if (frames_read < want || remaining == 0u)
        return NOCTILIO_ERR_EOF;

    return NOCTILIO_OK;
}

noctilio_err_t noctilio_decode_seek(noctilio_codec_ctx_t *ctx,
                                    uint32_t frame_pos) {
    if (!ctx) return NOCTILIO_ERR_STATE;
    /* A byte-source decoder has no byte-addressed cursor and no seek
     * callback: forward-only, named rather than silently ignored. */
    if (ctx->source)
        return NOCTILIO_ERR_NOT_IMPLEMENTED;
    if (!ctx->fp) return NOCTILIO_ERR_STATE;

    /* Seek from the DATA chunk start (I10): the old code sought from byte
     * 0 and misaligned every post-seek read by the header length. */
    uint64_t byte_pos = (uint64_t)ctx->data_offset + (uint64_t)frame_pos * ctx->bytes_per_frame;
    if (fseek(ctx->fp, (long)byte_pos, SEEK_SET) != 0) return NOCTILIO_ERR_IO;

    ctx->position_frames = frame_pos;
    return NOCTILIO_OK;
}

void noctilio_decode_close(noctilio_codec_ctx_t *ctx) {
    if (!ctx) return;
    if (ctx->source) {
        /* Source context lives in the caller's instance. End the decode in
         * place and zero it so a stale handle cannot be read again — but
         * NEVER free the caller's storage. */
        memset(ctx, 0, sizeof(*ctx));
        return;
    }
    if (ctx->fp) fclose(ctx->fp);
    if (ctx->codec_data) free(ctx->codec_data);
    free(ctx);
}

/* ── WAV header (16-bit PCM) ──────────────────────────────────────────── */

#pragma pack(push, 1)
typedef struct {
    /* RIFF header */
    char     riff_tag[4];       /* "RIFF" */
    uint32_t file_size;         /* file size - 8 */
    char     wave_tag[4];       /* "WAVE" */

    /* fmt sub-chunk */
    char     fmt_tag[4];        /* "fmt " */
    uint32_t fmt_size;          /* 16 for PCM */
    uint16_t audio_format;      /* 1 = PCM */
    uint16_t num_channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;

    /* data sub-chunk */
    char     data_tag[4];       /* "data" */
    uint32_t data_size;
} wav_header_t;
#pragma pack(pop)

static void write_wav_header(FILE *fp, uint32_t sample_rate, uint8_t channels,
                             uint32_t total_frames) {
    wav_header_t h;
    memset(&h, 0, sizeof(h));

    h.riff_tag[0] = 'R'; h.riff_tag[1] = 'I'; h.riff_tag[2] = 'F'; h.riff_tag[3] = 'F';
    h.wave_tag[0] = 'W'; h.wave_tag[1] = 'A'; h.wave_tag[2] = 'V'; h.wave_tag[3] = 'E';
    h.fmt_tag[0]  = 'f'; h.fmt_tag[1]  = 'm'; h.fmt_tag[2]  = 't'; h.fmt_tag[3]  = ' ';
    h.data_tag[0] = 'd'; h.data_tag[1] = 'a'; h.data_tag[2] = 't'; h.data_tag[3] = 'a';

    h.fmt_size = 16;
    h.audio_format = 1; /* PCM */
    h.num_channels = channels;
    h.sample_rate = sample_rate;
    h.bits_per_sample = 16;
    h.block_align = (uint16_t)(channels * 2); /* S16 = 2 bytes per channel */
    h.byte_rate = sample_rate * h.block_align;

    uint32_t data_bytes = total_frames * h.block_align;
    h.data_size = data_bytes;
    h.file_size = 36 + data_bytes;

    fwrite(&h, sizeof(h), 1, fp);
}

/* ── Encode ───────────────────────────────────────────────────────────── */

noctilio_err_t noctilio_encode_open(const char *path,
                                    noctilio_codec_type_t type,
                                    uint32_t sample_rate,
                                    noctilio_codec_ctx_t **ctx) {
    if (!path || !ctx) return NOCTILIO_ERR_PARAM;
    /* Opus encode has no encoder: refuse BEFORE creating the file, rather
     * than writing raw S16 PCM into a .opus path with no container and no
     * error (audit BLOCKER). Decode refuses the same type the same way. */
    if (type == NOCTILIO_CODEC_OPUS) return NOCTILIO_ERR_NOT_IMPLEMENTED;
    if (type != NOCTILIO_CODEC_WAV) return NOCTILIO_ERR_PARAM;

    FILE *fp = fopen(path, "wb");
    if (!fp) return NOCTILIO_ERR_IO;

    noctilio_codec_ctx_t *c = (noctilio_codec_ctx_t *)calloc(1, sizeof(*c));
    if (!c) { fclose(fp); return NOCTILIO_ERR_NOMEM; }

    c->type = type;
    c->sample_rate = sample_rate;
    c->channels = 2;
    c->fp = fp;

    /* Write placeholder header — will be updated on close */
    write_wav_header(fp, sample_rate, 2, 0);

    *ctx = c;
    return NOCTILIO_OK;
}

noctilio_err_t noctilio_encode_write(noctilio_codec_ctx_t *ctx,
                                     const noctilio_stereo_f32_t *buf,
                                     uint32_t frames) {
    if (!ctx || !buf) return NOCTILIO_ERR_PARAM;

    noctilio_stereo_s16_t s16_buf[256];
    uint32_t written = 0;

    while (written < frames) {
        uint32_t chunk = frames - written;
        if (chunk > 256) chunk = 256;

        noctilio_f32_to_s16(s16_buf, buf + written, chunk);
        fwrite(s16_buf, sizeof(noctilio_stereo_s16_t), chunk, ctx->fp);
        written += chunk;
    }

    ctx->frames_written += frames;
    return NOCTILIO_OK;
}

void noctilio_encode_close(noctilio_codec_ctx_t *ctx) {
    if (!ctx) return;

    if (ctx->type == NOCTILIO_CODEC_WAV && ctx->fp) {
        /* Rewind and update WAV header with final frame count */
        fseek(ctx->fp, 0, SEEK_SET);
        write_wav_header(ctx->fp, ctx->sample_rate, ctx->channels,
                         ctx->frames_written);
    }

    if (ctx->fp) fclose(ctx->fp);
    if (ctx->codec_data) free(ctx->codec_data);
    free(ctx);
}
