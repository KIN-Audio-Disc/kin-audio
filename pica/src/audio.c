/* audio.c — the AUDIO frame accessor (CATALOG.md §7.6, §11.1, §14).
 *
 * The fixed core (§6) carries `audio_asset`, an id, and nothing else. An id
 * alone cannot parameterise a decoder: it says WHERE bytes are, never what
 * they are. AUDIO (0x000A) is the record's one statement of that — codec,
 * channel count, bits_per_sample, sample rate (bare Hz), plus the asset id
 * it describes so one accessor hands a decoder the whole job.
 *
 * The frame is a singleton, and this accessor is strict about it in a way the
 * other singletons are not, because the payload is a decoder's parameter set
 * rather than a display string: a second AUDIO frame on one record is refused
 * (PICA_ERR_CRC) instead of silently letting the first win. The same
 * strictness covers the two places the asset id lives — the core's
 * `audio_asset` and the frame's — because two records of one fact that
 * disagree are a corrupt record, not a preference to resolve here.
 *
 * Reader rules (CATALOG.md §7.6):
 *   - there is exactly one audio frame; a repeated AUDIO is PICA_ERR_CRC;
 *   - codec is a u16 LE in 0..7; codec 0 (NONE) carries all-zero fields;
 *   - codec 1..7 carries channels 1..2, legal bits_per_sample, rate > 0,
 *     asset != 0 and asset == core.audio_asset;
 *   - every self-consistency failure is PICA_ERR_CRC, with no fallback;
 *   - every refusal writes NOT ONE BYTE to `*out`.
 *
 * Integer-only, no heap, no float, no clock; storage only through the
 * caller-supplied vtable, via the public frame API (no private sharing with
 * src/reader.c, the same way src/art.c keeps its own bounded read).
 */
#include "pica/pica.h"

static uint16_t rd16(const uint8_t *b) {
  return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static uint32_t rd32(const uint8_t *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

/* bits_per_sample must be legal for the codec (CATALOG.md §7.6). */
static int bits_legal(uint8_t codec, uint8_t bits) {
  switch (codec) {
  case PICA_AUDIO_CODEC_MP3:
    return bits == PICA_AUDIO_BITS_MP3;
  case PICA_AUDIO_CODEC_WAV:
    return bits == 8 || bits == 16 || bits == 24 || bits == 32;
  case PICA_AUDIO_CODEC_FLAC:
    return bits == 8 || bits == 16 || bits == 24;
  case PICA_AUDIO_CODEC_AAC:
  case PICA_AUDIO_CODEC_OPUS:
  case PICA_AUDIO_CODEC_VORBIS:
    return bits == 16;
  case PICA_AUDIO_CODEC_ALAC:
    return bits == 16 || bits == 24 || bits == 32;
  default:
    return 0;
  }
}

int pica_audio_at(const pica_cat_t *cat, const pica_rec_t *rec,
                  pica_audio_t *out) {
  pica_frame_t frame;
  uint8_t b[PICA_AUDIO_PAYLOAD_SIZE];
  uint16_t i;
  uint8_t have = 0;
  uint16_t codec16;
  uint8_t codec;
  uint8_t channels;
  uint8_t bits;
  uint32_t rate;
  uint32_t asset;
  int rc;

  if (cat == 0 || rec == 0 || out == 0) {
    return PICA_ERR_ARG;
  }

  /* Walk by the frame rule (§7.1): unknown ids are skipped by their size,
   * and a second AUDIO frame is a contradiction rather than a first-wins
   * race. */
  for (i = 0; i < rec->frame_count; i++) {
    pica_frame_t f;
    rc = pica_frame_at(cat, rec, i, &f);
    if (rc != PICA_OK) {
      return rc;
    }
    if (f.id != PICA_FRAME_AUDIO) {
      continue;
    }
    if (have) {
      return PICA_ERR_CRC;
    }
    have = 1;
    frame = f;
  }
  if (!have) {
    return PICA_ERR_MISSING; /* out untouched: codec stays NONE */
  }

  if (frame.size != PICA_AUDIO_PAYLOAD_SIZE) {
    return PICA_ERR_CRC;
  }
  rc = pica_frame_bytes(cat, &frame, 0u, b, (uint32_t)PICA_AUDIO_PAYLOAD_SIZE);
  if (rc != PICA_OK) {
    return rc;
  }
  codec16 = rd16(b);
  channels = b[2];
  bits = b[3];
  rate = rd32(b + 4);
  asset = rd32(b + 8);

  /* codec enum is 0..7; anything above ALAC is corrupt. */
  if (codec16 >= (uint16_t)PICA_AUDIO_CODEC_COUNT) {
    return PICA_ERR_CRC;
  }
  codec = (uint8_t)codec16;

  if (codec == PICA_AUDIO_CODEC_NONE) {
    /* NONE means "this record states no audio metadata". Parameters
     * smuggled alongside it would make the value mean two things at once. */
    if (channels != 0u || bits != 0u || rate != 0u || asset != 0u) {
      return PICA_ERR_CRC;
    }
  } else {
    if (channels == PICA_AUDIO_CHANNELS_UNKNOWN ||
        channels > PICA_AUDIO_CHANNELS_MAX) {
      return PICA_ERR_CRC;
    }
    if (!bits_legal(codec, bits)) {
      return PICA_ERR_CRC;
    }
    if (rate == 0u) {
      return PICA_ERR_CRC; /* a 0 Hz stream is not decodable */
    }
    if (asset == 0u) {
      return PICA_ERR_CRC;
    }
  }
  /* The frame describes the asset the core names. Disagreement is refused
   * rather than resolved: a decoder must not be handed parameters that
   * belong to a different asset than the one the record points at. */
  if (asset != rec->audio_asset) {
    return PICA_ERR_CRC;
  }

  out->codec = codec;
  out->channels = channels;
  out->bits_per_sample = bits;
  out->sample_rate = rate;
  out->asset = asset;
  return PICA_OK;
}
