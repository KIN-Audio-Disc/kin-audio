/**
 * @file noctilio_codec.h
 * @brief Noctilio decode/encode API. Codec context definitions stay private
 * in the .c files; consumers only ever hold the opaque pointer.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 *
 * Include via the umbrella: #include "noctilio/noctilio.h"
 */

#ifndef NOCTILIO_CODEC_H
#define NOCTILIO_CODEC_H

#include "noctilio/noctilio_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════════════
 *  CODEC STUBS  (decode/encode — actual implementations filled in later)
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Opaque codec context. Heap-opened path decoders hold a pointer to one of
 * these; source-backed decoders live inside a caller-owned
 * `noctilio_codec_instance_t` instead.
 */
typedef struct noctilio_codec_ctx noctilio_codec_ctx_t;

/* ═══════════════════════════════════════════════════════════════════════
 *  CALLER-OWNED BYTE SOURCE  (no path, no stdio, no heap)
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Read up to @p capacity bytes of encoded stream into @p dst.
 *
 * @param user      Opaque pointer handed to noctilio_decode_open_source()
 * @param dst       Destination buffer, at least @p capacity bytes
 * @param capacity  Maximum number of bytes wanted this call
 * @return          Bytes actually written. A SHORT return is allowed and
 *                  means "that is all I have right now" — the decoder asks
 *                  again. 0 means end of stream. Returning more than
 *                  @p capacity is a contract violation, reported as
 *                  NOCTILIO_ERR_IO (never treated as more data).
 *
 * The callback may be called several times per noctilio_decode_read().
 * Its semantics are exactly those of noctilio_mp3_read_fn
 * (noctilio_mp3.h); this is the generic decoder's spelling of the same
 * contract. No `FILE *` is involved and none is exposed here.
 */
typedef uint32_t (*noctilio_codec_read_fn)(void *user, uint8_t *dst,
                                           uint32_t capacity);

/**
 * Size, in bytes, of the caller-owned instance for a source-backed decode.
 * Static storage: declare one at file scope (or in a static task context)
 * and pass its address to noctilio_decode_open_source(). Nothing is
 * allocated at open time, and the instance must stay alive until the
 * decoder is closed.
 */
#define NOCTILIO_CODEC_INSTANCE_BYTES 4096u

/**
 * Opaque decoder instance. The uint64_t member carries alignment; the byte
 * member carries the size. Treat the contents as private: a decoder in
 * flight must not be copied or byte-patched. The MP3 decoder has its own,
 * separate instance type (`noctilio_mp3_instance_t`) and is NOT opened
 * through this API.
 */
typedef union noctilio_codec_instance {
    uint64_t align_u64[(NOCTILIO_CODEC_INSTANCE_BYTES + 7u) / 8u];
    uint8_t  bytes[NOCTILIO_CODEC_INSTANCE_BYTES];
} noctilio_codec_instance_t;

/**
 * Open a WAV S16 decoder over a caller-supplied byte source.
 *
 * No path, no stdio and no heap: the decoder context — including its fixed
 * internal byte-staging buffer — is initialised in @p instance's own
 * storage. The CALLER owns that memory for the decoder's whole lifetime;
 * noctilio_decode_close() must NOT free it (it only ends the decode).
 *
 * WAV S16 PCM is the ONLY codec reachable here (1 or 2 channels, 16 bits,
 * PCM format tag 1). MP3 is deliberately NOT routed through this API: use
 * the separate `noctilio_mp3_*` path with its own instance and read
 * callback. An MP3 byte stream handed to this function is rejected as
 * NOCTILIO_ERR_CODEC, not guessed at.
 *
 * NOCTILIO_ERR_EOF and noctilio_decode_get_format() behave exactly as on
 * the path-based decoder: a short final read returns EOF with a still-valid
 * frame count, and the format query is inert. noctilio_decode_seek() is
 * NOT available on a source context — it returns NOT_IMPLEMENTED (the
 * source is forward-only; no seek callback is invented).
 *
 * @param instance  Caller-owned instance (never NULL)
 * @param read      Byte source (never NULL)
 * @param user      Passed back to @p read verbatim; may be NULL
 * @param meta      Output: stream format (may be NULL if not wanted)
 * @return          NOCTILIO_OK; NOCTILIO_ERR_PARAM for NULL instance/read;
 *                  NOCTILIO_ERR_IO if the callback overruns capacity;
 *                  NOCTILIO_ERR_CODEC for malformed/unsupported WAV.
 */
