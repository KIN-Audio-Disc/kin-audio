/* audio.c — the AUDIO / AUDIO2 frame accessor (CATALOG.md §7.6-§7.7, §14).
 *
 * The fixed core (§6) carries `audio_asset`, an id, and nothing else. An id
 * alone cannot parameterise a decoder: it says WHERE bytes are, never what
 * they are. AUDIO (0x000A) is the frozen MP3-only frame; AUDIO2 (0x000B) adds
 * bits_per_sample and the full 1..7 codec enum.
 *
 * Reader rules (ADR 0007 §2, CATALOG.md §7.7):
 *   - prefer AUDIO2, fall back to AUDIO;
 *   - a record carrying both must agree on codec 1/MP3 and the shared fields
 *     (channels, sample_rate, asset), else PICA_ERR_CRC;
 *   - a repeated AUDIO or repeated AUDIO2 is PICA_ERR_CRC;
 *   - a malformed AUDIO2 is never hidden by falling back to AUDIO;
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

/* bits_per_sample must be legal for the codec (CATALOG.md §7.7). */
static int bits_legal(uint8_t codec, uint8_t bits) {
  switch (codec) {
  case PICA_AUDIO_CODEC_MP3:
    return bits == 16;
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
  pica_frame_t f_audio;
  pica_frame_t f_audio2;
  uint8_t b[PICA_AUDIO2_PAYLOAD_SIZE];
  uint16_t i;
  uint8_t have_audio = 0;
  uint8_t have_audio2 = 0;
  uint8_t a_codec = 0;
  uint8_t a_channels = 0;
  uint32_t a_rate = 0;
  uint32_t a_asset = 0;
  uint8_t a2_codec = 0;
  uint8_t a2_channels = 0;
  uint8_t a2_bits = 0;
  uint32_t a2_rate = 0;
  uint32_t a2_asset = 0;
  int rc;

  if (cat == 0 || rec == 0 || out == 0) {
    return PICA_ERR_ARG;
  }

  /* Walk by the frame rule (§7.1): unknown ids are skipped by their size.
   * Both audio frames are singletons; either repeated is a contradiction. */
  for (i = 0; i < rec->frame_count; i++) {
    pica_frame_t f;
    rc = pica_frame_at(cat, rec, i, &f);
    if (rc != PICA_OK) {
      return rc;
    }
    if (f.id == PICA_FRAME_AUDIO) {
      if (have_audio) {
        return PICA_ERR_CRC;
      }
      have_audio = 1;
      f_audio = f;
    } else if (f.id == PICA_FRAME_AUDIO2) {
      if (have_audio2) {
        return PICA_ERR_CRC;
      }
      have_audio2 = 1;
      f_audio2 = f;
    }
  }
  if (!have_audio && !have_audio2) {
    return PICA_ERR_MISSING; /* out untouched: codec stays NONE */
  }

  if (have_audio) {
    if (f_audio.size != PICA_AUDIO_PAYLOAD_SIZE) {
      return PICA_ERR_CRC;
    }
    rc = pica_frame_bytes(cat, &f_audio, 0u, b,
                          (uint32_t)PICA_AUDIO_PAYLOAD_SIZE);
    if (rc != PICA_OK) {
      return rc;
    }
    a_codec = b[0];
    a_channels = b[1];
    a_rate = rd32(b + 2);
    a_asset = rd32(b + 6);

    /* AUDIO is frozen MP3-only: 0 NONE or 1 MP3. */
    if (a_codec != PICA_AUDIO_CODEC_NONE &&
        a_codec != PICA_AUDIO_CODEC_MP3) {
      return PICA_ERR_CRC;
    }
    if (a_codec == PICA_AUDIO_CODEC_NONE) {
      /* NONE means "this record states no audio metadata". Parameters
       * smuggled alongside it would make the value mean two things at once. */
      if (a_rate != 0u || a_channels != 0u) {
        return PICA_ERR_CRC;
      }
    } else {
      if (a_rate == 0u) {
        return PICA_ERR_CRC; /* MP3 at 0 Hz is not decodable */
      }
      if (a_channels == PICA_AUDIO_CHANNELS_UNKNOWN ||
          a_channels > PICA_AUDIO_CHANNELS_MAX) {
        return PICA_ERR_CRC;
      }
    }
    if (a_asset != rec->audio_asset) {
      return PICA_ERR_CRC;
    }
  }

  if (have_audio2) {
    uint16_t codec16;
    if (f_audio2.size != PICA_AUDIO2_PAYLOAD_SIZE) {
      return PICA_ERR_CRC;
    }
    rc = pica_frame_bytes(cat, &f_audio2, 0u, b,
                          (uint32_t)PICA_AUDIO2_PAYLOAD_SIZE);
    if (rc != PICA_OK) {
      return rc;
    }
    codec16 = rd16(b);
    a2_channels = b[2];
    a2_bits = b[3];
    a2_rate = rd32(b + 4);
    a2_asset = rd32(b + 8);

    /* AUDIO2 codec enum is 1..7; 0 (NONE) and 8+ are refused. */
    if (codec16 < (uint16_t)PICA_AUDIO_CODEC_MP3 ||
        codec16 >= (uint16_t)PICA_AUDIO_CODEC_COUNT) {
      return PICA_ERR_CRC;
    }
    a2_codec = (uint8_t)codec16;
    if (a2_channels == PICA_AUDIO_CHANNELS_UNKNOWN ||
        a2_channels > PICA_AUDIO_CHANNELS_MAX) {
      return PICA_ERR_CRC;
    }
    if (!bits_legal(a2_codec, a2_bits)) {
      return PICA_ERR_CRC;
    }
    if (a2_rate == 0u) {
      return PICA_ERR_CRC;
    }
    if (a2_asset == 0u) {
      return PICA_ERR_CRC;
    }
    if (a2_asset != rec->audio_asset) {
      return PICA_ERR_CRC;
    }
  }

  /* Both frames present: they must agree on codec 1/MP3 and the shared
   * fields. A legacy NONE alongside AUDIO2 is a contradiction, not a
   * preference for AUDIO2. */
  if (have_audio && have_audio2) {
    if (a_codec != PICA_AUDIO_CODEC_MP3) {
      return PICA_ERR_CRC;
    }
    if (a2_codec != PICA_AUDIO_CODEC_MP3) {
      return PICA_ERR_CRC;
    }
    if (a_channels != a2_channels || a_rate != a2_rate ||
        a_asset != a2_asset) {
      return PICA_ERR_CRC;
    }
  }

  if (have_audio2) {
    out->codec = a2_codec;
    out->channels = a2_channels;
    out->bits_per_sample = a2_bits;
    out->sample_rate = a2_rate;
    out->asset = a2_asset;
  } else if (a_codec == PICA_AUDIO_CODEC_NONE) {
    out->codec = PICA_AUDIO_CODEC_NONE;
    out->channels = 0;
    out->bits_per_sample = 0;
    out->sample_rate = 0;
    out->asset = a_asset;
  } else {
    /* Legacy AUDIO fallback: MP3's only legal output width is 16 bits. */
    out->codec = a_codec;
    out->channels = a_channels;
    out->bits_per_sample = PICA_AUDIO2_BITS_MP3;
    out->sample_rate = a_rate;
    out->asset = a_asset;
  }
  return PICA_OK;
}
