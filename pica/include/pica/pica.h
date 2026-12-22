/* pica.h — music-catalog format v2 (project pica 2.1.0): fixed core +
 * skippable ID3-style frames.
 *
 * Frozen wire: pica/docs/CATALOG.md. This header is the reader contract.
 * Project version 2.1.0 is the minor AUDIO2 amendment; the header's wire
 * version stays 2 so old v2 readers still open new images and skip 0x000B.
 *
 * The reader is integer-only, allocation-free and clock-free: every output is
 * written into a caller-owned struct or a caller-supplied buffer. It touches
 * storage only through the caller-supplied block-device vtable `pica_io_t`,
 * which has the V1 `kin_flash_io_t` shape (read/write/erase/capacity/
 * erase_size); the reader calls `read` and `capacity` and nothing else, so it
 * is host-testable against a RAM fake.
 *
 * All multi-byte fields in the image are little-endian and are read byte by
 * byte, never by casting a struct at the image.
 */
#ifndef PICA_PICA_H
#define PICA_PICA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- wire constants (authority: docs/CATALOG.md §2, §6, §7) ---- */

#define PICA_MAGIC0 ((uint8_t)'P')
#define PICA_MAGIC1 ((uint8_t)'I')
#define PICA_MAGIC2 ((uint8_t)'C')
#define PICA_MAGIC3 ((uint8_t)'A')

#define PICA_VERSION ((uint16_t)2)
#define PICA_HEADER_SIZE ((uint16_t)48)
#define PICA_CORE_SIZE ((uint16_t)36)

/* Frame ids (authority: CATALOG.md §7.2). */
#define PICA_FRAME_ARTIST   ((uint16_t)0x0001)
#define PICA_FRAME_CREDIT   ((uint16_t)0x0002)
#define PICA_FRAME_LABEL    ((uint16_t)0x0003)
#define PICA_FRAME_RELEASED ((uint16_t)0x0004)
#define PICA_FRAME_ISRC     ((uint16_t)0x0005)
#define PICA_FRAME_ISWC     ((uint16_t)0x0006)
#define PICA_FRAME_TAGS     ((uint16_t)0x0007)
#define PICA_FRAME_USER     ((uint16_t)0x0008)
/* 0x0009 was THUMB until the art amendment (CATALOG.md §7.2, §10); it is
 * unregistered now, so it is skipped by its size like any unknown id.
 * The id stays BURNED: reusing it would make a pre-retirement reader read an
 * AUDIO payload as a thumbnail. AUDIO takes the next free id instead. */
#define PICA_FRAME_AUDIO    ((uint16_t)0x000A)
/* AUDIO2 (CATALOG.md §7.7, §11.1) — additive decoder parameters: u16 codec,
 * u8 channels, u8 bits_per_sample, u32 sample_rate, u32 asset; 12-byte
 * payload, 16 bytes on the wire. Prefer it over AUDIO when both are present. */
#define PICA_FRAME_AUDIO2   ((uint16_t)0x000B)

/* Ids 0x8000..0xFFFF are user-defined (CATALOG.md §7.1). */
#define PICA_FRAME_USER_MIN ((uint16_t)0x8000)

/* Credit roles (authority: CATALOG.md §4; C4's narrow set). */
#define PICA_ROLE_PRODUCER ((uint8_t)0)
#define PICA_ROLE_WRITER   ((uint8_t)1)

/* ISRC is 12 ASCII bytes, ISWC is 11 (CATALOG.md §7.2). */
#define PICA_ISRC_LEN ((uint32_t)12)
#define PICA_ISWC_LEN ((uint32_t)11)

/* ---- release art (authority: CATALOG.md §7.5, and §13) ----
 *
 * Art is addressed per RELEASE, once, not copied onto every record: a
 * release carries two artefacts, and a catalog of 16 releases with 165
 * records stores 16 copies of each, not 165. */
#define PICA_ART_MEDALLION ((uint8_t)0) /* 176x176, the detail face */
#define PICA_ART_TILE      ((uint8_t)1) /* 52x52, the grid tile */
#define PICA_ART_KIND_COUNT ((uint8_t)2)

#define PICA_ART_FMT_RGB444 ((uint16_t)1) /* u16 LE (r<<8)|(g<<4)|b */

#define PICA_ART_MEDALLION_PX ((uint16_t)176)
#define PICA_ART_TILE_PX      ((uint16_t)52)

