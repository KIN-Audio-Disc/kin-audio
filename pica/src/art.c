/* art.c — the release art accessor (CATALOG.md §7.5, §13).
 *
 * Art is addressed per RELEASE, not per record. The table carries one entry
 * per release and two artefacts — MEDALLION (176x176) and TILE (52x52) —
 * each an offset/size/w/h/format descriptor pointing into one payload area
 * shared by the table. Records carry no art: a 165-record catalog over 16
 * releases stores 16 medallions and 16 tiles, not 165 copies.
 *
 * Both artefacts are stored RGB444, one u16 LE per pixel: `(r << 8) | (g << 4)
 * | b`, each nibble 0..15. The reader copies those bytes out and does nothing
 * else: it never decodes a cover asset, never scales and never dithers
 * (dithering is the blit's single pass — leafos CATALOG.md §3.6). The TILE
 * is not a crop or a resize of the MEDALLION: the packer box-downscales each
 * from the cover master independently (CATALOG.md §13.4), so neither size is
 * derivable from the other at draw time — which matters, because the
 * renderer has no scaler.
 *
 * The contract this file implements is the one written in the header
 * (`include/pica/pica.h`, "release art"): PICA_OK copies 2*w*h bytes; a cap
 * that is too small is PICA_ERR_SMALL with the geometry still written; a
 * NULL buffer with cap 0 is the size query; a missing entry, a descriptor
 * that disagrees with itself, or a payload outside the art section refuses
 * and writes not one byte.
 *
 * Integer-only, no heap, no float, no clock; storage only through the
 * caller-supplied vtable.
 */
#include "pica/pica.h"

/* Table prefix: count u32. Entry: release_id u32 + two 16-byte descriptors.
 * Descriptor: off u32, size u32, w u16, h u16, fmt u16, rsv u16. */
#define ART_HDR_LEN 4u

