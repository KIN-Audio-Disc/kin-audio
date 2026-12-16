/* weaver.h — the firmware playback queue.
 *
 * A fixed-capacity list of (release_id, track_no) entries with a playback
 * cursor, repeat modes, a deterministic shuffle and a versioned save/load
 * image. Frozen wire: weaver/docs/FORMAT.md.
 *
 * Integer-only, allocation-free, clock-free and RNG-free: every byte lives in
 * the caller's weaver_queue_t (460 bytes, static assert at the bottom), every
 * random choice comes from a caller-supplied seed consumed by weaver's own
 * 32-bit LCG, and every refusal writes nothing. Nothing here knows what a
 * leafOS screen is; the catalog is read through pica's public reader only
 * (weaver_load_release / weaver_load_playlist, src/load_pica.c).
 */
#ifndef WEAVER_WEAVER_H
#define WEAVER_WEAVER_H

#include <stddef.h>
#include <stdint.h>

/* pica's reader contract — the ONE catalog parser weaver uses. pica is a
 * sibling engine in kin-engines; this is the relative include path, never a
 * copy of the header and never a second parser. */
#include "pica/pica.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- geometry (fixed at compile time; no heap is ever asked for) ---- */

/* Entries in the queue. 64 tracks is a release plus a queue's worth of
 * look-ahead: 64 * 6 = 384 bytes, the whole store. */
#define WEAVER_CAPACITY ((uint16_t)64)

/* Bytes per entry on the wire and in the struct. */
#define WEAVER_ENTRY_BYTES ((uint32_t)6)

/* ---- status codes: every op returns one of these, never a bare bool ---- */

#define WEAVER_OK          (0)
#define WEAVER_ERR_ARG     (-1)  /* NULL pointer / bad mode value            */
#define WEAVER_ERR_FULL    (-2)  /* the queue is at WEAVER_CAPACITY          */
#define WEAVER_ERR_EMPTY   (-3)  /* nothing to operate on                    */
#define WEAVER_ERR_RANGE   (-4)  /* index outside 0..count                   */
#define WEAVER_ERR_SMALL   (-5)  /* buffer too small; the size was reported   */
#define WEAVER_ERR_MAGIC   (-6)  /* the image is not a weaver image          */
#define WEAVER_ERR_VERSION (-7)  /* the image is a version this build refuses */
#define WEAVER_ERR_BOUNDS  (-8)  /* count/cursor/mode/len disagree with the
                                    image header, or a pica read ran out     */
#define WEAVER_ERR_MISSING (-9)  /* no catalog record for that release id     */
#define WEAVER_ERR_IO     (-10)  /* the catalog device refused a read        */
#define WEAVER_END        (-11)  /* repeat OFF and the cursor is at the edge;
                                    nothing was written and nothing moved    */

/* ---- repeat modes ---- */

#define WEAVER_REPEAT_OFF ((uint8_t)0) /* stop at the last entry            */
#define WEAVER_REPEAT_ALL ((uint8_t)1) /* wrap to the first                 */
#define WEAVER_REPEAT_ONE ((uint8_t)2) /* next/prev stay on this entry      */

/* ---- save-image constants (authority: docs/FORMAT.md §2) ---- */

#define WEAVER_MAGIC0 ((uint8_t)'W')
#define WEAVER_MAGIC1 ((uint8_t)'V')
#define WEAVER_MAGIC2 ((uint8_t)'R')
#define WEAVER_MAGIC3 ((uint8_t)'Q')
#define WEAVER_VERSION ((uint16_t)1)
#define WEAVER_HEADER_SIZE ((uint32_t)16)
#define WEAVER_FLAG_SHUFFLE ((uint8_t)0x01)

/* ---- the entry ---- */

/* 6 bytes, exactly: release_id u32 LE then track_no u16 LE. Packed so the
 * struct and the wire agree byte for byte and 64 entries cost 384 bytes, not
 * 512 — the padding an unpacked {u32,u16} would cost is a quarter of the
 * store. Assignments go through the members; the image is still written and
 * read field by field (src/persist.c), never by casting a struct at it. */
#if defined(__GNUC__) || defined(__clang__)
#define WEAVER_PACKED __attribute__((packed))
#else
#error "weaver needs a compiler with __attribute__((packed)): the 6-byte entry is the contract"
#endif

typedef struct weaver_entry {
  uint32_t release_id;
  uint16_t track_no;
} WEAVER_PACKED weaver_entry_t;