/* Table geometry (§7.5): count u32, then per release one 36-byte entry
 * (release_id u32 + two 16-byte descriptors). */
#define PICA_ART_DESC_SIZE  ((uint32_t)16)
#define PICA_ART_ENTRY_SIZE ((uint32_t)36)

/* ---- audio (authority: CATALOG.md §7.6-§7.7, §11, §11.1, §14) ----
 *
 * The core carries an audio asset id and nothing else (§6), so a record alone
 * cannot tell a decoder how to interpret those bytes. AUDIO (0x000A) carries
 * codec, channel count and sample rate; AUDIO2 (0x000B) adds bits_per_sample
 * and the full codec enum, and is preferred when present.
 *
 * AUDIO (0x000A) is FROZEN at two codec values: `0` = NONE (this record
 * states no audio metadata) and `1` = MP3. AUDIO2 uses the full codec enum
 * 1..7: MP3, WAV PCM, FLAC, AAC, Opus, Vorbis, ALAC (4..7 are reserved wire
 * values until their crates land; a reader still validates their shape).
 *
 * Sample rate is a bare Hz count, NEVER kHz: 44100 means 44100. It is a u32
 * rather than a u24 for two reasons — every field after a u24 would sit at an
 * odd offset for a saving of 1 byte per record (213 B over the shipped
 * catalog), and u32 is the width V1's `kin_slot_t.sample_rate` and the
 * engine's `NOCTILIO_MAX_SAMPLE_RATE` (192000) already use. */
#define PICA_AUDIO_CODEC_NONE   ((uint8_t)0) /* AUDIO only: no audio metadata */
#define PICA_AUDIO_CODEC_MP3    ((uint8_t)1) /* MPEG-1/2 Layer III */
#define PICA_AUDIO_CODEC_WAV    ((uint8_t)2) /* WAV PCM */
#define PICA_AUDIO_CODEC_FLAC   ((uint8_t)3) /* FLAC */
#define PICA_AUDIO_CODEC_AAC    ((uint8_t)4) /* AAC (reserved wire value) */
#define PICA_AUDIO_CODEC_OPUS   ((uint8_t)5) /* Opus (reserved wire value) */
#define PICA_AUDIO_CODEC_VORBIS ((uint8_t)6) /* Vorbis */
#define PICA_AUDIO_CODEC_ALAC   ((uint8_t)7) /* ALAC */
#define PICA_AUDIO_CODEC_COUNT  ((uint8_t)8) /* one past the last codec value */

#define PICA_AUDIO_CHANNELS_UNKNOWN ((uint8_t)0) /* only with codec NONE */
#define PICA_AUDIO_CHANNELS_MONO    ((uint8_t)1)
#define PICA_AUDIO_CHANNELS_STEREO  ((uint8_t)2)
#define PICA_AUDIO_CHANNELS_MAX     ((uint8_t)2)

/* Payload (§7.6): codec u8, channels u8, sample_rate u32, asset u32. */
#define PICA_AUDIO_PAYLOAD_SIZE ((uint16_t)10)
#define PICA_AUDIO_FRAME_SIZE   ((uint16_t)14) /* 4-byte frame header + above */

/* Payload (§7.7): codec u16, channels u8, bits_per_sample u8, sample_rate
 * u32, asset u32. */
#define PICA_AUDIO2_PAYLOAD_SIZE ((uint16_t)12)
#define PICA_AUDIO2_FRAME_SIZE   ((uint16_t)16) /* 4-byte frame header + above */

/* Bits-per-sample legal for each codec (§7.7). MP3 decodes to 16-bit output;
 * WAV PCM 8/16/24/32; FLAC 8/16/24; Vorbis is the lib-vorbis i16 profile and
 * ALAC 16/24/32; AAC/Opus are reserved values pending their crates. */
#define PICA_AUDIO2_BITS_MP3  ((uint8_t)16)

/* The fixture-set encoder's rate, kept here so the packer and the docs name
 * one number (tools/picapack/picapack.py AUDIO_DEFAULT_SAMPLE_RATE). */
#define PICA_AUDIO_DEFAULT_SAMPLE_RATE ((uint32_t)44100)

/* ---- status codes ---- */

