/**
 * @file noctilio_mp3.h
 * @brief Embedded MP3 decoder — caller-supplied instance, caller-supplied
 * byte source, interleaved S16 stereo out.
 *
 * This is the DEVICE path. It has no file, no path, no `FILE *`, no stdio
 * and no heap allocation:
 *
 *   - the decoder instance is a static-sized struct the CALLER declares
 *     (`noctilio_mp3_instance_t`, 16 KiB, see below) — nothing is malloc'd,
 *     by this API or by the decoder behind it;
 *   - compressed bytes arrive through a caller-supplied read callback, so
 *     the source can be a flash region, an SD card driver, a UART, a
 *     network buffer or a file the caller owns — noctilio never knows;
 *   - PCM leaves as interleaved S16 stereo frames, which is what an I2S
 *     DMA ring wants, with the stream's sample rate and channel count
 *     reported so the caller can program the clock divider.
 *
 * All frame accounting in the wrapper is integer (`uint32_t`); the float
 * arithmetic is inside the decoder and stays there.
 *
 * The MP3 implementation is vendored (minimp3, CC0) and PRIVATE: its types
 * do not appear here. The instance below is an opaque, aligned byte blob
 * sized by `NOCTILIO_MP3_INSTANCE_BYTES`; nothing in this header names or
 * exposes a vendor type.
 *
 * Provenance and cost: `third_party/README.md`.
 * Usage, statuses and the golden fixture: `docs/MP3_EMBEDDED.md`.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 *
 * Include via the umbrella: #include "noctilio/noctilio.h"
 */

#ifndef NOCTILIO_MP3_H
#define NOCTILIO_MP3_H

#include "noctilio/noctilio_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════════════
 *  CALLER-SUPPLIED DECODER INSTANCE
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Size of the decoder instance, in bytes. Static storage: declare one of
 * these at file scope (or in a static task context) and hand its address to
 * noctilio_mp3_open(). Nothing is allocated at open time.
 *
 * Composition (measured; the struct total is asserted to fit below):
 *   minimp3 decoder state            6,668 B  (mp3dec_t, 32-bit and 64-bit ABIs)
 *   frame header info                   24 B  (mp3dec_frame_info_t)
 *   compressed-byte staging buffer   4,096 B  (> the 2,309 B largest MPEG frame)
 *   decoded PCM scratch              4,608 B  (1,152 stereo frames)
 *   wrapper bookkeeping                 60 B
 *   ---------------------------------------------------------------
 *   struct total                    15,456 B
 *   NOCTILIO_MP3_INSTANCE_BYTES     16,384 B  (928 B spare)
 *
 * Stack, not instance: one call to noctilio_mp3_read() descends into the
 * decoder, which uses a ~17.7 KiB scratch frame. See
 * docs/MP3_EMBEDDED.md, "Cost".
 */
#define NOCTILIO_MP3_INSTANCE_BYTES 16384u

/**
 * Opaque decoder instance. Alignment comes from the uint64_t member; the
 * byte member carries the size. Treat the contents as private: a decoder in
 * flight must not be copied or byte-patched.
 */
typedef union noctilio_mp3_instance {
    uint64_t align_u64[(NOCTILIO_MP3_INSTANCE_BYTES + 7u) / 8u];
    uint8_t  bytes[NOCTILIO_MP3_INSTANCE_BYTES];
} noctilio_mp3_instance_t;

/* ═══════════════════════════════════════════════════════════════════════
 *  BYTE SOURCE
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Read up to @p capacity compressed bytes into @p dst.
 *
 * @param user      Opaque pointer handed to noctilio_mp3_open()
 * @param dst       Destination buffer, at least @p capacity bytes
 * @param capacity  Maximum bytes the decoder wants this call
 * @return          Bytes actually written. A SHORT return is allowed and
 *                  means "that is all I have right now" — the decoder will
 *                  ask again. 0 means end of stream. Returning more than
 *                  @p capacity is a contract violation and is reported as
 *                  NOCTILIO_MP3_ERR_IO.
 *
 * The callback may be called several times per noctilio_mp3_read().
 */
typedef uint32_t (*noctilio_mp3_read_fn)(void *user, uint8_t *dst, uint32_t capacity);

/* ═══════════════════════════════════════════════════════════════════════
 *  STATUS AND STREAM INFO
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Decoder status. Every failure is named; the decoder never substitutes
 * silence or garbage for a stream it cannot decode.
 */
