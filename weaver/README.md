# weaver — the firmware playback queue

> The weaver bird knots a nest out of grass; this one knots the queue out of
> `(release_id, track_no)` pairs. Owned in kin-engines; `leafos`, the firmware
> and the website emulator are clients, never owners.

Integer-only, allocation-free, clock-free and RNG-free: no heap, no float, no
`rand`, no time read. The whole queue is one 460-byte struct the caller owns,
and the shuffle is a seed the caller supplies.

## What is in here

| Path | Role |
|---|---|
| `docs/FORMAT.md` | **the frozen wire** — the v1 save image, the repeat/shuffle semantics, the refusal table |
| `include/weaver/weaver.h` | the contract: the 6-byte entry, the 460-byte queue, the status codes, every function |
| `src/queue.c` | the store and its mutations: `append`, `insert_at`, `remove_at`, `move`, `at`, `play_at` |
| `src/cursor.c` | the playback permutation, the cursor, repeat modes, the seed-driven shuffle |
| `src/persist.c` | the versioned save/load image over a caller buffer |
| `src/load_pica.c` | the pica-backed loaders: a release, or a playlist of release ids |
| `tests/` | `test_queue`, `test_cursor`, `test_persist`, `test_load_pica`, `library-purity` |

An entry is 6 bytes (a `u32` release id and a `u16` track number, packed, pinned
by a static assert) and capacity is 64 at compile time, so the store is 384
bytes and a full save image is 400. A `(release_id, track_no)` pair is a pointer
into pica's catalog — nothing here copies a title, a frame or a cover. The image
carries no checksum; `docs/FORMAT.md` §1 says why, and §8 says what would force
a version bump.

## The contract, in one screen

```c
weaver_queue_t q;
weaver_init(&q, seed);
weaver_load_release(&cat, 7u, &q);      /* or weaver_load_playlist(&cat, ids, n, &q) */
weaver_set_repeat(&q, WEAVER_REPEAT_ALL);
weaver_set_shuffle(&q, 1);

weaver_entry_t now;
weaver_current(&q, &now);               /* what the player should be playing */
while (weaver_next(&q, &now) == WEAVER_OK) { /* ... */ }

uint32_t need = 0;
weaver_save(&q, buf, sizeof buf, &need); /* need = 16 + 6 * count */
```

Every function returns a named status (`WEAVER_OK`, `WEAVER_ERR_FULL`,
`WEAVER_END`, …), never a bare boolean, and every operation that can refuse
refuses as a whole: an `append` on a full queue is `WEAVER_ERR_FULL` with the
entry count unchanged, a `load` that does not fit is `WEAVER_ERR_FULL` with the
queue exactly as it was. Nothing is truncated silently anywhere.

### Cursor semantics

`cursor` is a position in the playback permutation, not in the load order, and
the four modes are the whole model:

| Mode | at the end | at the start |
|---|---|---|
| repeat OFF | `WEAVER_END`, cursor parked, `*out` untouched | same |
| repeat ALL | wraps to the first playback position | wraps to the last |
| repeat ONE | stays: same entry, `WEAVER_OK` | stays |

Shuffle decides *which* entry is next, never whether the walk wraps. It is a
permutation of exactly the loaded set — nothing lost, nothing duplicated — and
it is a pure function of `(seed, count)`: the same seed yields the same order
twice, on the same queue and on a fresh one. `docs/FORMAT.md` §4 pins the LCG
constants and the multiply-shift mapping, because a saved seed replaying a
different order would be a silent behaviour change.

### Where the catalog comes from

`src/load_pica.c` calls **one** pica function, `pica_record_at()`, and reads
`record_count`, `album_id` and `track_no`. No frame, no string, no image byte is
decoded here: pica is the only parser in this pairing, and the header is
included by its relative path (`#include "pica/pica.h"`), never copied. Records
whose `album_id` matches are collected and sorted by `track_no`; a playlist is
the caller's release order with each release sorted inside it.

A load stages the new set in a local 460-byte queue and commits it field by
field only after the fill succeeds. That is the price of the promise the header
makes: a device that stops answering part-way through the fill returns
`WEAVER_ERR_IO` with the caller's queue **exactly as it was**, not emptied. (The
count pass proves the load fits; it cannot prove the second pass's reads
succeed.) The commit is an element loop, not `*dst = *src`, because a struct
assignment is a `memcpy` call at `-O3` and `library-purity` fails on it.

## Build

```bash
cd kin-engines/weaver
cmake --preset host-debug && cmake --build --preset host-debug
ctest --preset host-debug
```

The sibling `pica` tree is compiled from `../pica/src` (see `WEAVER_PICA_DIR` in
`CMakeLists.txt`); no file in it is edited, and pinning this repository pins
both engines together. `host-release` builds the same suite at `-O3`, which is
where the purity gate earns its keep: at `-O3` the optimiser will happily turn a
struct assignment into a `memcpy` call, and `library-purity` fails the build if
it does.

## Purity

`library-purity` (`ctest`, both presets) inspects `libweaver.a` rather than
trusting the flags, because a heap/RNG/clock call is a *link* fact:

1. every undefined symbol must be defined by `libweaver.a`, by `pica_*` (its own
   archive, and pica has its own `library-purity` gate), or be sanitizer
   instrumentation;
2. a named deny-list — `malloc`/`calloc`/`free`, `rand`/`random`/`drand48`,
   `time`/`clock`/`clock_gettime`, the libm set, `printf`/`puts`/`FILE` —,
   plus a second list for the C string routines (`memcpy`/`memmove`/`memset`/
   `memcmp`/`memchr`/`strlen`/`strcmp`), which a freestanding build has no libc
   to resolve; that list is what caught `src/persist.c`'s struct assignment at
   `-O3` and is why the loader separates validation from writing;
3. a source scan rejects `float`/`double` outside comments in `src/` and
   `include/`, which `-Werror=float-conversion` cannot see.

The script is generated into the binary dir at configure time (the contract's
file list is closed), the kestrel pattern.

## What this library does not own

- **The catalog format.** That is pica's, wire-frozen in
  `pica/docs/CATALOG.md`; weaver never edits it and never re-parses it.
- **What a queue is for.** Screens, gestures, artwork and audio belong to
  leafOS and the engines; weaver answers "which release and track now", "what is
  next under these modes", and "do these 400 bytes come back the same".
- **Where the seed comes from.** A clock read and an entropy source are the
  caller's business — this library has neither.
