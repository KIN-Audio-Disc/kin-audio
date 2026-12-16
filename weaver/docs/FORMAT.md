# weaver image format — v1

Status: **frozen**. This is the contract for the bytes `weaver_save` writes and
`weaver_load` accepts. The code that must match it byte for byte:
`include/weaver/weaver.h` (constants, struct, status codes), `src/persist.c`
(the writer and the parser), `src/cursor.c` (the permutation the seed picks).
Change nothing here without a version bump and an owner sign-off.

## 1. What this image is, and what it is not

The queue is **64 slots of 6 bytes**, so the whole store is 384 bytes and a full
image is 400. An image is the queue and its playback settings — the set, the
position in it, repeat and the shuffle seed — in the smallest form that
round-trips: no padding (`include/weaver/weaver.h` pins
`sizeof(weaver_entry_t) == 6` at compile time), no strings, no catalog copy.

It carries **no catalog data**. A `(release_id, track_no)` pair is a pointer
into pica's catalog; resolving it to a title is pica's job, at draw time. That
is why an image is 400 bytes and not 400 kilobytes, and why a catalog re-pack
never invalidates a saved queue as long as the release and track numbers
survive.

It carries **no checksum**. Every field is validated against its own bounds
(§6), the image is a *settings* record rather than a golden artefact, and the
store it lives in already has an integrity story of its own (pica's header CRC
and the device's own flash check). A CRC here would add 4 bytes and a second
integrity model, and it would still not tell a caller *which* field rotted.

## 2. Header (16 bytes)

All multi-byte integers are **little-endian**, written and read byte by byte.
No struct is ever cast at the image.

| Off | Size | Field    | Value / meaning                                        |
|-----|------|----------|--------------------------------------------------------|
| 0   | 4    | magic    | `57 56 52 51` — ASCII `WVRQ`                           |
| 4   | 2    | version  | `1`. A reader accepts exactly its own version          |
| 6   | 2    | count    | entries that follow, `0 .. 64`                         |
| 8   | 2    | cursor   | playback position, `0 .. count-1`; must be `0` when `count == 0` |
| 10  | 1    | repeat   | `0` OFF, `1` ALL, `2` ONE                              |
| 11  | 1    | flags    | bit 0 = shuffle; every other bit must be `0`           |
| 12  | 4    | seed     | the shuffle seed (§4)                                  |
| 16  | …    | entries  | `count` × 6 bytes, in **load order**                   |

Whole-image size is `16 + 6 * count`, so `16` (empty) to `400` (full).

The image stores the seed and **not** the permutation: the permutation is a
pure function of `(seed, flags, count)` (§4), so storing it would be 64 more
bytes that could disagree with the seed. Cursor is a position in the
permutation, which is why it is stored while the permutation itself is not.

## 3. Entry (6 bytes)

| Off | Size | Field      | Meaning                              |
|-----|------|------------|--------------------------------------|
| 0   | 4    | release_id | pica `album_id` — the release        |
| 4   | 2    | track_no   | pica `track_no` — position in it     |

Two entries are distinguished by the pair, not by either half: a playlist may
name the same release twice and the same track number appears once per copy.
`track_no` is whatever pica stored (1-based in practice); the queue does not
renumber, renumbering is the packer's job.

### 3.1 The in-memory footprint

```
weaver_entry_t items[64]   384 B   (6 B × 64, pinned by static assert)
uint8_t        order[64]    64 B   the playback permutation (derived)
uint32_t       seed          4 B
uint16_t       count         2 B
uint16_t       cursor        2 B
uint8_t        repeat        1 B
uint8_t        flags         1 B
                          ------
weaver_queue_t             460 B   (pinned by static assert)
```

`items` and `order` are deliberately separate. `items` is what the image stores
and what an editor edits; `order` is what playback walks. Keeping both is what
makes the shuffle **idempotent** — enabling it twice with the same seed gives
the same order, and disabling it returns the load order without a second copy of
the set.

## 4. Order, repeat and the shuffle

`order[0..count)` is a permutation of `0..count-1` and `cursor` indexes it.
`weaver_current` is `items[order[cursor]]`.

- **shuffle OFF**: `order[i] = i`. The queue plays in load order.
- **shuffle ON**: Fisher-Yates from a caller-supplied seed:

  ```
  s = seed
  for i = count .. 2:
      s = s * 1664525 + 1013904223            (mod 2^32)
      j = (uint32_t)(((uint64_t)s * i) >> 32)  (Lemire: [0, i), no division)
      swap(order[i-1], order[j])
  ```

  The constants and the mapping are **part of this contract**, not an
  implementation detail: a different PRNG, or `% i` instead of the
  multiply-shift, would play a saved queue in a different order. The
  multiply-shift is used because `% i` is a division on a Cortex-M0 and is
  biased, and because 64-bit integer multiply is exact on every target — the
  host, the device and the website emulator agree, which is the only reason a
  saved seed is worth storing.

- The permutation depends on `(seed, flags, count)` and on nothing else — not
  on the current order, not on catalog order, not on a clock. Same inputs, same
  order, every time, on every target.

### 4.1 Repeat

| Mode | `weaver_next` at the last position | `weaver_prev` at position 0 |
|------|-----------------------------------|------------------------------|
| OFF (`0`)  | `WEAVER_END` — cursor does not move, `*out` is not written | same, the edge |
| ALL (`1`)  | wrap to position `0` | wrap to position `count-1` |
| ONE (`2`)  | stay: same entry, `WEAVER_OK` | stay: same entry, `WEAVER_OK` |

Shuffle is orthogonal to repeat: it decides *which* entry comes next, not
whether the walk wraps. Repeat ONE is not a lock — `weaver_seek` still moves the
cursor, and a caller that wants to skip in repeat-one changes the mode first.

## 5. Filling the queue from the catalog

`weaver_load_release` and `weaver_load_playlist` (`src/load_pica.c`) read the
catalog through **pica's public reader only** — `pica_record_at()` — and look at
three fields: `pica_cat_t::record_count`, `pica_rec_t::album_id` and
`pica_rec_t::track_no`. No frame is read, no string is resolved, no image byte
is decoded here. A second parser is how two readers of one format start to
disagree.

- `load_release(cat, release_id, q)`: every record with `album_id == release_id`.
- `load_playlist(cat, ids, n, q)`: the caller's release order, each release's
  tracks in track order; an id may appear twice; `n == 0` is `WEAVER_ERR_EMPTY`.
- Ordering: **track_no ascending**, stable (equal track numbers keep catalog
  order). The catalog is not assumed to be in track order; insertion sort per
  release block puts it right, in place, with no scratch array.
- Cost: `pica_record_at` is O(index), so a full scan is O(record_count²) —
  165 records once at load time, chosen over a heap and over a second parser.

Both loaders check the whole result **before** touching the queue: the count
pass runs first, so a refusal leaves the caller's queue exactly as it was.
Nothing is ever truncated silently: one track too many is `WEAVER_ERR_FULL`, not
a 64-entry prefix.

A successful load keeps repeat, shuffle and seed (clearing a queue is not a
settings reset) and returns the cursor to position 0.

## 6. Refusals

`weaver_load` checks in this order and reports the first failure:

| Check | Status |
|-------|--------|
| `q == NULL` or `in == NULL` | `WEAVER_ERR_ARG` |
| `len < 16` | `WEAVER_ERR_BOUNDS` |
| magic ≠ `WVRQ` | `WEAVER_ERR_MAGIC` |
| version ≠ 1 | `WEAVER_ERR_VERSION` |
| `count > 64` | `WEAVER_ERR_BOUNDS` |
| `len < 16 + 6*count` (truncated) | `WEAVER_ERR_BOUNDS` |
| an unknown flag bit | `WEAVER_ERR_BOUNDS` |
| repeat not `0/1/2` | `WEAVER_ERR_BOUNDS` |
| `cursor >= count`, or non-zero with `count == 0` | `WEAVER_ERR_BOUNDS` |

**On any refusal not one byte of the caller's queue is written.** The validation
pass reads only the buffer; the write pass runs only after every check has
passed, and it cannot fail. (The alternative — parse into a scratch queue and
assign it on success — is a `memcpy` call at `-O3`, which is an external
dependency a freestanding library does not take; `library-purity` enforces it.)

Bytes past `16 + 6*count` are ignored, so a caller may load from a larger buffer
without trimming it first.

`weaver_save` follows pica's art-accessor discipline, so a caller writes one
retry loop for both:

| Call | Result |
|------|--------|
| `out == NULL, cap == 0` | `WEAVER_OK`, `*needed` set, size query |
| `out == NULL, cap != 0` | `WEAVER_ERR_ARG` |
| `cap < needed` | `WEAVER_ERR_SMALL`, `*needed` set, not one image byte written |
| `cap >= needed` | `WEAVER_OK`, exactly `needed` bytes written, `*needed` set |

## 7. Mutations and the cursor

Every structural mutation (`append`, `insert_at`, `remove_at`, `move`, `clear`,
`load_*`, a shuffle or seed change) rebuilds `order` and then puts the cursor
back on the entry it was on, when that entry still exists. When it does not —
removed, or overwritten by a load — the cursor stays at its position and is
clamped into `0..count-1`, so it points at the successor. The cursor is never
stranded past the end and never silently jumps to an unrelated track.

A mutation either applies completely or refuses with a named status and changes
nothing: `append` on a full queue is `WEAVER_ERR_FULL` with the count unchanged,
`insert_at` past the end is `WEAVER_ERR_RANGE` with the queue untouched.

## 8. What would force a version bump

- Any change to the 16-byte header's field order, width or meaning.
- Any change to the 6-byte entry, including adding a field (use a new release
  identity in the catalog, not a wider entry: 6 bytes × 64 is the budget).
- Any change to the shuffle algorithm. A saved seed replaying a different order
  is a silent behaviour change, so it is a format change.
- Storing `order` instead of the seed.

Adding a status code is not a bump. Adding a validation rule for bytes that v1
writers never emit is not a bump (no valid image changes meaning).
