/* reader.c — record and frame iteration plus typed frame accessors.
 *
 * Implements pica/docs/CATALOG.md §6–§7, including the frame rule: an
 * unknown frame id is skipped by its size, never an error
 * (`pica_frame_is_known` names what this reader understands; iteration
 * itself never rejects anything well-formed).
 *
 * Release art is not a frame: it is addressed per release by the art table
 * (src/art.c, CATALOG.md §7.5), so a record carries no art at all. A
 * legacy THUMB frame (0x0009) is now an unknown id and is skipped by its
 * size like any other — that is the frame rule, and it is why removing the
 * frame needed no version bump.
 *
 * AUDIO (0x000A) and AUDIO2 (0x000B) live in src/audio.c. Both are
 * registered here and nowhere else, so `pica_frame_is_known` is the single
 * statement of which ids this reader understands (CATALOG.md §7.2, §7.6,
 * §7.7, §11.1).
 */
#include "pica/pica.h"

static uint16_t rd16(const uint8_t *b) {
  return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static uint32_t rd32(const uint8_t *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

static int img_read(const pica_cat_t *cat, uint32_t off, uint8_t *out,
                    uint32_t len) {
  uint32_t abs;
  uint32_t cap;
  if (cat == 0) {
    return PICA_ERR_ARG;
  }
  if (out == 0 && len != 0) {
    return PICA_ERR_ARG;
  }
  if (off > cat->total_size || len > cat->total_size - off) {
    return PICA_ERR_BOUNDS;
  }
  if (cat->io.read == 0 || cat->io.capacity == 0) {
    return PICA_ERR_ARG;
  }
  abs = cat->base + off;
  cap = cat->io.capacity(cat->io.ctx);
  if (abs > cap || len > cap - abs) {
    return PICA_ERR_BOUNDS;
  }
  if (cat->io.read(cat->io.ctx, abs, out, len) != 0) {
    return PICA_ERR_IO;
  }
  return PICA_OK;
}

/* Skip `n` frames starting at `at`; on success `*at` is the offset just
 * past them. */
static int skip_frames(const pica_cat_t *cat, uint32_t *at, uint32_t n) {
  uint32_t i;
  for (i = 0; i < n; i++) {
    uint8_t fh[4];
    int rc = img_read(cat, *at, fh, 4u);
    if (rc != PICA_OK) {
      return rc;
    }
    *at += 4u + rd16(fh + 2);
  }
  return PICA_OK;
}

int pica_record_at(const pica_cat_t *cat, uint32_t index, pica_rec_t *rec) {
  uint32_t at;
  uint32_t i;
  if (cat == 0 || rec == 0) {
    return PICA_ERR_ARG;
  }
  if (index >= cat->record_count) {
    return PICA_ERR_BOUNDS;
  }
  at = cat->records_off;
  for (i = 0; i < index; i++) {
    uint8_t core[PICA_CORE_SIZE];
    int rc = img_read(cat, at, core, (uint32_t)PICA_CORE_SIZE);
    if (rc != PICA_OK) {
      return rc;
    }
    at += (uint32_t)PICA_CORE_SIZE;
    rc = skip_frames(cat, &at, rd16(core + 34));
    if (rc != PICA_OK) {
      return rc;
    }
  }
  {
    uint8_t core[PICA_CORE_SIZE];
    int rc = img_read(cat, at, core, (uint32_t)PICA_CORE_SIZE);
    if (rc != PICA_OK) {
      return rc;
    }
    rec->id = rd32(core + 0);
    rec->title_sid = rd32(core + 4);
    rec->line_sid = rd32(core + 8);
    rec->track_no = rd16(core + 12);
    rec->duration_s = rd32(core + 14);
    rec->album_id = rd32(core + 18);
    rec->artist_id = rd32(core + 22);
    rec->art_asset = rd32(core + 26);
    rec->audio_asset = rd32(core + 30);
    rec->frame_count = rd16(core + 34);
    rec->frames_off = at + (uint32_t)PICA_CORE_SIZE;
  }
  return PICA_OK;
}

uint32_t pica_record_end(const pica_rec_t *rec, const pica_cat_t *cat) {
  uint32_t at;
  if (rec == 0 || cat == 0) {
    return 0;
  }
  at = rec->frames_off;
  if (skip_frames(cat, &at, rec->frame_count) != PICA_OK) {
    return 0;
  }
  return at;
}

int pica_frame_is_known(uint16_t id) {
  switch (id) {
  case PICA_FRAME_ARTIST:
  case PICA_FRAME_CREDIT:
  case PICA_FRAME_LABEL:
  case PICA_FRAME_RELEASED:
  case PICA_FRAME_ISRC:
  case PICA_FRAME_ISWC:
  case PICA_FRAME_TAGS:
  case PICA_FRAME_USER:
  case PICA_FRAME_AUDIO:
  case PICA_FRAME_AUDIO2:
    return 1;
  default:
    break;
  }
  return (id >= PICA_FRAME_USER_MIN) ? 1 : 0;
}

int pica_frame_at(const pica_cat_t *cat, const pica_rec_t *rec,
                  uint16_t frame_index, pica_frame_t *frame) {
  uint32_t at;
  uint16_t i;
  if (cat == 0 || rec == 0 || frame == 0) {
    return PICA_ERR_ARG;
  }
  if (frame_index >= rec->frame_count) {
    return PICA_ERR_BOUNDS;
  }
  at = rec->frames_off;
  for (i = 0; i < frame_index; i++) {
    uint8_t fh[4];
    int rc = img_read(cat, at, fh, 4u);
    if (rc != PICA_OK) {
      return rc;
    }
    at += 4u + rd16(fh + 2);
  }
  {
    uint8_t fh[4];
    int rc = img_read(cat, at, fh, 4u);
    if (rc != PICA_OK) {
      return rc;
    }
    frame->id = rd16(fh + 0);
    frame->size = rd16(fh + 2);
    frame->payload_off = at + 4u;
    /* The frame rule still bounds-checks: skipping must stay in-image, and
     * payload_off + size must not wrap near UINT32_MAX. */
    if (frame->payload_off > cat->total_size ||
        frame->size > cat->total_size - frame->payload_off) {
      return PICA_ERR_BOUNDS;
    }
  }
  return PICA_OK;
}

int pica_frame_bytes(const pica_cat_t *cat, const pica_frame_t *frame,
                     uint32_t at, uint8_t *out, uint32_t len) {
  if (cat == 0 || frame == 0) {
    return PICA_ERR_ARG;
  }
  if (at > frame->size || len > frame->size - at) {
    return PICA_ERR_BOUNDS;
  }
  if (frame->payload_off > cat->total_size ||
      at > cat->total_size - frame->payload_off) {
    return PICA_ERR_BOUNDS;
  }
  return img_read(cat, frame->payload_off + at, out, len);
}

/* Find the `occ`-th frame with `want` id on `rec`. Unknown ids are passed
 * over by their size here exactly as everywhere else. */
static int find_frame(const pica_cat_t *cat, const pica_rec_t *rec,
                      uint16_t want, uint16_t occ, pica_frame_t *frame) {
  uint16_t i;
  uint16_t seen = 0;
  for (i = 0; i < rec->frame_count; i++) {
    pica_frame_t f;
    int rc = pica_frame_at(cat, rec, i, &f);
    if (rc != PICA_OK) {
      return rc;
    }
    if (f.id == want) {
      if (seen == occ) {
        *frame = f;
        return PICA_OK;
      }
      seen++;
    }
  }
  return PICA_ERR_MISSING;
}

int pica_artist_count(const pica_cat_t *cat, const pica_rec_t *rec,
                      uint16_t *n) {
  uint16_t i;
  uint16_t seen = 0;
  if (cat == 0 || rec == 0 || n == 0) {
    return PICA_ERR_ARG;
  }
  for (i = 0; i < rec->frame_count; i++) {
    pica_frame_t f;
    int rc = pica_frame_at(cat, rec, i, &f);
    if (rc != PICA_OK) {
      return rc;
    }
    if (f.id == PICA_FRAME_ARTIST) {
      seen++;
    }
  }
  *n = seen;
  return PICA_OK;
}

int pica_artist_at(const pica_cat_t *cat, const pica_rec_t *rec,
                   uint16_t occ, uint32_t *sid) {
  pica_frame_t f;
  uint8_t b[4];
  int rc;
  if (sid == 0) {
    return PICA_ERR_ARG;
  }
  rc = find_frame(cat, rec, PICA_FRAME_ARTIST, occ, &f);
  if (rc != PICA_OK) {
    return rc;
  }
  if (f.size != 4u) {
    return PICA_ERR_CRC;
  }
  rc = pica_frame_bytes(cat, &f, 0u, b, 4u);
  if (rc != PICA_OK) {
    return rc;
  }
  *sid = rd32(b);
  return PICA_OK;
}

int pica_credit_at(const pica_cat_t *cat, const pica_rec_t *rec,
                   uint16_t occ, uint8_t *role, uint32_t *sid) {
  pica_frame_t f;
  uint8_t b[6];
  int rc;
  if (role == 0 || sid == 0) {
    return PICA_ERR_ARG;
  }
  rc = find_frame(cat, rec, PICA_FRAME_CREDIT, occ, &f);
  if (rc != PICA_OK) {
    return rc;
  }
  if (f.size != 6u) {
    return PICA_ERR_CRC;
  }
  rc = pica_frame_bytes(cat, &f, 0u, b, 6u);
  if (rc != PICA_OK) {
    return rc;
  }
  *role = b[0];
  *sid = rd32(b + 2);
  return PICA_OK;
}

int pica_label(const pica_cat_t *cat, const pica_rec_t *rec, uint32_t *sid) {
  pica_frame_t f;
  uint8_t b[4];
  int rc;
  if (sid == 0) {
    return PICA_ERR_ARG;
  }
  rc = find_frame(cat, rec, PICA_FRAME_LABEL, 0u, &f);
  if (rc != PICA_OK) {
    return rc;
  }
  if (f.size != 4u) {
    return PICA_ERR_CRC;
  }
  rc = pica_frame_bytes(cat, &f, 0u, b, 4u);
  if (rc != PICA_OK) {
    return rc;
  }
  *sid = rd32(b);
  return PICA_OK;
}

int pica_released(const pica_cat_t *cat, const pica_rec_t *rec,
                  uint16_t *y, uint8_t *m, uint8_t *d) {
  pica_frame_t f;
  uint8_t b[4];
  int rc;
  if (y == 0 || m == 0 || d == 0) {
    return PICA_ERR_ARG;
  }
  rc = find_frame(cat, rec, PICA_FRAME_RELEASED, 0u, &f);
  if (rc != PICA_OK) {
    return rc;
  }
  if (f.size != 4u) {
    return PICA_ERR_CRC;
  }
  rc = pica_frame_bytes(cat, &f, 0u, b, 4u);
  if (rc != PICA_OK) {
    return rc;
  }
  *y = rd16(b + 0);
  *m = b[2];
  *d = b[3];
  return PICA_OK;
}

int pica_isrc(const pica_cat_t *cat, const pica_rec_t *rec, uint8_t *out12) {
  pica_frame_t f;
  int rc;
  if (out12 == 0) {
    return PICA_ERR_ARG;
  }
  rc = find_frame(cat, rec, PICA_FRAME_ISRC, 0u, &f);
  if (rc != PICA_OK) {
    return rc;
  }
  if (f.size != PICA_ISRC_LEN) {
    return PICA_ERR_CRC;
  }
  return pica_frame_bytes(cat, &f, 0u, out12, PICA_ISRC_LEN);
}

int pica_iswc(const pica_cat_t *cat, const pica_rec_t *rec, uint8_t *out11) {
  pica_frame_t f;
  int rc;
  if (out11 == 0) {
    return PICA_ERR_ARG;
  }
  rc = find_frame(cat, rec, PICA_FRAME_ISWC, 0u, &f);
  if (rc != PICA_OK) {
    return rc;
  }
  if (f.size != PICA_ISWC_LEN) {
    return PICA_ERR_CRC;
  }
  return pica_frame_bytes(cat, &f, 0u, out11, PICA_ISWC_LEN);
}

int pica_tag_bit(const pica_cat_t *cat, const pica_rec_t *rec, uint16_t v,
                 int *set) {
  pica_frame_t f;
  uint8_t byte;
  uint32_t want;
  int rc;
  if (cat == 0 || rec == 0 || set == 0) {
    return PICA_ERR_ARG;
  }
  if (v >= cat->vocab_count) {
    return PICA_ERR_BOUNDS;
  }
  rc = find_frame(cat, rec, PICA_FRAME_TAGS, 0u, &f);
  if (rc == PICA_ERR_MISSING) {
    *set = 0; /* no TAGS frame reads as all-zero */
    return PICA_OK;
  }
  if (rc != PICA_OK) {
    return rc;
  }
  if (f.size != pica_tags_len(cat)) {
    return PICA_ERR_CRC;
  }
  want = (uint32_t)v / 8u;
  rc = pica_frame_bytes(cat, &f, want, &byte, 1u);
  if (rc != PICA_OK) {
    return rc;
  }
  *set = ((byte & (uint8_t)(1u << (v % 8u))) != 0) ? 1 : 0;
  return PICA_OK;
}

int pica_user_at(const pica_cat_t *cat, const pica_rec_t *rec, uint16_t occ,
                 uint8_t *name, uint32_t name_cap, uint32_t *name_len,
                 uint8_t *value, uint32_t value_cap, uint32_t *value_len) {
  pica_frame_t f;
  uint8_t nl;
  uint32_t nlen;
  uint32_t vlen;
  int rc;
  rc = find_frame(cat, rec, PICA_FRAME_USER, occ, &f);
  if (rc != PICA_OK) {
    return rc;
  }
  if (f.size < 1u) {
    return PICA_ERR_CRC;
  }
  rc = pica_frame_bytes(cat, &f, 0u, &nl, 1u);
  if (rc != PICA_OK) {
    return rc;
  }
  nlen = nl;
  if (1u + nlen > f.size) {
    return PICA_ERR_CRC;
  }
  vlen = f.size - 1u - nlen;
  if (name_len != 0) {
    *name_len = nlen;
  }
  if (value_len != 0) {
    *value_len = vlen;
  }
  if (name_cap == 0 && nlen != 0) {
    return PICA_ERR_SMALL;
  }
  if (value_cap == 0 && vlen != 0) {
    return PICA_ERR_SMALL;
  }
  if (nlen != 0) {
    if (name == 0 || name_cap < nlen) {
      return (name == 0) ? PICA_ERR_ARG : PICA_ERR_SMALL;
    }
    rc = pica_frame_bytes(cat, &f, 1u, name, nlen);
    if (rc != PICA_OK) {
      return rc;
    }
  }
  if (vlen != 0) {
    if (value == 0 || value_cap < vlen) {
      return (value == 0) ? PICA_ERR_ARG : PICA_ERR_SMALL;
    }
    rc = pica_frame_bytes(cat, &f, 1u + nlen, value, vlen);
    if (rc != PICA_OK) {
      return rc;
    }
  }
  return PICA_OK;
}