typedef enum {
    /** Frame(s) produced (or, with *decoded == 0, clean end of stream). */
    NOCTILIO_MP3_OK = 0,
    /** NULL instance / output / callback / out-parameter, or max_frames == 0. */
    NOCTILIO_MP3_ERR_PARAM,
    /** Instance was not opened (or was closed) before use. */
    NOCTILIO_MP3_ERR_INSTANCE,
    /** The read callback returned more bytes than it was asked for. */
    NOCTILIO_MP3_ERR_IO,
    /** No MPEG audio frame could be found in the stream at all. */
    NOCTILIO_MP3_ERR_STREAM,
    /** The stream ended in the middle of a frame. */
    NOCTILIO_MP3_ERR_TRUNCATED,
} noctilio_mp3_status_t;

/**
 * Stream format, filled by noctilio_mp3_open() from the first decoded frame
 * header and refreshed (frames only) by noctilio_mp3_get_info().
 */
typedef struct {
    uint32_t sample_rate;   /**< Hz — program the I2S divider from this */
    uint32_t bitrate_kbps;  /**< nominal bitrate of the first frame */
    uint32_t frames;        /**< stereo frames handed out so far */
    uint16_t frame_samples; /**< PCM frames per MPEG frame per channel (576/1152) */
    uint8_t  channels;      /**< source channels: 1 (upmixed to stereo) or 2 */
    uint8_t  layer;         /**< MPEG audio layer, 1..3 */
} noctilio_mp3_info_t;

/* ═══════════════════════════════════════════════════════════════════════
 *  API
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * Prepare @p inst to decode from @p read and consume the first frame.
 *
 * The first frame is decoded here so that @p info (sample rate, channels,
 * layer, bitrate) is known before the caller commits to a clock rate. That
 * frame is held and returned by the first noctilio_mp3_read() call.
 *
 * @param inst  Caller-owned instance (never NULL)
 * @param read  Byte source (never NULL)
 * @param user  Passed back to @p read verbatim; may be NULL
 * @param info  Output: stream format (may be NULL if not wanted)
 * @return      NOCTILIO_MP3_OK, or ERR_PARAM / ERR_STREAM / ERR_TRUNCATED /
 *              ERR_IO if the first frame could not be obtained.
 */
noctilio_mp3_status_t noctilio_mp3_open(noctilio_mp3_instance_t *inst,
                                        noctilio_mp3_read_fn read, void *user,
                                        noctilio_mp3_info_t *info);

/**
 * Decode up to @p max_frames interleaved S16 stereo frames into @p out.
 *
 * Mono streams are upmixed (L = R = sample) so the output is always
 * stereo; the source channel count is reported in noctilio_mp3_info_t.
 *
 * @param inst        Open instance
 * @param out         Caller buffer, @p max_frames stereo frames
 * @param max_frames  Capacity in stereo frames (must be > 0)
 * @param decoded     Output: frames written (0 == clean end of stream)
 * @return            NOCTILIO_MP3_OK          decoded frames written
 *                    NOCTILIO_MP3_OK          *decoded == 0, stream ended on
 *                                             a frame boundary
 *                    NOCTILIO_MP3_ERR_TRUNCATED stream ended mid-frame; frames
 *                                             already decoded are still valid
 *                                             and are counted in *decoded
 *                    NOCTILIO_MP3_ERR_STREAM  no frame was ever decodable
 *                    NOCTILIO_MP3_ERR_IO      callback overran its capacity
 *                    NOCTILIO_MP3_ERR_PARAM / _ERR_INSTANCE
 *
 * A truncated or corrupt stream STOPS here. It is never padded with silence
 * and never continued with resynchronised garbage: the status says which.
 */
noctilio_mp3_status_t noctilio_mp3_read(noctilio_mp3_instance_t *inst,
                                        noctilio_stereo_s16_t *out,
                                        uint32_t max_frames, uint32_t *decoded);

/**
 * Refresh @p info from the instance (frames decoded so far included).
 * Returns NOCTILIO_MP3_ERR_INSTANCE if @p inst was never opened.
 */
noctilio_mp3_status_t noctilio_mp3_get_info(const noctilio_mp3_instance_t *inst,
                                            noctilio_mp3_info_t *info);

/**
 * Release the instance. Nothing is freed — nothing was allocated — but the
 * instance is zeroed so a stale decoder cannot be read from by mistake.
 * Safe on NULL. Does not touch the caller's read callback or its `user`.
 */
void noctilio_mp3_close(noctilio_mp3_instance_t *inst);

#ifdef __cplusplus
}
#endif

#endif /* NOCTILIO_MP3_H */