#define PICA_OK          (0)
#define PICA_ERR_IO      (-1)
#define PICA_ERR_MAGIC   (-2)
#define PICA_ERR_VERSION (-3)
#define PICA_ERR_CRC     (-4)
#define PICA_ERR_BOUNDS  (-5)
#define PICA_ERR_ARG     (-6)
#define PICA_ERR_SMALL   (-7)
#define PICA_ERR_MISSING (-8)

/* ---- block-device vtable (the V1 kin_flash_io_t shape) ----
 *
 * read(ctx, addr, out, len): copy `len` bytes at absolute address `addr`
 *   into `out`; return 0 on success, nonzero on failure.
 * write/erase: present so the shape matches V1; the reader never calls them.
 * capacity(ctx): total bytes addressable through this device.
 * erase_size(ctx): erase granularity in bytes.
 */
typedef struct pica_io {
  int (*read)(void *ctx, uint32_t addr, uint8_t *out, uint32_t len);
  int (*write)(void *ctx, uint32_t addr, const uint8_t *in, uint32_t len);
  int (*erase)(void *ctx, uint32_t addr, uint32_t len);
  uint32_t (*capacity)(void *ctx);
  uint32_t (*erase_size)(void *ctx);
  void *ctx;
} pica_io_t;

/* ---- catalog (an opened image; caller-owned, no heap behind it) ---- */

typedef struct pica_cat {
  pica_io_t io;
  uint32_t base; /* image start on the device */
  uint16_t vocab_count;
  uint16_t role_count;
  uint32_t string_count;
  uint32_t record_count;
  uint32_t vocab_off;
  uint32_t roles_off;
  uint32_t strings_off;
  uint32_t records_off;
  uint32_t total_size;
  uint32_t art_off;   /* release art table; 0 when the image carries none */
  uint32_t art_count; /* releases with art (0 = none) */
} pica_cat_t;

/* Open and validate the image at `base`: magic, version, header size,
 * section offsets inside the image and inside the device, header CRC.
 * Returns PICA_OK or a PICA_ERR_* code. */
int pica_open(const pica_io_t *io, uint32_t base, pica_cat_t *cat);

/* Section sizes in bytes (for the budget report). */
uint32_t pica_vocab_bytes(const pica_cat_t *cat);
uint32_t pica_roles_bytes(const pica_cat_t *cat);
uint32_t pica_strings_bytes(const pica_cat_t *cat);
uint32_t pica_art_bytes(const pica_cat_t *cat);
uint32_t pica_records_bytes(const pica_cat_t *cat);

/* Mask length in bytes of a TAGS frame for this catalog. */
uint32_t pica_tags_len(const pica_cat_t *cat);

/* CRC32 used by the header (IEEE, init/xor 0xFFFFFFFF). */
uint32_t pica_crc32(const uint8_t *data, uint32_t len);

/* ---- fixed core (authority: CATALOG.md §6) ---- */

typedef struct pica_rec {
  uint32_t id;
  uint32_t title_sid;
  uint32_t line_sid;
  uint16_t track_no;
  uint32_t duration_s;
  uint32_t album_id;
  uint32_t artist_id;
  uint32_t art_asset;
  uint32_t audio_asset;
  uint16_t frame_count;
  uint32_t frames_off; /* absolute offset of this record's first frame */
} pica_rec_t;

/* Locate record `index` (0-based, in pack order) by walking from
 * records_off. Records are variable-length, so this is O(index). */
int pica_record_at(const pica_cat_t *cat, uint32_t index, pica_rec_t *rec);

/* Absolute offset just past this record (core + frames). */
uint32_t pica_record_end(const pica_rec_t *rec, const pica_cat_t *cat);

/* ---- frames (authority: CATALOG.md §7) ---- */

typedef struct pica_frame {
  uint16_t id;
  uint16_t size;
  uint32_t payload_off; /* absolute offset of the payload */
} pica_frame_t;

/* The `frame_index`-th frame of `rec` (0-based). Unknown ids are returned
 * like any other frame: skipping by `size` is the caller's forward-
 * compatibility rule, and `pica_frame_is_known` names what we know. */
int pica_frame_at(const pica_cat_t *cat, const pica_rec_t *rec,
                  uint16_t frame_index, pica_frame_t *frame);

/* 1 if `id` is a registered frame (§7.2) or user-defined (>= 0x8000). */
int pica_frame_is_known(uint16_t id);

