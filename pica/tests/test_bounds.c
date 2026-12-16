/* test_bounds.c — regression for u32 offset addition near UINT32_MAX.
 *
 * A bounded block-device vtable reports a UINT32_MAX capacity but maps only
 * two small windows: [0,0x100) and [0xFFFFFF00,0x100000000). Any read whose
 * address+length wraps out of the u32 address space is refused by the device.
 * With the old `off + len > limit` checks the reader computed a small wrapped
 * address and let the vtable serve it; the checks must refuse before the read.
 */
#include <stdio.h>
#include <string.h>

#include "pica/pica.h"

#define LOW_WIN 0x100u
#define HIGH_BASE 0xFFFFFF00u
#define HIGH_LEN 0x100u

typedef struct {
  uint32_t calls;
  uint32_t last_addr;
  uint32_t last_len;
  uint8_t low[LOW_WIN];
  uint8_t high[HIGH_LEN];
} dev_t;

static dev_t g_dev;

static int bounded_read(void *ctx, uint32_t addr, uint8_t *out, uint32_t len) {
  dev_t *d = (dev_t *)ctx;
  d->calls++;
  d->last_addr = addr;
  d->last_len = len;
  if (len == 0u) {
    return 0;
  }
  if (addr > 0xFFFFFFFFu - len) {
    return -1; /* the request itself wraps the address space */
  }
  if (addr < LOW_WIN) {
    if (addr + len > LOW_WIN) {
      return -1;
    }
    memcpy(out, d->low + addr, len);
    return 0;
  }
  if (addr >= HIGH_BASE) {
    uint32_t at = addr - HIGH_BASE;
    if (at + len > HIGH_LEN) {
      return -1;
    }
    memcpy(out, d->high + at, len);
    return 0;
  }
  return -1; /* unmapped */
}

static uint32_t bounded_capacity(void *ctx) {
  (void)ctx;
  return 0xFFFFFFFFu;
}

static uint32_t bounded_erase_size(void *ctx) {
  (void)ctx;
  return 0x1000u;
}

static int bounded_write(void *ctx, uint32_t addr, const uint8_t *in,
                         uint32_t len) {
  (void)ctx;
  (void)addr;
  (void)in;
  (void)len;
  return -1;
}

static int bounded_erase(void *ctx, uint32_t addr, uint32_t len) {
  (void)ctx;
  (void)addr;
  (void)len;
  return -1;
}

static const pica_io_t g_io = {bounded_read, bounded_write, bounded_erase,
                               bounded_capacity, bounded_erase_size, &g_dev};

static int g_fail;

#define CHECK(cond, msg)                                                    \
  do {                                                                      \
    if (!(cond)) {                                                          \
      g_fail++;                                                             \
      printf("FAIL %s:%d: %s: %s\n", __FILE__, __LINE__, (msg), #cond);     \
    }                                                                       \
  } while (0)

static pica_cat_t make_cat(uint32_t base, uint32_t total, uint32_t vocab_off) {
  pica_cat_t cat;
  memset(&cat, 0, sizeof(cat));
  cat.io = g_io;
  cat.base = base;
  cat.total_size = total;
  cat.vocab_off = vocab_off;
  return cat;
}

int main(void) {
  pica_cat_t cat;
  pica_rec_t rec;
  pica_frame_t frame;
  uint16_t w, h, fmt;
  uint8_t out[16];
  uint32_t calls;

  memset(&g_dev, 0, sizeof(g_dev));

  /* The vtable really maps both windows: a small read in the low window
   * succeeds and returns a two-byte folded-name table with zero entries. */
  cat = make_cat(0u, 0xFFFFFFFFu, 0x20u);
  CHECK(pica_vocab_bytes(&cat) == 2u, "bounds: low-window read is mapped");
  CHECK(g_dev.calls == 1u && g_dev.last_addr == 0x20u &&
            g_dev.last_len == 2u,
        "bounds: baseline read went through the vtable");

  /* catalog.c dev_read limit wrap: off=0xFFFFFFFE, len=2 wraps to 0.
   * The old check let the wrapped address be served (size 2); the subtraction
   * form refuses it before calling read. */
  cat = make_cat(0u, 0xFFFFFFFFu, 0xFFFFFFFEu);
  calls = g_dev.calls;
  CHECK(pica_vocab_bytes(&cat) == 0u,
        "bounds: catalog image limit refuses a wrapping off+len");
  CHECK(g_dev.calls == calls,
        "bounds: catalog image limit refuses before touching the device");

  /* catalog.c dev_read cap wrap: base+off itself wraps to 0 even though off
   * is inside the (maximal) image limit. */
  cat = make_cat(1u, 0xFFFFFFFFu, 0xFFFFFFFFu);
  calls = g_dev.calls;
  CHECK(pica_vocab_bytes(&cat) == 0u,
        "bounds: catalog device cap refuses a wrapping base+off");
  CHECK(g_dev.calls == calls,
        "bounds: catalog device cap refuses before touching the device");

  /* reader.c img_read: pica_frame_at reads a 4-byte header at a near-max
   * frames offset; the wrapped address must not be parsed as a frame. */
  cat = make_cat(0u, 0xFFFFFFFFu, 0x20u);
  memset(&rec, 0, sizeof(rec));
  rec.frame_count = 1u;
  rec.frames_off = 0xFFFFFFFEu;
  calls = g_dev.calls;
  CHECK(pica_frame_at(&cat, &rec, 0u, &frame) == PICA_ERR_BOUNDS,
        "bounds: reader refuses a wrapping frame header read");
  CHECK(g_dev.calls == calls,
        "bounds: reader frame header refusal is before the device call");

  /* reader.c pica_frame_bytes: payload_off + at wraps to 2 even though at is
   * inside the frame, so the accessor must refuse it. */
  cat = make_cat(0u, 0xFFFFFFFFu, 0x20u);
  frame.id = PICA_FRAME_ARTIST;
  frame.size = 0xFFF0u;
  frame.payload_off = 0xFFFFFFFEu;
  calls = g_dev.calls;
  CHECK(pica_frame_bytes(&cat, &frame, 4u, out, 4u) == PICA_ERR_BOUNDS,
        "bounds: reader refuses a wrapping payload_off+at");
  CHECK(g_dev.calls == calls,
        "bounds: reader payload refusal is before the device call");

  /* art.c art_read: an art table placed at 0xFFFFFFFE cannot even read its
   * count prefix without wrapping; the failure is BOUNDS, not IO. */
  cat = make_cat(0u, 0xFFFFFFFFu, 0x20u);
  cat.art_off = 0xFFFFFFFEu;
  cat.art_count = 1u;
  cat.records_off = 0xFFFFFFFFu;
  calls = g_dev.calls;
  CHECK(pica_release_art_at(&cat, 7u, PICA_ART_MEDALLION, out, 4u, &w, &h,
                            &fmt) == PICA_ERR_BOUNDS,
        "bounds: art refuses a wrapping table read");
  CHECK(g_dev.calls == calls,
        "bounds: art refusal is before the device call");

  if (g_fail != 0) {
    printf("FAILURES: %d (gate pica-bounds)\n", g_fail);
    return 1;
  }
  printf("OK pica-bounds\n");
  return 0;
}