static uint16_t rd16(const uint8_t *b) {
  return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static uint32_t rd32(const uint8_t *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

/* Bounded image read: the same rule as reader.c/catalog.c — `off + len` must
 * stay inside the validated image and inside the device. Subtraction keeps a
 * near-UINT32_MAX off/len from wrapping into a small in-bounds address. */
static int art_read(const pica_cat_t *cat, uint32_t off, uint8_t *out,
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

/* Absolute offset of the payload area: just past the last table entry. The
 * payloads live between here and records_off, which is the art section's
 * extent (§7.5). */
static uint32_t art_payload_lo(const pica_cat_t *cat) {
  return cat->art_off + ART_HDR_LEN + cat->art_count * PICA_ART_ENTRY_SIZE;
}

/* Locate the descriptor of `kind` for `release_id`. Entries are sorted by
 * release_id ascending, so the walk stops as soon as it passes the target —
 * a missing release costs an early exit, not a full table scan.
 * PICA_ERR_MISSING means "this release carries no art"; nothing is written. */
static int art_desc_off(const pica_cat_t *cat, uint32_t release_id,
                        uint8_t kind, uint32_t *desc_off) {
  uint8_t b[4];
  uint32_t i;
  int rc;
  if (cat->art_off == 0u || cat->art_count == 0u) {
    return PICA_ERR_MISSING; /* image carries no art table at all */
  }
  rc = art_read(cat, cat->art_off, b, ART_HDR_LEN);
  if (rc != PICA_OK) {
    return rc;
  }
  if (rd32(b) != cat->art_count) {
    return PICA_ERR_CRC; /* the table's own count disagrees with the extent
                          * pica_open derived: refuse rather than walk it */
  }
  for (i = 0; i < cat->art_count; i++) {
    uint32_t at = cat->art_off + ART_HDR_LEN + i * PICA_ART_ENTRY_SIZE;
    rc = art_read(cat, at, b, 4u);
    if (rc != PICA_OK) {
      return rc;
    }
    if (rd32(b) == release_id) {
      *desc_off = at + 4u + ((uint32_t)kind * PICA_ART_DESC_SIZE);
      return PICA_OK;
    }
    if (rd32(b) > release_id) {
      break; /* ascending: past it, so it is not here */
    }
  }
  return PICA_ERR_MISSING;
}

int pica_release_art_at(const pica_cat_t *cat, uint32_t release_id,
                        uint8_t kind, uint8_t *out, uint32_t cap,
                        uint16_t *out_w, uint16_t *out_h,
                        uint16_t *out_fmt) {
  uint8_t d[PICA_ART_DESC_SIZE];
  uint32_t desc_off = 0;
  uint32_t off;
  uint32_t size;
  uint32_t w;
  uint32_t h;
  uint32_t fmt;
  uint32_t need;
  uint32_t lo;
  int rc;

  /* Zero the geometry before anything else can refuse, so "a refusal zeroes
   * the geometry" holds for every case where a geometry pointer exists. A
   * NULL geometry out-pointer is the one case where that sentence cannot be
   * kept: there is nothing to write to. */
  if (out_w == 0 || out_h == 0 || out_fmt == 0) {
    return PICA_ERR_ARG;
  }
  *out_w = 0;
  *out_h = 0;
  *out_fmt = 0;
  if (cat == 0) {
    return PICA_ERR_ARG; /* nothing to read: geometry already zeroed */
  }
  if (kind >= PICA_ART_KIND_COUNT) {
    return PICA_ERR_ARG; /* no second artefact to guess at */
  }
  if (out == 0 && cap != 0u) {
    return PICA_ERR_ARG; /* a writer with no buffer is a caller bug */
  }

  rc = art_desc_off(cat, release_id, kind, &desc_off);
  if (rc != PICA_OK) {
    return rc; /* MISSING / BOUNDS / CRC / IO, geometry stays 0 */
  }
  rc = art_read(cat, desc_off, d, PICA_ART_DESC_SIZE);
  if (rc != PICA_OK) {
    return rc;
  }
  off = rd32(d + 0);
  size = rd32(d + 4);
  w = rd16(d + 8);
  h = rd16(d + 10);
  fmt = rd16(d + 12);

  /* A zero edge is not an artefact, whatever the arithmetic says. */
  if (w == 0u || h == 0u) {
    return PICA_ERR_CRC;
  }
  /* 2*w*h must stay representable: u16 edges can overflow u32. */
  if (h > 0xFFFFFFFFu / w) {
    return PICA_ERR_CRC;
  }
  if ((w * h) > 0xFFFFFFFFu / 2u) {
    return PICA_ERR_CRC;
  }
  need = 2u * w * h;
  /* The stored size must agree with the stored geometry exactly, and the
   * format must be the one we can copy. Refusing beats clamping: an
   * oversized claim would otherwise make the caller render uninitialised
   * bytes. */
  if (size != need) {
    return PICA_ERR_CRC;
  }
  if (fmt != (uint32_t)PICA_ART_FMT_RGB444) {
    return PICA_ERR_CRC;
  }
  if (rd16(d + 14) != 0u) {
    return PICA_ERR_CRC; /* reserved must be zero (§7.5) */
  }

  /* The payload must live in the art section's payload area — not merely
   * somewhere in the image. That is what makes "art" a closed region. */
  lo = art_payload_lo(cat);
  if (off < lo || off > cat->records_off ||
      need > cat->records_off - off) {
    return PICA_ERR_BOUNDS;
  }

  *out_w = (uint16_t)w;
  *out_h = (uint16_t)h;
  *out_fmt = (uint16_t)fmt;

  if (out == 0 && cap == 0u) {
    return PICA_OK; /* size query: geometry written, no pixel byte */
  }
  if (cap < need) {
    return PICA_ERR_SMALL; /* geometry already written: size and retry */
  }
  return art_read(cat, off, out, need);
}