/* Copy `len` bytes of `frame`'s payload at payload offset `at` into `out`.
 * Bounded by the frame size and the image size. */
int pica_frame_bytes(const pica_cat_t *cat, const pica_frame_t *frame,
                     uint32_t at, uint8_t *out, uint32_t len);

/* ---- typed frame accessors ----
 *
 * Repeatable frames are addressed by occurrence (0-based, in pack order, so
 * ARTIST billing order is preserved). Singletons return PICA_ERR_MISSING
 * when absent. Buffers are caller-supplied; PICA_ERR_SMALL means `cap` was
 * too small (no partial write except the length query path with cap == 0,
 * which reports the needed length in `*out_len`). */

/* Number of ARTIST frames on this record. */
int pica_artist_count(const pica_cat_t *cat, const pica_rec_t *rec,
                      uint16_t *n);

/* The `occ`-th ARTIST frame's string id. */
int pica_artist_at(const pica_cat_t *cat, const pica_rec_t *rec,
                   uint16_t occ, uint32_t *sid);

/* The `occ`-th CREDIT frame's role and string id. */
int pica_credit_at(const pica_cat_t *cat, const pica_rec_t *rec,
                   uint16_t occ, uint8_t *role, uint32_t *sid);

/* LABEL string id. */
int pica_label(const pica_cat_t *cat, const pica_rec_t *rec, uint32_t *sid);

/* RELEASED packed date. */
int pica_released(const pica_cat_t *cat, const pica_rec_t *rec,
                  uint16_t *y, uint8_t *m, uint8_t *d);

/* ISRC / ISWC ASCII bytes (exactly PICA_ISRC_LEN / PICA_ISWC_LEN). */
int pica_isrc(const pica_cat_t *cat, const pica_rec_t *rec, uint8_t *out12);
int pica_iswc(const pica_cat_t *cat, const pica_rec_t *rec, uint8_t *out11);

/* 1 if vocabulary bit `v` is set on this record, 0 if not. A record without
 * a TAGS frame reads as all-zero. */
int pica_tag_bit(const pica_cat_t *cat, const pica_rec_t *rec, uint16_t v,
                 int *set);

/* The `occ`-th USER frame: folded name in `name` (cap `name_cap`, length in
 * `name_len`) and value bytes in `value` (cap `value_cap`, length in
 * `value_len`). Either buffer may be queried with cap 0 to get its length. */
int pica_user_at(const pica_cat_t *cat, const pica_rec_t *rec, uint16_t occ,
                 uint8_t *name, uint32_t name_cap, uint32_t *name_len,
                 uint8_t *value, uint32_t value_cap, uint32_t *value_len);

/* ---- release art (CATALOG.md §7.5, §13) ----
 *
 * One entry per RELEASE, two artefacts: PICA_ART_MEDALLION (176x176) and
 * PICA_ART_TILE (52x52). Each is stored RGB444, `(r << 8) | (g << 4) | b`
 * as u16 LE, undithered: the reader copies bytes out and never decodes a
 * cover asset and never dithers (dithering is the blit's job, leafos
 * CATALOG.md §3.6). Neither size is derived from the other — each is
 * box-downscaled from the cover master on its own (CATALOG.md §13.4).
 *
 * The contract is the same discipline as every other accessor:
 *
 *   PICA_OK          `2 * w * h` bytes copied into `out`; `*out_w`,
 *                    `*out_h` and `*out_fmt` hold the stored geometry.
 *   PICA_ERR_SMALL   `cap < 2 * w * h`. Geometry is still written, so a
 *                    caller can size the buffer and retry. No byte written.
 *   PICA_OK (query)  `out == NULL && cap == 0` is the size query: geometry
 *                    written, not one pixel byte.
 *   PICA_ERR_MISSING no art for this release (or no art section at all):
 *                    `*out_w = *out_h = 0`, `*out_fmt = 0`, no byte written.
 *   PICA_ERR_CRC     the descriptor disagrees with itself — `size` is not
 *                    exactly `2 * w * h`, or `w`/`h` is zero, or `fmt` is
 *                    not PICA_ART_FMT_RGB444, or `rsv` is not 0. Refusing
 *                    is the point: the reader never reads past `size`.
 *   PICA_ERR_BOUNDS  the payload runs outside the art section.
 *   PICA_ERR_ARG     NULL catalogue, NULL geometry out, `kind` out of
 *                    range, or `out == NULL` with `cap != 0`.
 *
 * Every refusal other than the retry path zeroes the geometry it was given
 * AND writes NOT ONE BYTE to `out`. The single case that cannot is a NULL
 * geometry out-pointer (`out_w` / `out_h` / `out_fmt`), where there is
 * nothing to zero; that is still PICA_ERR_ARG. */
