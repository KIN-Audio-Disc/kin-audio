/* catalog.c — image open, section sizes, string/vocabulary/role lookup.
 *
 * Implements pica/docs/CATALOG.md §2–§5. All reads go through the
 * caller-supplied vtable; there is no heap, no float, no clock. Multi-byte
 * fields are assembled byte by byte (little-endian).
 */
#include "pica/pica.h"

/* ---- little-endian assembly (byte by byte; no struct casts) ---- */

static uint16_t rd16(const uint8_t *b) {
  return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static uint32_t rd32(const uint8_t *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

/* Bounded device read: absolute offset `off` must satisfy
 * off + len <= base + total (or base + capacity when total is unknown yet).
 * Subtraction, not addition: an off/len near UINT32_MAX must not wrap into a
 * small, apparently in-bounds address.
 * Returns PICA_OK / PICA_ERR_IO / PICA_ERR_BOUNDS. */
static int dev_read(const pica_cat_t *cat, uint32_t off, uint8_t *out,
                    uint32_t len, uint32_t limit) {
  uint32_t abs;
  uint32_t cap;
  if (out == 0 && len != 0) {
    return PICA_ERR_ARG;
  }
  if (off > limit || len > limit - off) {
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

/* Read bounded by the validated image size. */
static int img_read(const pica_cat_t *cat, uint32_t off, uint8_t *out,
                    uint32_t len) {
  return dev_read(cat, off, out, len, cat->total_size);
}

uint32_t pica_crc32(const uint8_t *data, uint32_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  uint32_t i;
  uint32_t k;
  if (data == 0) {
    return 0u;
  }
  for (i = 0; i < len; i++) {
    crc ^= data[i];
    for (k = 0; k < 8; k++) {
      if (crc & 1u) {
        crc = (crc >> 1) ^ 0xEDB88320u;
      } else {
        crc >>= 1;
      }
    }
  }
  return crc ^ 0xFFFFFFFFu;
}

int pica_open(const pica_io_t *io, uint32_t base, pica_cat_t *cat) {
  uint8_t h[PICA_HEADER_SIZE];
  pica_cat_t tmp;
  uint32_t crc;
  uint32_t cap;
  if (io == 0 || cat == 0) {
    return PICA_ERR_ARG;
  }
  if (io->read == 0 || io->capacity == 0) {
    return PICA_ERR_ARG;
  }
  tmp.io = *io;
  tmp.base = base;
  tmp.total_size = 0xFFFFFFFFu; /* unknown until the header is validated */
  cap = io->capacity(io->ctx);
  if (base > cap || (uint32_t)PICA_HEADER_SIZE > cap - base) {
    return PICA_ERR_BOUNDS;
  }
  if (io->read(io->ctx, base, h, (uint32_t)PICA_HEADER_SIZE) != 0) {
    return PICA_ERR_IO;
  }
  if (h[0] != PICA_MAGIC0 || h[1] != PICA_MAGIC1 || h[2] != PICA_MAGIC2 ||
      h[3] != PICA_MAGIC3) {
    return PICA_ERR_MAGIC;
  }
  if (rd16(h + 4) != PICA_VERSION) {
    return PICA_ERR_VERSION;
  }
  if (rd16(h + 6) != PICA_HEADER_SIZE) {
    return PICA_ERR_BOUNDS;
  }
  crc = pica_crc32(h, 44u);
  if (crc != rd32(h + 44)) {
    return PICA_ERR_CRC;
  }
  tmp.vocab_count = rd16(h + 8);
  tmp.role_count = rd16(h + 10);
  tmp.string_count = rd32(h + 12);
  tmp.record_count = rd32(h + 16);
  tmp.vocab_off = rd32(h + 20);
  tmp.roles_off = rd32(h + 24);
  tmp.strings_off = rd32(h + 28);
  tmp.records_off = rd32(h + 32);
  tmp.total_size = rd32(h + 36);
  if (rd16(h + 40) != 0) {
    return PICA_ERR_BOUNDS;
  }
  /* Sections must be ordered, contiguous and inside the image. */
  if (tmp.vocab_off != PICA_HEADER_SIZE) {
    return PICA_ERR_BOUNDS;
  }
  if (tmp.roles_off < tmp.vocab_off || tmp.strings_off < tmp.roles_off ||
      tmp.records_off < tmp.strings_off ||
      tmp.total_size < tmp.records_off) {
    return PICA_ERR_BOUNDS;
  }
  if (base > cap || tmp.total_size > cap - base) {
    return PICA_ERR_BOUNDS;
  }
  tmp.art_off = 0;
  tmp.art_count = 0;
  *cat = tmp;
  /* The size accessors walk the real tables, so a header that lies about a
   * count fails here rather than at first use. */
  if (pica_vocab_bytes(cat) == 0 && tmp.vocab_count != 0) {
    return PICA_ERR_BOUNDS;
  }
  /* Release art (§7.5) sits between the string table and the record
   * section. Its position is arithmetic, not a header field: the header
   * stays 48 bytes, and an image with no gap carries no art. */
  {
    uint32_t sbytes = pica_strings_bytes(cat);
    uint32_t art_at;
    uint32_t gap;
    uint8_t b[4];
    uint32_t count;
    if (sbytes == 0u) {
      return PICA_ERR_BOUNDS; /* the string table does not parse */
    }
    art_at = tmp.strings_off + sbytes;
    if (art_at < tmp.strings_off || art_at > tmp.records_off) {
      return PICA_ERR_BOUNDS;
    }
    if (art_at == tmp.records_off) {
      cat->art_off = 0; /* no gap: an image without art, unchanged */
      cat->art_count = 0;
      return PICA_OK;
    }
    gap = tmp.records_off - art_at;
    if (gap < 4u) {
      return PICA_ERR_BOUNDS; /* a table needs its count prefix */
    }
    if (dev_read(cat, art_at, b, 4u, cat->total_size) != PICA_OK) {
      return PICA_ERR_BOUNDS;
    }
    count = rd32(b);
    if (count > (gap - 4u) / PICA_ART_ENTRY_SIZE) {
      return PICA_ERR_BOUNDS;
    }
    cat->art_off = art_at;
    cat->art_count = count;
  }
  return PICA_OK;
}

uint32_t pica_tags_len(const pica_cat_t *cat) {
  if (cat == 0) {
    return 0;
  }
  return ((uint32_t)cat->vocab_count + 7u) / 8u;
}

/* Walk a folded-name table (u16 count, then len-u8 + bytes) and return the
 * absolute offset and length of entry `want`. Table base is `tab_off`. */
static int folded_at(const pica_cat_t *cat, uint32_t tab_off, uint32_t count,
                     uint32_t want, uint32_t *off, uint32_t *len) {
  uint8_t b[3];
  uint32_t at;
  uint32_t i;
  uint32_t n;
  int rc;
  if (want >= count) {
    return PICA_ERR_BOUNDS;
  }
  rc = img_read(cat, tab_off, b, 2u);
  if (rc != PICA_OK) {
    return rc;
  }
  if (rd16(b) != (uint16_t)count) {
    return PICA_ERR_CRC;
  }
  at = tab_off + 2u;
  for (i = 0; i <= want; i++) {
    rc = img_read(cat, at, b, 1u);
    if (rc != PICA_OK) {
      return rc;
    }
    n = b[0];
    if (i == want) {
      *off = at + 1u;
      *len = n;
      return PICA_OK;
    }
    at += 1u + n;
  }
  return PICA_ERR_BOUNDS;
}

/* Total bytes of a folded-name table including its count prefix. */
static uint32_t folded_bytes(const pica_cat_t *cat, uint32_t tab_off) {
  uint8_t b[3];
  uint32_t count;
  uint32_t at;
  uint32_t i;
  if (img_read(cat, tab_off, b, 2u) != PICA_OK) {
    return 0;
  }
  count = rd16(b);
  at = tab_off + 2u;
  for (i = 0; i < count; i++) {
    if (img_read(cat, at, b, 1u) != PICA_OK) {
      return 0;
    }
    at += 1u + (uint32_t)b[0];
    if (at > cat->total_size) {
      return 0;
    }
  }
  return at - tab_off;
}

uint32_t pica_vocab_bytes(const pica_cat_t *cat) {
  if (cat == 0) {
    return 0;
  }
  return folded_bytes(cat, cat->vocab_off);
}

uint32_t pica_roles_bytes(const pica_cat_t *cat) {
  if (cat == 0) {
    return 0;
  }
  return folded_bytes(cat, cat->roles_off);
}

uint32_t pica_strings_bytes(const pica_cat_t *cat) {
  uint8_t b[4];
  uint32_t count;
  uint32_t at;
  uint32_t i;
  if (cat == 0) {
    return 0;
  }
  if (img_read(cat, cat->strings_off, b, 4u) != PICA_OK) {
    return 0;
  }
  count = rd32(b);
  if (count != cat->string_count) {
    return 0;
  }
  at = cat->strings_off + 4u;
  for (i = 0; i < count; i++) {
    uint8_t lb[2];
    if (img_read(cat, at, lb, 2u) != PICA_OK) {
      return 0;
    }
    at += 2u + rd16(lb);
    if (img_read(cat, at, lb, 2u) != PICA_OK) {
      return 0;
    }
    at += 2u + rd16(lb);
    if (at > cat->total_size) {
      return 0;
    }
  }
  return at - cat->strings_off;
}

uint32_t pica_art_bytes(const pica_cat_t *cat) {
  if (cat == 0) {
    return 0;
  }
  if (cat->art_off == 0u || cat->art_count == 0u) {
    return 0;
  }
  if (cat->art_off > cat->records_off) {
    return 0;
  }
  return cat->records_off - cat->art_off; /* table + payload area */
}

uint32_t pica_records_bytes(const pica_cat_t *cat) {
  if (cat == 0) {
    return 0;
  }
  if (cat->records_off > cat->total_size) {
    return 0;
  }
  return cat->total_size - cat->records_off;
}

/* Absolute offset and lengths of string `sid`'s canon and fold runs. */
static int string_runs(const pica_cat_t *cat, uint32_t sid, uint32_t *coff,
                       uint32_t *clen, uint32_t *foff, uint32_t *flen) {
  uint8_t b[4];
  uint32_t count;
  uint32_t at;
  uint32_t i;
  if (sid >= cat->string_count) {
    return PICA_ERR_BOUNDS;
  }
  if (img_read(cat, cat->strings_off, b, 4u) != PICA_OK) {
    return PICA_ERR_IO;
  }
  count = rd32(b);
  if (count != cat->string_count) {
    return PICA_ERR_CRC;
  }
  at = cat->strings_off + 4u;
  for (i = 0; i <= sid; i++) {
    uint8_t lb[2];
    uint32_t cl;
    uint32_t fl;
    if (img_read(cat, at, lb, 2u) != PICA_OK) {
      return PICA_ERR_IO;
    }
    cl = rd16(lb);
    if (i == sid) {
      *coff = at + 2u;
      *clen = cl;
      *foff = at + 2u + cl + 2u;
      if (img_read(cat, at + 2u + cl, lb, 2u) != PICA_OK) {
        return PICA_ERR_IO;
      }
      *flen = rd16(lb);
      return PICA_OK;
    }
    at += 2u + cl;
    if (img_read(cat, at, lb, 2u) != PICA_OK) {
      return PICA_ERR_IO;
    }
    fl = rd16(lb);
    at += 2u + fl;
  }
  return PICA_ERR_BOUNDS;
}

static int copy_out(const pica_cat_t *cat, uint32_t off, uint32_t len,
                    uint8_t *out, uint32_t cap, uint32_t *out_len) {
  int rc;
  if (out_len != 0) {
    *out_len = len;
  }
  if (cap == 0) {
    return (len == 0) ? PICA_OK : PICA_ERR_SMALL;
  }
  if (out == 0) {
    return PICA_ERR_ARG;
  }
  if (cap < len) {
    return PICA_ERR_SMALL;
  }
  rc = img_read(cat, off, out, len);
  return rc;
}

int pica_string_fold(const pica_cat_t *cat, uint32_t sid, uint8_t *out,
                     uint32_t cap, uint32_t *out_len) {
  uint32_t coff;
  uint32_t clen;
  uint32_t foff;
  uint32_t flen;
  int rc;
  if (cat == 0) {
    return PICA_ERR_ARG;
  }
  rc = string_runs(cat, sid, &coff, &clen, &foff, &flen);
  if (rc != PICA_OK) {
    return rc;
  }
  return copy_out(cat, foff, flen, out, cap, out_len);
}

int pica_string_canon(const pica_cat_t *cat, uint32_t sid, uint8_t *out,
                      uint32_t cap, uint32_t *out_len) {
  uint32_t coff;
  uint32_t clen;
  uint32_t foff;
  uint32_t flen;
  int rc;
  if (cat == 0) {
    return PICA_ERR_ARG;
  }
  rc = string_runs(cat, sid, &coff, &clen, &foff, &flen);
  if (rc != PICA_OK) {
    return rc;
  }
  return copy_out(cat, coff, clen, out, cap, out_len);
}

int pica_vocab_name(const pica_cat_t *cat, uint16_t v, uint8_t *out,
                    uint32_t cap, uint32_t *out_len) {
  uint32_t off;
  uint32_t len;
  int rc;
  if (cat == 0) {
    return PICA_ERR_ARG;
  }
  rc = folded_at(cat, cat->vocab_off, cat->vocab_count, v, &off, &len);
  if (rc != PICA_OK) {
    return rc;
  }
  return copy_out(cat, off, len, out, cap, out_len);
}

int pica_role_name(const pica_cat_t *cat, uint8_t r, uint8_t *out,
                   uint32_t cap, uint32_t *out_len) {
  uint32_t off;
  uint32_t len;
  int rc;
  if (cat == 0) {
    return PICA_ERR_ARG;
  }
  rc = folded_at(cat, cat->roles_off, cat->role_count, r, &off, &len);
  if (rc != PICA_OK) {
    return rc;
  }
  return copy_out(cat, off, len, out, cap, out_len);
}
