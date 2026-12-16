/* audio.c — the AUDIO frame accessor (CATALOG.md §7.6, §14).
 *
 * The fixed core (§6) carries `audio_asset`, an id, and nothing else. An id
 * alone cannot parameterise a decoder: it says WHERE bytes are, never what
 * they are. AUDIO is the record's one statement of that — codec, channel
 * count and sample rate (bare Hz), plus the asset id it describes so one
 * accessor hands a decoder the whole job.
 *
 * The frame is a singleton, and this accessor is strict about it in a way the
 * other singletons are not, because the payload is a decoder's parameter set
 * rather than a display string: a second AUDIO frame on one record is refused
 * (PICA_ERR_CRC) instead of silently letting the first win. The same
 * strictness covers the two places the asset id lives — the core's
 * `audio_asset` and the frame's — because two records of one fact that
 * disagree are a corrupt record, not a preference to resolve here.
 *
 * The contract this file implements is the one written in the header
 * (`include/pica/pica.h`, "audio accessor"): PICA_OK fills the struct; a
 * record with no AUDIO frame is PICA_ERR_MISSING and its audio state is codec
 * NONE rather than a guess; a frame that disagrees with itself or with its
 * record is PICA_ERR_CRC; a payload outside the image is PICA_ERR_BOUNDS; and
 * every refusal writes NOT ONE BYTE to `*out`, so a refusal can never be read
 * as a parameter set.
 *
 * Integer-only, no heap, no float, no clock; storage only through the
 * caller-supplied vtable, via the public frame API (no private sharing with
 * src/reader.c, the same way src/art.c keeps its own bounded read).
 */
#include "pica/pica.h"

static uint32_t rd32(const uint8_t *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

int pica_audio_at(const pica_cat_t *cat, const pica_rec_t *rec,
                  pica_audio_t *out) {
  pica_frame_t frame;
  uint8_t b[PICA_AUDIO_PAYLOAD_SIZE];
  uint16_t i;
  uint8_t have = 0;
  uint8_t codec;
  uint8_t channels;
  uint32_t rate;
  uint32_t asset;
  int rc;

  if (cat == 0 || rec == 0 || out == 0) {
    return PICA_ERR_ARG;
  }

  /* Walk by the frame rule (§7.1): unknown ids are skipped by their size, and
   * a second AUDIO frame is a contradiction rather than a first-wins race. */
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
  codec = b[0];
  channels = b[1];
  rate = rd32(b + 2);
  asset = rd32(b + 6);

  if (codec >= PICA_AUDIO_CODEC_COUNT) {
    return PICA_ERR_CRC; /* a codec the device cannot decode is not a
                          * parameter set, it is a corrupt frame */
  }
  if (codec == PICA_AUDIO_CODEC_NONE) {
    /* NONE means "this record states no audio metadata". Parameters smuggled
     * alongside it would make the value mean two things at once. */
    if (rate != 0u || channels != 0u) {
      return PICA_ERR_CRC;
    }
  } else {
    if (rate == 0u) {
      return PICA_ERR_CRC; /* MP3 at 0 Hz is not decodable */
    }
    if (channels == PICA_AUDIO_CHANNELS_UNKNOWN ||
        channels > PICA_AUDIO_CHANNELS_MAX) {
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
  out->sample_rate = rate;
  out->asset = asset;
  return PICA_OK;
}