/* ---- the queue ----
 *
 *   items[0..count)  the loaded set, in load order (what the image stores)
 *   order[0..count)  a permutation of 0..count-1: the playback order.
 *                    Identity when shuffle is off; a seed-determined
 *                    Fisher-Yates permutation when it is on.
 *   cursor           an index into `order`, never into `items`.
 *
 * The split is what makes shuffle idempotent: the permutation is a pure
 * function of (seed, count), so enabling shuffle twice with the same seed
 * replays the same order, and disabling it returns the load order. */
typedef struct weaver_queue {
  weaver_entry_t items[WEAVER_CAPACITY];
  uint8_t order[WEAVER_CAPACITY];
  uint32_t seed;
  uint16_t count;
  uint16_t cursor;
  uint8_t repeat;
  uint8_t flags;
} weaver_queue_t;

/* ---- lifecycle and mutation ----
 *
 * Every mutation that changes the entry set leaves the cursor on the entry it
 * was on when that entry still exists (the current track keeps playing);
 * when the current entry was removed or moved away, the cursor stays at its
 * position, clamped into 0..count-1. A mutation either applies completely or
 * refuses with a named status and changes nothing. */

/* Zero the queue, keep `seed`, set repeat OFF and shuffle OFF. */
void weaver_init(weaver_queue_t *q, uint32_t seed);

/* Drop every entry, cursor to 0. repeat, shuffle and seed are kept: clearing
 * a queue is not a settings reset. */
void weaver_clear(weaver_queue_t *q);

/* Entries loaded (0 for a NULL queue). */
uint16_t weaver_count(const weaver_queue_t *q);

/* Append at the end. WEAVER_ERR_FULL when count == WEAVER_CAPACITY; the queue
 * is then unchanged, entry count included. Never silently truncates. */
int weaver_append(weaver_queue_t *q, uint32_t release_id, uint16_t track_no);

/* Insert at `index` (0..count; index == count is an append). WEAVER_ERR_RANGE
 * past the end, WEAVER_ERR_FULL at capacity. */
int weaver_insert_at(weaver_queue_t *q, uint16_t index, uint32_t release_id,
                     uint16_t track_no);

/* Remove `index` (0..count-1); the rest keep their relative order.
 * WEAVER_ERR_EMPTY on an empty queue, WEAVER_ERR_RANGE past the end. */
int weaver_remove_at(weaver_queue_t *q, uint16_t index);

/* Move the entry at `from` to position `to`; the set is preserved exactly
 * (nothing lost, nothing duplicated). Both indexes are into `items`. */
int weaver_move(weaver_queue_t *q, uint16_t from, uint16_t to);

/* The entry at load-order `index` (what the image stores and what an editor
 * edits). WEAVER_ERR_RANGE when index >= count. */
int weaver_at(const weaver_queue_t *q, uint16_t index, weaver_entry_t *out);

/* The entry at playback-position `play_index` (index into `order`). */
int weaver_play_at(const weaver_queue_t *q, uint16_t play_index,
                   weaver_entry_t *out);

/* ---- cursor ---- */

/* Point the cursor at playback position `index` (0..count-1). */
int weaver_seek(weaver_queue_t *q, uint16_t index);

/* The entry under the cursor. WEAVER_ERR_EMPTY on an empty queue. */
int weaver_current(const weaver_queue_t *q, weaver_entry_t *out);

/* Advance / retreat one playback position and write the new current entry.
 *
 *   repeat OFF        at the last (first) entry: WEAVER_END — the cursor does
 *                     not move and `out` is not written.
 *   repeat ALL        wrap to the opposite end.
 *   repeat ONE        stay on the same entry (WEAVER_OK, same entry). One
 *                     repeat mode cannot both repeat and skip: a caller that
 *                     wants to skip changes the mode or seeks.
 *
 * Shuffle is orthogonal: it decides the order next/prev walk, not the wrap. */
int weaver_next(weaver_queue_t *q, weaver_entry_t *out);
int weaver_prev(weaver_queue_t *q, weaver_entry_t *out);

/* ---- modes ---- */

uint8_t weaver_repeat(const weaver_queue_t *q);
int weaver_set_repeat(weaver_queue_t *q, uint8_t mode); /* OFF/ALL/ONE only */

int weaver_shuffle(const weaver_queue_t *q); /* 1 when shuffle is on */
int weaver_set_shuffle(weaver_queue_t *q, int on);

