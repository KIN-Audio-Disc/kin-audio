/**
 * @file mp3_kincapi.c
 * @brief Thin noctilio MP3 shim over the kin-lib C ABI (lib-mp3).
 *
 * This is the consumer seam from ADR 0004 ("Audio runs through noctilio"):
 * the DSP/engine stays here, the commodity codec moves to kin-lib. This file
 * contains NO codec logic — it maps the existing `noctilio_mp3_*` API onto
 * `lib_mp3_*` from `libkincapi.a`, one call per call, so a consumer that
 * already speaks noctilio does not change when the decoder behind it moves.
 *
 * The vendored minimp3 implementation (`src/codec/mp3_embedded.c`) is the
 * FALLBACK and remains the default build. This translation unit is outside
 * `src/` on purpose: it is an alternative implementation of the same public
 * symbols, not a second object in libnoctilio.a. It is compiled only by the
 * opt-in `kincapi-shim` lane, where it is linked INSTEAD of the embedded
 * object. The link-all source-set gate and the wasm source-drift gate keep
 * scanning `src/`; neither sees a duplicate decoder here.
 *
 * ABI facts asserted below (kin-lib `crates/lib-mp3/include/lib_mp3.h`,
 * LIB_MP3_ABI_VERSION 1; noctilio `include/noctilio/noctilio_mp3.h`):
 *   - instance: 16,384 bytes, 8-byte aligned, opaque caller-owned blob;
 *   - info:     16 bytes, same field order and offsets;
 *   - stereo:   2 x int16, 4 bytes;
 *   - read fn:  uint32_t (*)(void *, uint8_t *, uint32_t) — same signature;
 *   - statuses: 0..5 mean the same thing on both sides. lib-mp3 adds a
 *               sixth refusal (_ERR_BUFFER_TOO_SMALL = 6) that its streaming
 *               read never returns; the shim fails closed on it.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio_mp3.h"

#include "lib_mp3.h"

#include <stddef.h>

/* ── Compile-time ABI equivalence ────────────────────────────────────── */

_Static_assert(NOCTILIO_MP3_INSTANCE_BYTES == LIB_MP3_INSTANCE_BYTES,
               "the noctilio and lib-mp3 instance sizes must agree");
_Static_assert(sizeof(noctilio_mp3_instance_t) == sizeof(lib_mp3_instance_t),
               "instance blob layouts diverged");
_Static_assert(_Alignof(noctilio_mp3_instance_t) == _Alignof(lib_mp3_instance_t),
               "instance alignments diverged");
_Static_assert(sizeof(noctilio_mp3_info_t) == sizeof(lib_mp3_info_t),
               "stream info layouts diverged");
_Static_assert(offsetof(noctilio_mp3_info_t, sample_rate) ==
                   offsetof(lib_mp3_info_t, sample_rate) &&
               offsetof(noctilio_mp3_info_t, frame_samples) ==
                   offsetof(lib_mp3_info_t, frame_samples) &&
               offsetof(noctilio_mp3_info_t, channels) ==
                   offsetof(lib_mp3_info_t, channels),
               "stream info field offsets diverged");
_Static_assert(sizeof(noctilio_stereo_s16_t) == sizeof(lib_mp3_stereo_s16_t),
               "stereo frame layouts diverged");
_Static_assert(sizeof(noctilio_mp3_read_fn) == sizeof(lib_mp3_read_fn),
               "read callback signatures diverged");

_Static_assert((int)NOCTILIO_MP3_OK == (int)LIB_MP3_OK &&
               (int)NOCTILIO_MP3_ERR_PARAM == (int)LIB_MP3_ERR_PARAM &&
               (int)NOCTILIO_MP3_ERR_INSTANCE == (int)LIB_MP3_ERR_INSTANCE &&
               (int)NOCTILIO_MP3_ERR_IO == (int)LIB_MP3_ERR_IO &&
               (int)NOCTILIO_MP3_ERR_STREAM == (int)LIB_MP3_ERR_STREAM &&
               (int)NOCTILIO_MP3_ERR_TRUNCATED == (int)LIB_MP3_ERR_TRUNCATED,
               "status meanings diverged; the shim would silently change "
               "what a consumer sees");

/* ── Status translation (no duplicated codec state or decoding) ──────── */

static noctilio_mp3_status_t shim_status(lib_mp3_status_t st) {
    switch (st) {
    case LIB_MP3_OK:             return NOCTILIO_MP3_OK;
    case LIB_MP3_ERR_PARAM:      return NOCTILIO_MP3_ERR_PARAM;
    case LIB_MP3_ERR_INSTANCE:   return NOCTILIO_MP3_ERR_INSTANCE;
    case LIB_MP3_ERR_IO:         return NOCTILIO_MP3_ERR_IO;
    case LIB_MP3_ERR_STREAM:     return NOCTILIO_MP3_ERR_STREAM;
    case LIB_MP3_ERR_TRUNCATED:  return NOCTILIO_MP3_ERR_TRUNCATED;
    case LIB_MP3_ERR_BUFFER_TOO_SMALL:
        /* The streaming API sizes output in frames and never returns this;
         * only the one-shot Rust Decoder::decode_frame does. Fail closed if
         * that ever changes instead of inventing a success. */
        return NOCTILIO_MP3_ERR_STREAM;
    default:
        return NOCTILIO_MP3_ERR_STREAM;
    }
}

/* ── The four public calls: one delegation each ──────────────────────── */

noctilio_mp3_status_t noctilio_mp3_open(noctilio_mp3_instance_t *inst,
                                        noctilio_mp3_read_fn read, void *user,
                                        noctilio_mp3_info_t *info) {
    return shim_status(lib_mp3_open((lib_mp3_instance_t *)inst,
                                    (lib_mp3_read_fn)read, user,
                                    (lib_mp3_info_t *)info));
}

noctilio_mp3_status_t noctilio_mp3_read(noctilio_mp3_instance_t *inst,
                                        noctilio_stereo_s16_t *out,
                                        uint32_t max_frames, uint32_t *decoded) {
    return shim_status(lib_mp3_read((lib_mp3_instance_t *)inst,
                                    (lib_mp3_stereo_s16_t *)out,
                                    max_frames, decoded));
}

noctilio_mp3_status_t noctilio_mp3_get_info(const noctilio_mp3_instance_t *inst,
                                            noctilio_mp3_info_t *info) {
    return shim_status(lib_mp3_get_info((const lib_mp3_instance_t *)inst,
                                        (lib_mp3_info_t *)info));
}

void noctilio_mp3_close(noctilio_mp3_instance_t *inst) {
    lib_mp3_close((lib_mp3_instance_t *)inst);
}