int pica_release_art_at(const pica_cat_t *cat, uint32_t release_id,
                        uint8_t kind, uint8_t *out, uint32_t cap,
                        uint16_t *out_w, uint16_t *out_h,
                        uint16_t *out_fmt);

/* ---- audio accessor (CATALOG.md §7.6-§7.7, §11.1, §14) ----
 *
 * AUDIO2 preferred, AUDIO fallback. A record may carry both, in which case
 * they must agree on codec 1/MP3 and the shared fields (channels, rate,
 * asset); disagreement is PICA_ERR_CRC. The contract is the same discipline
 * as the art accessor and every other typed getter:
 *
 *   PICA_OK          `*out` holds codec, channels, bits_per_sample,
 *                    sample_rate (bare Hz) and the audio asset id.
 *   PICA_ERR_MISSING neither AUDIO2 nor AUDIO on this record. NOT ONE BYTE
 *                    is written: the record's audio state is then codec NONE
 *                    (PICA_AUDIO_CODEC_NONE == 0), which is exactly what a
 *                    zero-initialised `pica_audio_t` already says. The
 *                    reader never defaults a missing frame to MP3, and a
 *                    record without audio metadata is a REFUSAL for
 *                    playback rather than a guess (CATALOG.md §14.4).
 *   PICA_ERR_CRC     a frame disagrees with itself or with its record:
 *                    wrong size; codec outside the frame's enum; channels
 *                    outside 1..2 (AUDIO NONE: 0); bits_per_sample not legal
 *                    for the codec; sample_rate 0; AUDIO2 asset 0; asset
 *                    differing from the core's `audio_asset`; AUDIO with
 *                    codec NONE carrying a non-zero rate or channel count;
 *                    repeated AUDIO or repeated AUDIO2; or both frames
 *                    present without agreeing on codec 1/MP3 and the shared
 *                    fields (channels, rate, asset).
 *   PICA_ERR_BOUNDS  the payload runs outside the image.
 *   PICA_ERR_ARG     NULL catalogue, NULL record, or NULL `out`.
 *
 * Every refusal leaves `*out` exactly as it was, so a refusal can never be
 * read as a decoded parameter set. `asset == 0` with `PICA_OK` is legal for
 * legacy AUDIO (parameters known, bytes not provisioned yet, §6); AUDIO2
 * requires a non-zero asset. `bits_per_sample` is the wire value from AUDIO2
 * when present; for the legacy AUDIO fallback MP3 reads as 16 (the only
 * legal MP3 output width) and NONE reads as 0. */
typedef struct pica_audio {
  uint8_t codec;           /* PICA_AUDIO_CODEC_* */
  uint8_t channels;        /* 1 or 2; 0 only alongside codec NONE */
  uint8_t bits_per_sample; /* 8/16/24/32; 0 for codec NONE */
  uint32_t sample_rate;    /* bare Hz, not kHz: 44100 */
  uint32_t asset;          /* audio asset id, 0 = none (§6) */
} pica_audio_t;

int pica_audio_at(const pica_cat_t *cat, const pica_rec_t *rec,
                  pica_audio_t *out);

/* ---- string / vocabulary / role lookup ---- */

/* Folded bytes of string `sid` into `out` (cap `cap`, length in `out_len`).
 * Canonical bytes likewise. */
int pica_string_fold(const pica_cat_t *cat, uint32_t sid, uint8_t *out,
                     uint32_t cap, uint32_t *out_len);
int pica_string_canon(const pica_cat_t *cat, uint32_t sid, uint8_t *out,
                      uint32_t cap, uint32_t *out_len);

/* Folded bytes of vocabulary entry `v` / role `r`. */
int pica_vocab_name(const pica_cat_t *cat, uint16_t v, uint8_t *out,
                    uint32_t cap, uint32_t *out_len);
int pica_role_name(const pica_cat_t *cat, uint8_t r, uint8_t *out,
                   uint32_t cap, uint32_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* PICA_PICA_H */