noctilio_err_t noctilio_decode_open_source(noctilio_codec_instance_t *instance,
                                           noctilio_codec_read_fn read, void *user,
                                           noctilio_meta_t *meta);

/**
 * Open a codec for decoding.
 * @param path      File path
 * @param type      Codec type (auto-detect if NONE)
 * @param ctx       Output: allocated codec context
 * @param meta      Output: stream metadata
 */
noctilio_err_t noctilio_decode_open(const char *path, noctilio_codec_type_t type,
                                    noctilio_codec_ctx_t **ctx, noctilio_meta_t *meta);

/**
 * Query the format of an already-open decoder (miniaudio's optional-but-
 * first-class `onGetDataFormat` as a small const query).
 *
 * On NOCTILIO_OK, @p meta holds the stream's sample_rate, channels,
 * bit_depth, frames and duration_ms (all other fields zeroed) — the same
 * values @p meta received from noctilio_decode_open. This is a pure query:
 * it must not move the decode cursor, allocate, or do I/O.
 *
 * @param ctx   Open decoder context (read-only)
 * @param meta  Output: stream format metadata
 * @return      NOCTILIO_OK with @p meta filled; NOCTILIO_ERR_PARAM for a
 *              NULL @p ctx or @p meta; NOCTILIO_ERR_STATE if @p ctx is not
 *              a valid open decoder (e.g. an encoder context).
 */
noctilio_err_t noctilio_decode_get_format(const noctilio_codec_ctx_t *ctx,
                                          noctilio_meta_t *meta);

/**
 * Decode the next chunk of interleaved stereo F32.
 * @param ctx       Codec context
 * @param out       Output buffer (caller-allocated)
 * @param max_frames  Capacity of out buffer in stereo frames
 * @param decoded   Output: actual frames decoded. ALWAYS written, and valid
 *                  even when the call returns NOCTILIO_ERR_EOF: a short
 *                  final read hands back every frame it decoded, so consume
 *                  this count BEFORE treating EOF as the end of stream.
 *                  *decoded == 0 with EOF is a clean end on a frame boundary.
 * @return          NOCTILIO_OK when the request was filled; NOCTILIO_ERR_EOF
 *                  when the stream ended first (partial count still valid);
 *                  NOCTILIO_ERR_IO for a genuine I/O error — never masked as
 *                  EOF; NOCTILIO_ERR_PARAM for a NULL argument;
 *                  NOCTILIO_ERR_CODEC if the stream is not an open WAV decode.
 */
noctilio_err_t noctilio_decode_read(noctilio_codec_ctx_t *ctx, noctilio_stereo_f32_t *out,
                                    uint32_t max_frames, uint32_t *decoded);

/**
 * Seek to a frame position.
 * A NULL context (no open stream) returns NOCTILIO_ERR_STATE. A source-
 * backed decoder is forward-only: NOCTILIO_ERR_NOT_IMPLEMENTED.
 */
noctilio_err_t noctilio_decode_seek(noctilio_codec_ctx_t *ctx, uint32_t frame_pos);

/**
 * Close a codec context. A heap-opened context is freed; a source-backed
 * context is ended IN PLACE and its caller-owned instance is NEVER freed.
 */
void noctilio_decode_close(noctilio_codec_ctx_t *ctx);

/**
 * Open an encoder.
 * @param path      Output file path
 * @param type      NOCTILIO_CODEC_WAV only. NOCTILIO_CODEC_OPUS is refused
 *                  with NOCTILIO_ERR_NOT_IMPLEMENTED (no Opus encoder
 *                  exists yet); nothing is created and @p ctx is untouched.
 * @param sample_rate  Sample rate
 * @param ctx       Output: allocated encoder context
 * @return NOCTILIO_OK; NOCTILIO_ERR_PARAM for NULL path/ctx or an unknown
 *         type; NOCTILIO_ERR_NOT_IMPLEMENTED for NOCTILIO_CODEC_OPUS;
 *         NOCTILIO_ERR_IO if the file cannot be created; NOCTILIO_ERR_NOMEM
 *         if the context cannot be allocated.
 */
noctilio_err_t noctilio_encode_open(const char *path, noctilio_codec_type_t type,
                                    uint32_t sample_rate, noctilio_codec_ctx_t **ctx);

/**
 * Encode and write interleaved stereo F32.
 */
noctilio_err_t noctilio_encode_write(noctilio_codec_ctx_t *ctx, const noctilio_stereo_f32_t *buf,
                                     uint32_t frames);

/**
 * Close encoder (flushes and finalizes file).
 */
void noctilio_encode_close(noctilio_codec_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_CODEC_H */