uint32_t weaver_seed(const weaver_queue_t *q);

/* A new seed re-derives the permutation; the current entry keeps playing and
 * the same seed always yields the same order for the same set. */
int weaver_set_seed(weaver_queue_t *q, uint32_t seed);

/* ---- persistence (authority: docs/FORMAT.md) ----
 *
 * The image is 16 header bytes plus count * 6 entry bytes, little-endian,
 * entries in load order. Round trip: save, then load, then save again is
 * byte-identical. */

/* Bytes an image of this queue needs (0 for a NULL queue). */
uint32_t weaver_image_size(const weaver_queue_t *q);

/* Write the image into `out` (cap `cap`) and report the needed size in
 * `*needed` (when `needed` is non-NULL) — the same discipline as pica's art
 * accessor:
 *   PICA-style query   out == NULL && cap == 0: WEAVER_OK, *needed set, no
 *                      byte written.
 *   WEAVER_ERR_SMALL   cap < needed: *needed and this call's answer are
 *                      written, and not one image byte.
 *   WEAVER_ERR_ARG     NULL queue, or out == NULL with cap != 0. */
int weaver_save(const weaver_queue_t *q, uint8_t *out, uint32_t cap,
                uint32_t *needed);

/* Parse an image. Validates magic, version, count (<= WEAVER_CAPACITY), length
 * (>= the count's image), cursor, repeat and flags. ANY mismatch is a refusal
 * and NOT ONE BYTE of `q` is written: parsing happens in a local queue that is
 * assigned only on success. Trailing bytes past the image are ignored, so a
 * caller may load from a larger buffer. */
int weaver_load(weaver_queue_t *q, const uint8_t *in, uint32_t len);

/* ---- pica-backed loaders ----
 *
 * Both REPLACE the queue contents (repeat, shuffle and seed are kept; the
 * cursor returns to position 0) and both refuse rather than truncate:
 *
 *   WEAVER_ERR_MISSING  a release id with no record in the catalog
 *   WEAVER_ERR_FULL     more matching tracks than WEAVER_CAPACITY
 *   WEAVER_ERR_IO       the catalog's block device refused a read
 *   WEAVER_ERR_BOUNDS   the catalog's own bounds rejected a record
 *
 * On refusal the queue is exactly what it was. Neither function parses the
 * image itself: both read the catalog through pica's public reader
 * (pica_record_at) and look at album_id and track_no only. */

/* Load every catalog record whose album_id == release_id, sorted by track_no
 * (catalog order for equal track numbers). */
int weaver_load_release(const pica_cat_t *cat, uint32_t release_id,
                        weaver_queue_t *q);

/* Load `n` release ids in the caller's order; inside each release, records
 * sorted by track_no. A playlist may name the same release twice. An empty
 * playlist (n == 0) is WEAVER_ERR_EMPTY. */
int weaver_load_playlist(const pica_cat_t *cat, const uint32_t *release_ids,
                         uint16_t n, weaver_queue_t *q);

/* ---- engine-internal (not part of the consumer contract) ----
 *
 * Defined in src/cursor.c, called from src/queue.c and src/persist.c after the
 * entry set changed: rebuild `order` from (seed, flags, count) and put the
 * cursor back on `keep` when had_current, else clamp it into 0..count-1. It
 * lives here so the three translation units share one declaration and the
 * compiler type-checks every call. */
void weaver__settle(weaver_queue_t *q, int had_current,
                    const weaver_entry_t *keep);

/* ---- pinned geometry ----
 *
 * Compile-time, not a comment: the 6-byte entry, the 384-byte store and the
 * 460-byte queue are contract. A port that pads the entry fails to build. */
#if defined(__cplusplus)
#define WEAVER_PIN(cond, msg) static_assert(cond, msg)
#else
#define WEAVER_PIN(cond, msg) _Static_assert(cond, msg)
#endif

WEAVER_PIN(sizeof(weaver_entry_t) == 6, "weaver: an entry is 6 bytes (docs/FORMAT.md §3)");
WEAVER_PIN(sizeof(((weaver_queue_t *)0)->items) == 64u * 6u,
           "weaver: 64 entries are 384 bytes (docs/FORMAT.md §3)");
WEAVER_PIN(sizeof(weaver_queue_t) == 460,
           "weaver: the whole queue is 460 bytes (docs/FORMAT.md §3)");

#ifdef __cplusplus
}
#endif

#endif /* WEAVER_WEAVER_H */
