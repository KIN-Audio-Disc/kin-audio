> **Boundary:** this file owns the pica AUDIO frame and asset-id rule. The device playback split and state machine are canonical in `site/docs/AUDIO_PLAYBACK_STATE.md`; this page is not the player authority.

# CATALOG — the pica catalogue spec (format v3)

Status: **frozen**, amended four times — §10 (the THUMB frame is gone;
release art replaced it), §11 (the AUDIO frame is added), §11.1 (the
breaking v3 amendment: one 12-byte `AUDIO` frame carries the full decoder
parameter set, the header wire `version` is **3**, project `pica` 3.0.0,
and v2 packs are refused). This document is the wire contract for the v3
packed catalog (fixed core + skippable ID3-style frames). The C reader
(`include/pica/pica.h`, `src/catalog.c`, `src/reader.c`, `src/art.c`,
`src/audio.c`) and the host tooling (`tools/rust`: the `picapack` packer and
the `picauthor` JSONL authoring path) match it byte for byte. Change nothing here without a format-version bump and an
owner sign-off — the changes are recorded in §10, §11 and §11.1. The wire
header's `version` is `3`; v3 readers accept v3 only and refuse v2 packs
with `PICA_ERR_VERSION` (§11.1).

Implements `catalog/docs/RELEASE_SONG.md` §9 (v3: fixed core plus
skippable frames, ID3-derived).

## What this document is

This file was originally the frozen v2 format reference, renamed in place by `git mv`,
so its history is this file's history. It is now the **single authority** for
the pica catalogue. It absorbed four documents that were each authoritative
for one slice of the same subject:

| Absorbed | Was authoritative for | Now |
|---|---|---|
| `docs/SEEDING.md` | the authoring master and the seeding recipe | §12 |
| `docs/ART.md` | release art: geometry, pipeline, cost | §13 |
| `docs/AUDIO.md` | the `AUDIO` frame: fields, units, refusals | §14 |
| `docs/AUDIO-ASSETS.md` | the audio bytes, the id rule, the manifest | §15 |

Those four files are now pointers to this one. **Nothing was deleted**: a
pointer stub is a redirection, and each absorbed section below states the
`file:line` range of the document it came from, measured against revision
`2ee239e` (the last commit that carried the split docs), so a reader can
check the move instead of trusting it.

`docs/BUDGET.md` is **not** absorbed: it answers a different question — where
the catalog lives and why the flashing tool's window is not a design input —
and it remains its own document, referenced from §7.3, §9 and §13.6.

**The seam, in one sentence:** authoring ends at
`fixtures/catalog.seed.jsonl` and consumption begins at
`fixtures/catalog.seed.pack`, so every claim about the master belongs left of
that seam (§12) and every claim about the image belongs right of it
(§0–§11, §13–§16). No document in this repository had ever stated it, which
is why the two halves drifted against each other twice.

## Measurements — the shipped image, live

One block. These are the only figures this document permits for the shipped
image; they were measured from this tree (§12.8 and §13.6 give the two
commands that reproduce the section table, and `shasum -a 256` the digest).
`tools/rust/tests/test_pack.rs` (`committed_docs_pin_the_shipped_image`) rejects
every retired figure and requires these.

```
fixtures/catalog.seed.pack        676,908 B
sha256 (the pack)                 a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b
records                           10
releases with art                 10   (10 MEDALLIONs + 10 TILEs = 20 artefacts)
header                            48 B
vocabulary                        209 B  (23 entries)
roles                             18 B   (2 roles: PRODUCER, WRITER)
strings                           1,519 B (49 entries)
art section                       673,964 B (table 364 + 673,600 B of pixels)
records + frames                  1,150 B (of which AUDIO is 160 B = 10 x 16 B)
total                             676,908 B
storage budget (DEFAULT_BUDGET)   8,388,608 B — a policy cap, not a medium
inline window (APP_MAX_SIZE)      1,179,648 B -> 502,740 B (42.6%) free
vendored audio                    56.7 MB (56,683,742 B), 10 files, key audio/<sha256>.mp3
audio bytes inside the image      0 B — 16 B per record names the id
                                   (AUDIO 12 payload + 4 header) and nothing else
```

## 0. Conventions

- All multi-byte integers are **little-endian**, read and written byte by
  byte. No struct is ever cast over the image.
- `u8` / `u16` / `u32` are unsigned 8/16/32-bit integers.
- A `sid` is a string-table index (`u32`, zero-based).
- Offsets are absolute byte offsets from the start of the image (the reader
  adds its configured `base` for the block device).
- Strings: canonical UTF-8 bytes plus an ASCII fold (fold bytes are all in
  `0x20..0x7E`; every non-empty canon has a non-empty fold).

## 1. Image layout

```
header            (48 bytes, §2)
vocabulary table  (§3)
credit-role table (§4)
string table      (§5)
release art       (§7.5 — table + payload area; absent when no release
                  carries art)
record section    (per record: 36-byte fixed core + frames, §6–§7)
```

Section offsets and the total size live in the header. Sections appear in the
order above, contiguously, starting right after the header. The art section
is the one section with no header field of its own: it starts where the
string table ends and ends where the record section starts, so an image with
no art has `records_off == strings_off + strings_bytes` and needs no fourth
offset (§7.5, §10).

## 2. Header (48 bytes)

| Off | Size | Field          | Value / meaning                                  |
|-----|------|----------------|--------------------------------------------------|
| 0   | 4    | magic          | `50 49 43 41` — ASCII `PICA`                    |
| 4   | 2    | version        | `3` — v3 readers accept v3 only and refuse v2 (this library reads v3; old v2 packs fail with `PICA_ERR_VERSION`) |
| 6   | 2    | header_size    | `48`                                             |
| 8   | 2    | vocab_count    | number of controlled-vocabulary entries          |
| 10  | 2    | role_count     | number of credit roles (ships as 2)              |
| 12  | 4    | string_count   | number of string-table entries                   |
| 16  | 4    | record_count   | number of records                                |
| 20  | 4    | vocab_off      | offset of vocabulary table (= 48)                |
| 24  | 4    | roles_off      | offset of credit-role table                      |
| 28  | 4    | strings_off    | offset of string table                           |
| 32  | 4    | records_off    | offset of record section                         |
| 36  | 4    | total_size     | whole image size in bytes                        |
| 40  | 2    | flags          | `0` (reserved, must be zero)                     |
| 42  | 2    | reserved       | `0`                                              |
| 44  | 4    | header_crc     | CRC32 (IEEE, poly `0xEDB88320`, init `0xFFFFFFFF`, xor-out `0xFFFFFFFF`) over header bytes `[0, 44)` |

The header is **still 48 bytes** after the art amendment: art needed no new
field, because its section is located arithmetically (§7.5). `flags` and
`reserved` stay zero, so a reader can validate the header exactly as before.

## 3. Vocabulary table

```
count u16  (= header.vocab_count)
per entry: len u8, bytes[len]   (folded ASCII tag name)
```

The controlled tag list (C2). A record's `TAGS` frame carries a bitmask of
`ceil(vocab_count / 8)` bytes, bit `i` = vocabulary entry `i`, bit 0 of byte
0 = entry 0.

## 4. Credit-role table

```
count u16  (= header.role_count)
per entry: len u8, bytes[len]   (folded ASCII role name)
```

Ships as `0 = PRODUCER`, `1 = WRITER` (C4's narrow set). `CREDIT` frames carry
the numeric role; the table is the human-readable registry.

## 5. String table

```
count u32  (= header.string_count)
per entry: canon_len u16, canon[canon_len] (canonical UTF-8),
           fold_len  u16, fold[fold_len]   (ASCII fold)
```

Entry order is deterministic: first use in (record id order, field order),
which the packer defines exactly. Record ids in the pack are strictly
increasing.

## 6. Fixed core (36 bytes per record)

| Off | Size | Field       | Meaning                                            |
|-----|------|-------------|----------------------------------------------------|
| 0   | 4    | id          | record (recording) id, strictly increasing         |
| 4   | 4    | title_sid   | title string                                       |
| 8   | 4    | line_sid    | display line string (artist line)                  |
| 12  | 2    | track_no    | position within the release                        |
| 14  | 4    | duration_s  | duration in whole seconds (0 = unknown/absent is refused by the packer: every track has a duration) |
| 18  | 4    | album_id    | release id this track belongs to                   |
| 22  | 4    | artist_id   | primary artist id (foreign key, not a string)      |
| 26  | 4    | art_asset   | art asset id (content-addressed id, `0` = none)    |
| 30  | 4    | audio_asset | audio asset id (`0` = none)                        |
| 34  | 2    | frame_count | number of frames that follow the core              |

What every row draw needs, nothing more. Everything else is a frame.

`art_asset` stays `0` in every image this packer produces: art is a RELEASE
attribute (§7.5), and a record referencing art would make the art bill scale
with the track count. `audio_asset` is the opposite case — the field is
load-bearing and is checked against the `AUDIO` frame's own `asset` (§14).

## 7. Frames

Per record, immediately after its core, `frame_count` frames:

```
id u16, size u16, payload[size]
```

### 7.1 The frame rule (forward compatibility — the one that matters)

- **An unknown frame id is SKIPPED BY ITS SIZE — never an error.** A reader
  must render a file containing frames it does not know.
- Frame ids `0x8000..0xFFFF` are **user-defined**. A future field never needs
  a format version. User-frame payload layout: `name_len u8`, folded name,
  then the value bytes (ID3 `TXXX` reduced to our one encoding).
- Frames are repeatable where marked. Order is significant for `ARTIST`.

### 7.2 Registered frames

| Id     | Name     | Repeat | Payload |
|--------|----------|--------|---------|
| `0x0001` | ARTIST   | yes | `sid u32` — order = billing; featurings follow the primary |
| `0x0002` | CREDIT   | yes | `role u8`, `rsv u8` (= 0), `sid u32` — one per role-and-person pair; roles: `0` = PRODUCER, `1` = WRITER |
| `0x0003` | LABEL    | no  | `sid u32` |
| `0x0004` | RELEASED | no  | `y u16`, `m u8`, `d u8` (packed date, so sorting is arithmetic) |
| `0x0005` | ISRC     | no  | 12 bytes ASCII (C5: identifiers only) |
| `0x0006` | ISWC     | no  | 11 bytes ASCII (`T` + 9 digits + check) |
| `0x0007` | TAGS     | no  | `ceil(vocab_count / 8)` bytes bitmask over the vocabulary |
| `0x0008` | USER     | yes | `name_len u8`, folded name, value bytes (`size - 1 - name_len`) — the custom-field escape hatch |
| `0x000A` | AUDIO    | no  | `codec u16`, `channels u8`, `bits_per_sample u8`, `sample_rate u32`, `asset u32` — full decoder parameters (§7.6); 12 payload bytes, 16 on the wire |

**`0x0009` is retired.** It was `THUMB`, a per-record inline thumbnail (§10).
A reader that has never heard of it skips it by its size, which is the frame
rule doing its job; this library no longer registers it
(`pica_frame_is_known(0x0009) == 0`). Art is a RELEASE attribute now and does
not live in a record at all — see §7.5. **The id is burned, not recycled:**
reusing `0x0009` for `AUDIO` would make a pre-retirement reader read a
decoder's parameters as a thumbnail, so `AUDIO` takes `0x000A` (§11). The
second audio-frame id proposed by the withdrawn additive draft is not
registered and stays burned; no reader accepts it.

### 7.3 Cost, in arithmetic (from RELEASE_SONG.md §9.4)

- Tag bitmask for 64 vocabulary entries: **8 bytes/record**.
- A typical fully-credited record: 3 `ARTIST` frames (8 B each: 4 header +
  4 payload), 2 `CREDIT` (10 B each), `LABEL` (8 B), `RELEASED` (8 B),
  `ISRC` (16 B) ≈ **~76 B of frames** plus the 36-byte core. A bare record
  omits frames and costs only the core.
- Records carry **no art**, so the record section is small and grows only
  with the music: the shipped ten records cost 1,150 B, of which 160 B
  (13.9%) is the audio metadata each carries — `AUDIO` 16 B x 10 (§7.6).
- Release art is **67,360 B per release** (176x176 and 52x52, both RGB444:
  `2*176*176 + 2*52*52`), plus 36 B of table entry. For the shipped ten
  releases that is 673,600 B of pixels and 364 B of table — **673,964 B**,
  which is 99.6% of the 676,908 B image. (§13.6 has the measurement;
  `docs/BUDGET.md` §1 has why this is not measured against the flashing
  tool's window: the catalog ships to block storage.) Art is the line item to
  watch, and it is proportional to the release count rather than the track
  count: ten covers cost ten copies of each size, not one per record.

### 7.4 What we deliberately do NOT take from ID3

One encoding only (canonical UTF-8 + ASCII fold); no unsynchronisation; no
frame flags, grouping, compression or encryption; no registry of hundreds of
frame ids (`USER` covers the rest); packed dates, never free-text dates.

### 7.5 Release art section (replaces the retired THUMB frame)

Art is a property of the **release**, stored once, in two sizes. Records
never reference it (the core's `art_asset` stays `0`); a client that knows a
release id calls the accessor and gets pixels. This is what keeps a catalog
of many records over few releases from paying one thumbnail per record.

```
count u32                                  number of releases with art
then `count` entries, ascending release_id:
  release_id     u32
  medallion      descriptor (16 bytes)     kind 0, 176x176
  tile           descriptor (16 bytes)     kind 1, 52x52
payload area                               pixels, immediately after the
                                           last entry, up to records_off
```

Descriptor (16 bytes):

| Off | Size | Field  | Meaning                                                     |
|-----|------|--------|-------------------------------------------------------------|
| 0   | 4    | off    | absolute image offset of this artefact's pixels             |
| 4   | 4    | size   | payload bytes, exactly `2 * w * h`                          |
| 8   | 2    | w      | width in pixels                                             |
| 10  | 2    | h      | height in pixels                                            |
| 12  | 2    | fmt    | `1` = RGB444: one `u16` LE per pixel, `(r << 8) + (g << 4) + b`, nibbles `0..15` |
| 14  | 2    | rsv    | `0`                                                          |

One entry is 36 bytes (`4 + 2 * 16`); the table is `4 + 36 * count`. The
section runs from `strings_off + strings_bytes` to `records_off` — that gap
**is** the section, which is why the header needs no extra offset and why an
image with no art is byte-compatible with the pre-amendment layout.

`count == 0` is legal and means "no release has art". A table whose `count`
disagrees with the gap's capacity, or an entry whose `size` is not exactly
`2*w*h`, whose `w`/`h` is zero, whose `fmt` is not `1`, or whose `rsv` is not
`0`, is refused (`PICA_ERR_CRC`); a payload that does not lie between the end
of the table and `records_off` is refused (`PICA_ERR_BOUNDS`). The reader
never reads past `size` and never clamps a claim.

**Both sizes are RGB444, undithered, and independent.** The packer derives
each artefact from the cover master by its own integer box downscale, so the
tile is neither a crop nor a resize of the medallion and the medallion is not
an upscale of the tile. Nothing in the format defines a rescale: the renderer
has no scaler, so a size either exists on the wire or does not (§13.2–§13.4).
Dithering is the blit's single pass (`leafos` CATALOG.md §3.6).

### 7.6 AUDIO — the decoder's parameters (§11, §11.1)

The core carries `audio_asset`, an id, and nothing else (§6). An id says
where bytes are, never what they are, so a record alone cannot parameterise a
decoder. `AUDIO` is the one frame that can, and it is per RECORD because two
recordings by the same artist on the same release can differ in codec, rate,
bit depth or channel count.

```
id     u16  = 0x000A
size   u16  = 12
payload[12]
```

| Off | Size | Field            | Meaning |
|-----|------|------------------|---------|
| 0   | 2    | `codec`          | `u16 LE`: `0` = NONE, `1` = MP3, `2` = WAV PCM, `3` = FLAC, `4` = AAC, `5` = Opus, `6` = Vorbis, `7` = ALAC (4..7 reserved wire values until their crates land) |
| 2   | 1    | `channels`       | `0` for NONE; `1` = mono, `2` = stereo for codecs 1..7 |
| 3   | 1    | `bits_per_sample`| `0` for NONE; output sample bits: `8`, `16`, `24`, `32`, legal for the codec (table below) |
| 4   | 4    | `sample_rate`    | `0` for NONE; **bare Hz** (`44100`), not kHz and not a logarithmic index; `> 0` for codecs 1..7 |
| 8   | 4    | `asset`          | `0` for NONE; first four bytes of the asset SHA-256, big-endian; `!= 0` and equal to the core's `audio_asset` for codecs 1..7 |

Legal bit widths per codec (clients must not guess):

| Codec | Value | `bits_per_sample` |
|---|---|---|
| MP3 | `1` | `16` (output width) |
| WAV PCM | `2` | `8`, `16`, `24`, `32` |
| FLAC | `3` | `8`, `16`, `24` |
| AAC (reserved) | `4` | `16` until its crate states otherwise |
| Opus (reserved) | `5` | `16` until its crate states otherwise |
| Vorbis | `6` | `16` (the `lib-vorbis` i16 output profile) |
| ALAC | `7` | `16`, `24`, `32` (`lib-alac` stream bit depth) |

Cost: **4 header + 12 payload = 16 bytes per record**. The shipped ten MP3
records cost 160 B of the 1,150 B record section (13.9% of it, 0.02% of the
676,908 B image); every codec — MP3, WAV, FLAC, AAC, Opus, Vorbis, ALAC and
an explicit NONE — carries the same single frame. It repeats no field for a
decoder's convenience that the core already holds, except the asset id — and
that is deliberate: the frame is self-contained for a decoder while the core
stays self-contained for a row draw, so the reader CHECKS the two agree
rather than having to choose when they do not.

Why `sample_rate` is `u32` and not `u24`: a `u24` would put every following
field at an odd offset and needs three-byte assembly for 1 byte saved per
record (10 B over the shipped catalog), and `u32` is the width V1's
`kin_slot_t.sample_rate` and the engine's `NOCTILIO_MAX_SAMPLE_RATE` (192000)
already use.

**One frame per record.** Unlike `ARTIST` and `CREDIT`, `AUDIO` is not
repeatable: a second `AUDIO` frame on one record is refused
(`PICA_ERR_CRC`) instead of a first-wins race, because a decoder handed two
parameter sets would have to guess. `src/audio.c` is the authority for that
rule and the header states it in full.

**Codec NONE carries no parameters.** `codec == 0` requires `channels`,
`bits_per_sample`, `sample_rate` and `asset` all to be `0` (and the core's
`audio_asset` is then `0` too). Codec `1..7` requires `channels` in `1..2`, a
legal `bits_per_sample` for that codec, `sample_rate > 0`, and `asset != 0`
equal to the core's `audio_asset`.

**It disagrees with itself? Refused.** `size != 12`; codec outside `0..7`;
codec `0` carrying any non-zero field; codec `1..7` with channels outside
`1..2`, illegal `bits_per_sample`, `sample_rate == 0` or `asset == 0`; or
`asset != core.audio_asset`. Every one is `PICA_ERR_CRC` and not one byte of
the caller's struct is written. There is no fallback to another frame or to a
default; a malformed `AUDIO` is never read as a valid parameter set.

**Asset key.** `audio/<sha256>.<ext>`, with extension per codec: mp3→`mp3`,
wav→`wav`, flac→`flac`, aac→`aac`, opus→`opus`, vorbis→`ogg`, alac→`m4a`. The
manifest `key` remains the authority — a consumer never assumes a path — and
the catalog schema/validate and `catalog/docs/RELEASE_SONG.md` accept the
extension set and `bits_per_sample`.

**No frame is not a default.** A record without an `AUDIO` frame is
`PICA_ERR_MISSING`, and its audio state is codec NONE — the value `0` a
zero-initialised `pica_audio_t` already holds. The reader never falls back to
MP3, and a client treats both "no frame" and "codec NONE" as a playback
refusal (§14.4), not as a best guess at what the bytes might be.

## 8. Reader contract

- Integer-only, no heap, no clock. All state is caller-owned structs.
- **The reader never scales and never dithers.** Art arrives as RGB444
  (`pica_release_art_at`) and the renderer applies the one dither pass at
  blit. There is no scaler in the reader or the renderer, so every size an
  interface needs is either in the file or absent.
- Release art has one accessor with the same discipline as every other
  typed getter: `PICA_OK` copies `2*w*h`; `PICA_ERR_SMALL` writes the
  geometry and not one byte, so the caller can size and retry; `out == NULL
  && cap == 0` is the size query; `PICA_ERR_MISSING`, `PICA_ERR_CRC` and
  `PICA_ERR_BOUNDS` zero the geometry and write nothing.
- Audio has one accessor under the same discipline (`pica_audio_at`, §7.6):
  `PICA_OK` fills a `pica_audio_t` (codec, channels, bits_per_sample,
  sample_rate, asset); `PICA_ERR_MISSING` writes nothing and means codec
  NONE; `PICA_ERR_CRC` / `PICA_ERR_BOUNDS` write nothing at all. The reader
  refuses a repeated frame or any self-disagreement, has no fallback, and
  never invents a codec, a rate, a bit depth or a channel count.
- Storage only through the caller-supplied block-device vtable
  (`pica_io_t`: the V1 `kin_flash_io_t` shape — `read` / `write` / `erase` /
  `capacity` / `erase_size`); the reader calls `read` and `capacity` only.
- Host-testable against a RAM fake: the tests bind a RAM-backed vtable and
  never a file.

## 9. Packer contract

- Packing the same master JSON twice produces **byte-identical** output
  (explicit ordering: vocabulary in master order; strings by first use in
  record-id, field order; records by numeric id).
- The packer refuses and names: a duplicate ISRC, a
  track pointing at a missing release, a tag outside the vocabulary (plus
  malformed ISRC/ISWC, unknown credit role, empty duration, non-increasing
  ids, non-ASCII fold), a malformed cover hash, a cover hash with no
  `asset` row, an unknown audio codec, and an `AUDIO` value it cannot
  represent (codec NONE carrying parameters, a non-MP3 codec missing
  `audio_bits_per_sample` or with illegal bits, an illegal channel count or
  zero rate, any codec 1..7 record with asset 0, an asset id that is not a
  `u32`).
- Art is a pure function of the release's **content address**: the
  packer derives a source image from the `asset` hash — every cover asset in
  the shipped catalog is a 0-byte stand-in (§12, "Mapping rules"), so today
  the source is *generated* from the hash rather than decoded (§13.3–§13.4)
  — box-downscales it **once per artefact edge** and quantises to RGB444
  with no dither. Two packs of one master therefore carry identical art
  bytes, and the wire does not move when real art binaries replace the
  stand-ins: only the source stage changes. A release with no cover row
  packs no art entry (absent art is legal; invented art is not).
- Art emission is **per release and count-independent**: the entry count
  equals the number of releases with a cover, never the number of records
  that reference them.
- Audio emission is **per record and derived, not literal**: the values come
  from the track's own `audio_codec` / `audio_sample_rate` / `audio_channels`
  (and `audio_bits_per_sample`) when it declares them, and otherwise from
  the fixture set's encoder — MP3 at 44.1 kHz stereo / 16-bit output, which
  is also the device's only decoder. The packer emits exactly **one 12-byte
  `AUDIO` frame** per record: an explicit `NONE` carries codec `0` with
  all-zero fields, and codecs 1..7 carry their codec, channels,
  `bits_per_sample`, rate and asset — non-MP3 records use the same single
  frame, with no second audio frame and no byte sniffing or conversion. It
  writes the track's `audio` id into BOTH the core (§6) and the frame (§7.6),
  so the reader's agreement checks can never fail on packer output. It
  prints the resulting `(codec, channels, bits, rate)` census with the
  section table. The shipped catalog prints one row for all ten records,
  every one `declared`, because every seeded row carries all three fields
  (§14.6); nothing in it takes the packer's default. The asset key for a
  codec is `audio/<sha256>.<ext>` (mp3/wav/flac/aac/opus/ogg/m4a), but the
  manifest `key` stays the authority.
- The packer reports bytes per section and refuses a pack over the declared
  budget (`--budget`, default 8388608 = 8 MiB, a **storage** policy cap:
  the catalog lives on block storage). `--budget 1179648` is the OPT-IN
  inline path, where `APP_MAX_SIZE` applies — and it **accepts** this
  catalog, which is 676,908 B with 502,740 B of the window free; inlining
  stays opt-in because the window is a transport bound, not a design input.
  `docs/BUDGET.md` §1 has the constraint ordering and §13.6 the measurement
  plus both sides of that gate.

## 10. Amendment record — the THUMB frame is removed

**What changed.** Frame id `0x0009` (`THUMB`, one inline thumbnail per
record) is retired and replaced by the per-release art section (§7.5): two
artefacts per release, MEDALLION 176x176 and TILE 52x52, both RGB444, both
undithered, each box-downscaled independently from the cover master.

**Why, in bytes.** THUMB was sized per record, so the 165-record catalog as
it stood over 16 releases stored 165 copies of 16 pictures: 338,910 B for
content that exists 16 times. Per-release storage is 16 x 67,360 =
1,077,760 B for *two* sizes of every cover — 16 copies of each, not 165 —
and the record section stops growing when the same album gains tracks. The
same 16 covers in one 32x32 size would have cost 16 x 2,102 = 33,632 B; the
two-size table deliberately spends more to give the detail face and the grid
tile the pixels they each need, because the renderer cannot scale one into
the other.

**Why no version bump.** THUMB was superseded before any consumer existed:
the frame id, its accessor and its tests were the only users, no firmware or
`leafos` symbol referenced `0x0009` or the accessor, and nothing outside this
repository has read the frame. Removing it is nevertheless a wire change, so
it is recorded here rather than in prose elsewhere — and it is compatible in
both directions for readers, which is what makes an in-place amendment
honest rather than convenient:

- an **old** v2 reader meeting a **new** image skips the art section: it reads
  `records_off` from the header and walks records exactly as before (§7.5 sits
  in a gap it never visits). It simply never sees art.
- a **new** reader meeting an **old** image opens it unchanged: a THUMB frame
  is now an unknown id and is skipped by its size (the frame rule), and a
  zero-length art gap means "no art" (§7.5).
- The header is still 48 bytes and its CRC still covers `[0, 44)` (§2).

**What the change cost, in unit terms.** The arithmetic that matters is
per-record and per-release, not per-image: one thumbnail per record made the
art bill scale with the track count, and the per-release table makes it a
function of the release count. The image totals of that transition belong to
the 16- and 20-release artefacts this repository no longer ships — quoting
them here would describe a pack nothing in the tree builds, and
`tools/rust/tests/test_pack.rs` refuses those literals outright (see the
`STALE` list in `committed_docs_pin_the_shipped_image`). Today: 1,150 B of record section and 673,964 B of art
for ten records over ten releases — the measurements at the top of this file.

## 11. Amendment record — the AUDIO frame is added

**What changed.** Registered frame `0x000A` (`AUDIO`) is added: per record,
codec, channel count, sample rate and the audio asset id (§7.6). Nothing
existing moved — no header field, no core field, no frame payload — so an
image packed before this amendment still parses, and a before-amendment
reader meeting a new image skips `0x000A` by its size like any unknown id
(the frame rule, §7.1). It simply never learns the audio parameters.

**Why it was needed.** Before this, a record carried an audio asset id and
nothing else (`pica.h`, the fixed core; V1's `kin_slot_t` carried channels,
format, rate and block size — `kin_catalog.h:83-86`), so no decoder could be
parameterised from the catalog at all. `KIN-AGENTS/docs/GROUNDWORK.md` §5.1
lists this as queue item 3 and calls it decisive for the decoder that follows
it.

**Why the original enum had two values.** In the additive v2 form `0` = NONE,
`1` = MP3, because the device's only decoder was minimp3. That two-value
enum was superseded by the breaking v3 amendment (§11.1), which widened the
enum on the one `AUDIO` frame to 0..7 with the legal bit-depth table in
§7.6. Widening it remains a wire change with a decoder behind it, not a
constant edit.

**Why the additive v2 form carried no version bump** (at the time): it moved
no existing byte, so an old reader skipped the new id and a new reader
opened an old image with every record reporting codec NONE. The v3 amendment
(§11.1) is breaking and does bump the wire version. The current cost is
stated in §7.3: 16 bytes per record, 160 B over the shipped ten-record
catalogue — and the inline-into-firmware path accepts the catalog (§9),
though inlining stays opt-in.

### 11.1 Amendment record — the breaking v3 amendment (project pica 3.0.0)

**Owner decision.** There is **one** `AUDIO` frame (`0x000A`), and it carries
the 12-byte decoder-parameter payload. The additive draft's second audio
frame is retired (its id is not registered and stays burned), the old
MP3-only 10-byte `AUDIO` payload is retired, and the dual-frame agreement
logic and legacy fallback are gone. This is a **breaking wire change**: the
header `version` moves **2 → 3**, v3 readers accept **v3 only** and refuse a
v2 pack by name with `PICA_ERR_VERSION`, and the project version moves
**2.0.0 → 3.0.0** (`pica/CMakeLists.txt`).

**What changed.**

- `AUDIO` (`0x000A`, non-repeatable) has `size = 12` (16 bytes on the wire):
  `codec u16 LE`, `channels u8`, `bits_per_sample u8`, `sample_rate u32`,
  `asset u32` (§7.6).
- The codec enum is `0` NONE, `1` MP3, `2` WAV PCM, `3` FLAC, `4` AAC,
  `5` Opus, `6` Vorbis, `7` ALAC (4..7 reserved wire values until their
  crates land). Legal `bits_per_sample`: MP3 16; WAV 8/16/24/32; FLAC
  8/16/24; AAC 16; Opus 16; Vorbis 16; ALAC 16/24/32.
- `codec == 0` (NONE) requires `channels`, `bits_per_sample`, `sample_rate`
  and `asset` all `0` (and the core's `audio_asset` 0). Codecs 1..7 require
  `channels` in `1..2`, a legal `bits_per_sample`, `sample_rate > 0`, and
  `asset != 0` equal to the core's `audio_asset`.
- Every self-consistency failure — wrong size, codec > 7, NONE with any
  non-zero field, codecs 1..7 with zero/invalid fields, illegal bits, asset
  mismatch, or a second `AUDIO` frame on one record — is `PICA_ERR_CRC`.
  There is no fallback and no dual-frame preference: a malformed frame is
  never read as a valid parameter set, and every refusal writes not one byte
  of the caller's struct.
- A record without an `AUDIO` frame is `PICA_ERR_MISSING` and reads as codec
  NONE (the zero-initialised `pica_audio_t`); the reader never invents MP3,
  a rate, a bit depth or a channel count.

**Packer.** Emits exactly one 12-byte `AUDIO` frame per record: an explicit
`NONE` record carries codec 0 with all-zero fields; codecs 1..7 carry their
codec, channels, `bits_per_sample`, rate and asset. A non-MP3 record uses
the same single frame; there is no second audio frame and no byte sniffing
or conversion. The packer refuses any codec 1..7 record with asset 0, a
codec NONE carrying parameters, missing/illegal bits for a non-MP3 codec, an
illegal channel count or zero rate, and an asset id that is not a `u32`. The
asset key map is unchanged: `audio/<sha256>.<ext>`, ext per codec
(mp3/wav/flac/aac/opus/ogg/m4a); the manifest `key` remains the authority,
and the catalog schema/validate and `catalog/docs/RELEASE_SONG.md` accept
the extension set and `bits_per_sample` (ingest still normalises to MP3 —
host-tool work is WP-C).

**Refusal of v2 packs.** The reader compares header bytes `[4, 6)` with
`PICA_VERSION` (3) before anything else and returns `PICA_ERR_VERSION` for
any other version — a v2 pack is refused by name, never silently misread.
`tests/test_audio.c` builds a v2 header/pack with a recomputed header CRC
and asserts `PICA_ERR_VERSION`; `tests/test_reader.c` does the same for the
old version. The v2 compatibility-vector fixture was removed with the
fallback it existed to test.

**Codec enum and bit depths** are stated once in §7.6 and mirrored in
`include/pica/pica.h` (`PICA_AUDIO_CODEC_*`, `PICA_AUDIO_BITS_MP3`) and
`tools/rust/src/audio.rs` (`legal_bits`).

**What the golden cost.** The shipped pack has ten MP3 records, so each
record carries one 16-byte `AUDIO` frame: records+frames is 1,150 B and the
image **676,908 B** (`sha256
a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b`). The v2
golden's size and digest are retired and no longer quoted; the pre-v3
compatibility fixture is deleted.

## 12. The master, seeding, and the authoring path

Source: `docs/SEEDING.md:1-382`, absorbed and condensed; nothing about the
master is left there. This section is authoritative only **left of the
seam** — it ends at `fixtures/catalog.seed.jsonl`.

### 12.1 What is shipped, and what is only recorded

The shipped catalog (`fixtures/catalog.seed.jsonl`, packed as
`fixtures/catalog.seed.pack`) is seeded from Discogs **once, online**, given
**real audio** from the video links those same fixtures recorded, then cut to
**ten songs** — and reproduced **offline forever** from the recorded fixtures
and the vendored bytes.

All **20** albums below are recorded as fixtures and seed a 20-release,
213-track master. The **shipped** image carries **10** of them, **one song
each** (`fixtures/audio/selection.json`), because the audio is real: ten
tracks were matched to a Discogs video link, downloaded, decoded with
`ffmpeg` and encoded with the owned kin-lib `lib-mp3` encoder to MP3/44100
(no LAME sidecar), then attached by content hash. The other releases are recorded,
verified and seeded — they are simply not in the shipped image.

Why not all 213 tracks: a 20-release pack is a different artefact with a
different art bill (each release costs 67,396 B of art), and vendoring 213
commercial masters instead of ten is a licensing decision, not an engineering
step (`picauthor fetch`, "Rights" in §12.2). The ten-song catalog is
the subset that proves the whole chain: content address -> eMMC -> decode ->
ring buffer -> I2S.

| slug | Discogs release id | release | shipped |
|---|---|---|---|
| `a-love-supreme` | 857505 | John Coltrane — A Love Supreme (1965, Impulse!) | yes |
| `abbey-road` | 2125793 | The Beatles — Abbey Road (2009 remaster CD, Apple) | — |
| `bitches-brew` | 37006 | Miles Davis — Bitches Brew (1970, Columbia) | yes |
| `blue-train` | 5193282 | John Coltrane — Blue Train (1958, Blue Note) | — |
| `dark-side-of-the-moon` | 9287809 | Pink Floyd — The Dark Side Of The Moon (2016, Pink Floyd Records) | — |
| `dummy` | 581216 | Portishead — Dummy (1994, Go! Beat) | yes |
| `giant-steps` | 2155244 | John Coltrane — Giant Steps (1960, Atlantic) | — |
| `illmatic` | 9302565 | Nas — Illmatic (1994, Columbia) | — |
| `innervisions` | 223419 | Stevie Wonder — Innervisions (1973, Tamla) | yes |
| `kind-of-blue` | 2825456 | Miles Davis — Kind Of Blue (2010 Legacy, Columbia) | — |
| `london-calling` | 470912 | The Clash — London Calling (1979, CBS) | yes |
| `mezzanine` | 8756893 | Massive Attack — Mezzanine (1998, Virgin) | — |
| `ok-computer` | 83182 | Radiohead — OK Computer (1997, Parlophone) | yes |
| `pet-sounds` | 1354479 | The Beach Boys — Pet Sounds (1966, Capitol) | — |
| `remain-in-light` | 116491 | Talking Heads — Remain In Light (1980, Sire) | yes |
| `rumours` | 526351 | Fleetwood Mac — Rumours (1977, Warner Bros.) | yes |
| `songs-in-the-key-of-life` | 2512349 | Stevie Wonder — Songs In The Key Of Life (2000 Motown CD) | — |
| `the-low-end-theory` | 87291 | A Tribe Called Quest — The Low End Theory (1991, Jive) | yes |
| `vespertine` | 903450 | Björk — Vespertine (2001, Polydor) | yes |
| `whats-going-on` | 1559040 | Marvin Gaye — What's Going On (1971, Tamla) | — |

Pressings were chosen for **complete per-track durations** (original vinyl
entries routinely omit them), not for collectibility — all twenty pressings
carry a duration on every audio track (checked: 11/11 Mezzanine, 11/11 Dummy,
14/14 The Low End Theory, 12/12 Vespertine; the sixteen earlier entries were
chosen on the same rule). The music is the album either way; the recorded
pressings' label/date/UPC travel with the rows.

### 12.2 The ten shipped songs, and where their audio is

One song per release, chosen by matching the track title against the
`videos[]` array each recorded fixture already carries
(`fixtures/audio/selection.json` is the decision, with the candidate list, so
a wrong match is auditable). The bytes live under `fixtures/audio/mp3/`,
named by their own sha256, and the same digest is the row's `audio_sha256` and
the id's source (§15.1).

| release | artist | track | sha256 (prefix) | bytes | duration |
|---|---|---|---|---|---|
| A Love Supreme | John Coltrane | Part I - Acknowledgement | `b4cb8d142a11` | 7,407,116 | 463 s |
| Bitches Brew | Miles Davis | Miles Runs The Voodoo Down | `83c730427c60` | 13,461,255 | 841 s |
| Dummy | Portishead | It Could Be Sweet | `4b0be4e1cfd1` | 4,115,688 | 257 s |
| Innervisions | Stevie Wonder | Don't You Worry 'Bout A Thing | `c30010a16235` | 4,558,724 | 285 s |
| London Calling | The Clash | Rudie Can't Fail | `f4adc0942f9d` | 3,353,330 | 210 s |
| OK Computer | Radiohead | Paranoid Android | `c9fde6c40423` | 6,282,388 | 393 s |
| Remain In Light | Talking Heads | Born Under Punches (The Heat Goes On) | `2a7500a0cb95` | 5,584,814 | 349 s |
| Rumours | Fleetwood Mac | Never Going Back Again | `b2e7330a1d44` | 2,109,902 | 132 s |
| The Low End Theory | A Tribe Called Quest | Jazz (We've Got) | `569d7d14cae1` | 4,864,253 | 304 s |
| Vespertine | Björk | It's Not Up To You | `5900eee7e227` | 4,946,272 | 309 s |

The ten files total **56,683,742 B (56.7 MB)**, all MP3 / 16-bit / 44100 Hz /
2 ch. None of it is in the pack: the image carries 16 bytes per record
(`AUDIO`: 4-byte frame header + 12-byte payload) naming the content address, and
`audio/<sha256>.mp3` is the SAME key on the board's eMMC and in R2. `fixtures/audio/provenance.json` is the audit — for each digest,
the Discogs video it came from, the track it was attached to, the ffprobe
facts and the byte count — and `fixtures/catalog.assets.json` is the manifest
a host resolves the 32-bit id through (§15.2).

Re-creating the audio needs the network (it downloads video), so it is NOT
part of the offline recipe; re-creating the master from what was recorded is
(§12.9).

**Rights.** These are commercial masters located through Discogs' video
links. The pack references them by content hash; shipping them is a licensing
decision, not an engineering one. They are a development fixture and the
files under `fixtures/audio/mp3/` are gitignored bytes.

### 12.3 The prune: 20 releases -> 10

`seed-all` seeds all twenty releases (213 tracks). Three commands turn that
into the shipped catalog, and all three are part of the recipe:

```bash
picauthor select --master cat.jsonl --limit 10 \
        --out fixtures/audio/selection.json   # track <-> Discogs video
picauthor fetch  --master cat.jsonl \
        --selection fixtures/audio/selection.json   # download, attach
picauthor prune  --master cat.jsonl \
        --selection fixtures/audio/selection.json   # keep only those tracks
```

`prune` deletes the unselected `release_track` rows, then the recordings,
works, releases, covers, tags and artists that nothing references any more,
and prints a count per step; `--dry-run` prints the same counts without
writing. The master is the JSONL file (`picauthor` mutates it in memory and
writes it back canonically), and `check` is the gate that refuses orphans
before packing. After `prune` and `attach`, `export` writes the review surface
that is committed.

The audio descriptor on each surviving recording is `fetch`'s ffprobe result,
not the pressing description: A Love Supreme's fixture marks the medium
`Mono`, the vendored transcode is stereo, and the wire states what a decoder
will receive. `tools/rust/tests/test_pack.rs::committed_records_carry_one_audio_frame_each_and_the_census_is_recorded`
pins the wire descriptor against the recorded provenance, so that disagreement
cannot change silently.

### 12.4 Fixture-first: the network rule

- The host tool is **offline only**. `picauthor` opens no socket at all: the
  Python `--online` fetch was dropped when SQLite was dropped, and `--online`
  is refused by name. The recorded fixtures under `fixtures/discogs/` are
  committed inputs.
- Recording a **new** fixture is an operator step outside the host tool: fetch
  `https://api.discogs.com/releases/<id>` with `curl` (token in the
  environment, never in a file), verify the artist/title against the table
  above, and commit the response **verbatim** as
  `fixtures/discogs/seed-<slug>.json`. `seed-all` then picks it up offline.
- Every run — review, export, pack, CI, firmware builds — reads the
  fixtures. There is no live fallback and no cache to expire.

**Rate limit.** Authenticated Discogs quota is **60 requests/minute**. When
recording a new fixture by hand, space requests ~2 seconds apart and send a
descriptive `User-Agent`. A **429 is a stop, not a retry storm**: wait and
resume later.

**The token is environment-only.** The Discogs token lives in the operator's
environment as `DISCOGS_TOKEN`. It is **never written to any file**: not a
fixture, not a log, not a README, not the pack. The host tool never reads it.
Provenance check (run any time; prints a count only, never the token):

```bash
grep --recursive -lF "$DISCOGS_TOKEN" fixtures/ | wc -l    # expect 0
```

Result on the committed tree: `0`.

**Discogs ids are EXTERNAL; the master id stays ours.**
`release.discogs_release_id` (UNIQUE, the seed upsert key), `recording.isrc`,
`work.iswc` and `release.upc` are **typed identifier columns carrying
somebody else's keys**. They are how we find and deduplicate; they never
become device ids. The pack's record/artist/album ids are ours
(autoincremented in seed order), and Discogs renumbering nothing we ship.

### 12.5 Mapping rules (what the seeder does with a response)

- **Release**: title, label (first listed), release date, UPC. UPC is a
  typed `UPC` identifier verbatim, else a `Barcode` whose digits are 12/13
  long (ten of the twenty pressings carry one), else NULL.
- **Tracks, in order, with durations**: every `type_: track` entry becomes
  one `release_track` row. Structural rows (`type_` heading/index) and
  non-audio data sessions (position `Data`/`Video`/`CD-ROM`/…) are skipped
  — Abbey Road's CD-ROM documentary and the Songs bonus-EP section header
  are not audio and are not seeded.
- **Credits**: extraartists roles containing `writ`/`words by`/`compos`/
  `lyric` become work writers; roles containing the word `producer`
  (Producer, Co-producer, Executive-Producer — but not `[Reissue
  Production]` coordinators) become `PRODUCER` credits. Anything else
  (engineers, instrumentalists, artwork) is ignored: the device credit set
  is PRODUCER/WRITER only. Track-level credits union release-level ones.
- **Featurings**: per-track `artists[1:]` plus extraartists roles
  containing `feat` (Featuring, Featured Vocals, …) become
  `recording_featuring` rows, billed after the primary artist in ARTIST
  frames. (In this catalog: AZ on Illmatic's "Life's A Bitch"; on The Low
  End Theory, Diamond D / Lord Jamar / Sadat X on "Show Business" and
  Busta Rhymes / Charlie Brown / Dinco D on "Scenario".)
- **Tags**: release genres + styles, lowercased, into the controlled
  vocabulary (`recording_tag` rows).
- **Writer shares**: split 100 as evenly as possible (alphabetical order,
  the first writers take the +1: three writers → 34/33/33). The old rule
  refused any count not dividing 100; real data has 3-, 4- and 5-writer
  tracks.
- **Covers**: the release's primary image becomes an `asset` row
  (content-addressed by sha256) linked from `release_cover`. The bytes on
  disk today are a **fixture stand-in** — `sha256("pica-fixture-cover:" +
  image_uri)`, path `fixture/cover/<slug>.jpg`, bytes 0 — same convention
  as the fixture audio hashes, keyed on the image URI recorded verbatim in
  the fixture. When real art binaries are vendored, the same rows carry the
  real sha/path/bytes; the device `art_asset` field stays `0` because the
  wire states art per RELEASE, not per record (§7.5).

  **Corrected.** An earlier revision of this paragraph ended "the wire
  format is frozen — no asset section exists to reference". That was false
  when it was written and is false now: §7.5 defines the release art
  section, `src/art.c` implements its accessor, and the shipped pack carries
  it — 673,964 B of the 676,908 B image (measurements, top of this file).
  The sentence that survives is the narrower, true one: records carry no art
  id, so `art_asset` stays `0`; the pixels are found by release id through
  `pica_release_art_at`.

### 12.6 Reseed idempotency

Re-running a seed reuses ids: releases match on `discogs_release_id`,
recordings on ISRC where present else on this release's track position,
works on ISWC else the reused recording's work. Removed tracks are pruned
with their orphaned recordings/works. A reseed of identical fixtures
writes **byte-identical JSONL** — positions, not luck.

### 12.7 Determinism proof (this catalog)

Every number below is reproducible from the committed tree, offline.

Recorded fixtures → the full 20-album seed (the input to the prune):

- `seed-all` into two fresh JSONL masters → `export` → `cmp`: identical, `2,243 lines`
  (header + 2,242 rows), `213` `release_track` rows,
  `sha256 989d76ef2649f03e0fa718b09508be196fcba2ce9153ffaf7af0d1547f170307`.
  It does **not** match the committed `catalog.seed.jsonl` — that is the
  pruned ten-song catalogue, not a stale copy.
- That master is **not packed** in v3 as exported: the raw `seed-*.json`
  fixtures carry no ISRCs, so `seed-all` leaves every recording's
  `audio_sha256` NULL (`audio = 0`) while declaring codec MP3, and the v3
  packer refuses any codec 1..7 record with asset 0 (named refusal). Once
  audio is attached (`audio_fetch fetch`) or the record declares `NONE`, the
  master packs deterministically; its digest is not quoted here because not
  all twenty of that unshipped master's covers are vendored in
  `fixtures/cover/`, so a current pack of it cannot be reproduced from this
  tree without regenerating covers. Its byte totals are deliberately not
  quoted; `tools/rust/tests/test_pack.rs` refuses the retired literals by name. The
  shipped image's size and digest are in the measurements block at the top of
  this file, and they are the only figures `README.md` and `docs/BUDGET.md`
  may state.

Shipped ten-song golden (what is committed today):

- The pipeline `seed-all` → `prune` → attach the recorded audio → `export`
  reproduces `fixtures/catalog.seed.jsonl` byte for byte:
  `165 rows`, `sha256 c65219ef137adc82437e89e7620ec6fcfa91d0ac9d42d87d54df3bed5c733eb3`.
  `tools/rust/tests/test_author.rs::seed_all_reseed_is_idempotent_and_pipeline_reproduces_the_committed_catalog`
  runs it (`seed-all` → `prune` → `attach`, which replays
  `fixtures/audio/provenance.json`; only `fetch` itself touches the network).
- `sha256 a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b`
  for the pack, identical from independent packs, and
  `picapack check fixtures/catalog.seed.jsonl fixtures/catalog.seed.pack`
  reproduces the committed **676,908 bytes** byte for byte.

### 12.8 Pack section sizes and budget

Shipped image (10 releases, 10 tracks) — `picauthor pack --master
fixtures/catalog.seed.jsonl`, re-measured at the top of this file:

```
pica pack section sizes (bytes):
  header         48
  vocabulary     209
  roles          18
  strings        1519
  art            673964
  records+frames 1150
  total          676908
  budget         8388608
  art            10 release(s), 673600 B of pixels
  art medallion  619520 B (10 x 176x176)
  art tile       54080 B (10 x 52x52)
  audio          10 record(s) x MP3/16-bit/44100 Hz/2 ch (declared)
```

676,908 of 1,179,648 B — **502,740 bytes of headroom (42.6% free)**, at
**67,396 B per further release** (67,360 B of pixels + 36 B of table, the
same arithmetic §13.6 states). The audio is not in this table: 56.7 MB of MP3
sits beside the image under `audio/<sha256>.mp3`, and the image pays 16 bytes
per record (`AUDIO` 12-byte payload + 4-byte header) to name it (§15).

That headroom is new. Inlining the pack into the firmware image was
**refused** while the catalog carried all twenty releases; the ten-song
image fits, so `--budget 1179648 pack` now exits 0 and writes the same bytes.
Inlining stays opt-in either way (`docs/BUDGET.md` §1).

### 12.9 What is recorded but not shipped, and why

Ten of the twenty albums ship. The other ten are **recorded, verified and
seeded** — the fixtures under `fixtures/discogs/` are kept — and they are
outside the shipped image for two reasons, neither of which is silence:

- **No audio was vendored for them.** One track per shipped release was
  matched to a Discogs video, downloaded and transcoded; doing that for 213
  tracks is a licensing decision (see "Rights"), so the shipped catalog is
  the ten-track subset that proves the chain.
- **Art is 67,396 B per release**, so a twenty-release image is a different
  shippability question — `pack` against the DEFAULT storage budget
  succeeds, and the hardware window is what a deliberate inline pack is
  measured against.

Consequences to know before running the loop:

- `seed-all` (offline, from the fixtures) produces the **20-release, 213-track
  master**. Running `export` on it gives the 2,243-line file whose digest is
  above; it does **not** match the committed catalogue. To get the shipped
  catalogue you must also run `select`/`fetch`/`prune` (§12.3).
- `pack` on the raw unpruned master is **refused** by the v3 audio rule
  (codec 1..7 with asset 0, named reason) because `seed-all`'s raw fixtures
  carry no audio assets; attach audio or declare `NONE` first. A master with
  audio attached packs against the DEFAULT storage budget
  (`DEFAULT_BUDGET` in `tools/rust/src/pack.rs` = 8,388,608 B); it fails the HARDWARE window only
  when you ask for it explicitly, `--budget 1179648` (`APP_MAX_SIZE = 0x00530000 - 0x00410000`, `AP510DL_TEMPLATE/tools/ap510l_flash.py:21-23`), and
  then it says `refused: pack <n> bytes exceeds budget <b> bytes`. Write the
  command with the budget you mean: an unqualified `pack` does not fail on a
  master the audio rule accepts.
- The window is hardware, so raising `DEFAULT_BUDGET` would only produce an
  image the flashing tool rejects. To ship more releases:
  1. **prune and vendor more audio** — the shipped image has 502,740 B free,
     which is room for about seven more releases at today's geometry
     (§12.8), each needing its own vendored master;
  2. **shrink the art geometry** — e.g. medallion 176→160, tile 52→48:
     it costs one line at `tools/rust/src/cover.rs` (`ART_KINDS`), the
     §13.2 and §13.6 numbers, `tests/test_art.c`, the pinned sizes in
     `tools/rust/tests/test_pack.rs` and the prose in `include/pica/pica.h`; every cover
     renders 16 px smaller on the detail face (this was tried at 144/48 and
     reverted: `leafos/src/pack.c:385-386` has no scaler);
  3. **split the catalog across two images** — a format/reader change.

### 12.10 How to add a song

1. Find the release id (`database/search`, prefer an entry whose tracklist
   carries durations for every audio track).
2. Record the fixture as `fixtures/discogs/seed-<slug>.json`: fetch
   `https://api.discogs.com/releases/<id>` with `curl` (token in the
   environment), verify the artist/title against the table above, and commit
   the response verbatim. The seeder discovers every `seed-*.json` in sorted
   order — there is no in-tool catalog list any more.
3. Run `picauthor seed-all --master master.jsonl` (offline). The fixture is
   read verbatim.
4. Then `picauthor select --master master.jsonl --limit N` (matching the track
   to a video recorded in the fixture), `picauthor fetch --master master.jsonl`,
   `picauthor prune --master master.jsonl`, `picauthor attach --master
   master.jsonl` (replays the recorded provenance offline) and `picauthor
   export --master master.jsonl -o fixtures/catalog.seed.jsonl`. Commit the new
   `seed-<slug>.json`, the regenerated `catalog.seed.jsonl`,
   `fixtures/audio/mp3/<sha256>.mp3`, `fixtures/audio/provenance.json` and
   `catalog.seed.pack`.
5. **Regenerate `fixtures/catalog.assets.json` with
   `picauthor manifest --master fixtures/catalog.seed.jsonl`** (§15.2 — it is
   derived, never hand-edited). `picauthor fetch` inserts the master's `asset`
   row and rewrites the recording's audio columns; `prune` deletes the rows
   nothing references. Add the entry for the new digest and delete entries for
   songs that left. The gates hold the id/sha relation to the wire
   (`tools/rust/tests/test_pack.rs::committed_records_carry_one_audio_frame_each_and_the_census_is_recorded`);
   they do not notice a stale human-readable row for an id no record names.
6. Check the pack fits **before** committing: the ceiling for the opt-in
   inline path is 1,179,648 B, the shipped image occupies 676,908 B of it,
   and each release costs 67,396 B of art. A `pack` that refuses is the
   budget talking, not a bug.
7. Extend this section's tables (the `shipped` column, and §12.2), and if a
   recorded album cannot ship, leave it in §12.9 with the reason. Never
   hand-edit a fixture, and never re-encode a vendored file in place: its
   name IS its digest, so a different byte stream is a different asset.
8. Run the gate: `cd pica && cmake --preset host-debug && cmake --build
   --preset host-debug && ctest --preset host-debug`. The doc pins
   (`tools/rust/tests/test_pack.rs::committed_docs_pin_the_shipped_image`)
   fail if `README.md`, `docs/BUDGET.md` or `docs/CATALOG.md` still quotes a
   retired figure or omits the shipped one, and they check every other
   `docs/*.md` for a retired figure.

## 13. Release art

Source: `docs/ART.md:1-324`, absorbed and condensed. The wire layout is
§7.5; the amendment that replaced the per-record `THUMB` frame is §10. **Why
the sizes are 176 and 52, and why the MRAM application window is not the
budget, is `docs/BUDGET.md`** — the catalog ships to block storage and the
window is a transport bound on the opt-in inline path.

### 13.1 Art belongs to a release, not to a recording

A cover is a property of the **release**. Storing it on the recording is the
mistake §10 fixes: the shipped catalog is 10 records over 10 releases today,
and it was 213 records over 20 releases when the rule was written, so a
per-record picture was stored 213 times for content that existed 20 times.

The format therefore carries a **release art table**: one entry per release,
two artefacts each — `MEDALLION` (176x176) and `TILE` (52x52) — and records
carry no art at all (`pica_rec_t.art_asset` stays `0`; there is no art frame).
A client that knows a release id gets its pixels without walking records, and
adding tracks to an album cannot grow the art bill:

```
10 releases x 2 artefacts = 10 medallions + 10 tiles          (20 artefacts)
10 records x 0 art bytes                                      (artless)
```

At one song per release the two bills happen to be the same size today; the
rule is not cosmetic. Stored per record, this catalogue's art would grow with
every track added to a release that is already covered, and the 213-record
seed proves it: those 213 records share 20 covers, so the per-record form
would have cost 10.65x the pixels for the same 20 pictures.

### 13.2 The two sizes, and why RGB444

| Kind | Name | Edge | Bytes | Who draws it |
|---|---|---|---|---|
| `0` | `MEDALLION` | 176x176 | 61,952 | the release detail face, drawn large |
| `1` | `TILE` | 52x52 | 5,408 | the BROWSE grid, one tile per row |

Both are stored **RGB444**, one `u16` little-endian per pixel,
`(r << 8) | (g << 4) | b`, each nibble `0..15`. No stored channel has a bit
above bit 11 (`v <= 0x0FFF`); `tests/test_art.c` and `tools/rust/tests/test_pack.rs` both
assert that against the bytes on the wire.

Why 4 bits per channel: the panel is RGB222 (`leafos` CATALOG.md §3.6), so
RGB444 already out-resolves what the blit can show, at exactly half the bytes
of RGB565. Why not RGB222: a stored panel level cannot be dithered upward —
the blit's dither would have nothing to work with — and the 2x saving would
buy 336 KB that nothing needs: the catalog lives on block storage
(`docs/BUDGET.md` §1).

Why two sizes at all: **the renderer has no scaler.** `leafos` CATALOG.md §3
makes `c_image` 1:1, so a 176-px detail face cannot be produced from a 52-px
tile (or the reverse) at draw time. Every size an interface draws must exist
on the wire or not at all. That is also the reason a size query is part of the
accessor contract: a client can ask what is stored before allocating.

Why 176 and 52 specifically: the medallion is the medallion diameter on the
panel (2 x 88 = 176), so the hero art needs no resampling, and the tile is a
BROWSE grid cell. Neither is a storage decision — `docs/BUDGET.md` §2 has
the arithmetic, and 673,600 B of pixels is 0.07% of an eMMC. A 144/48 tier
existed briefly as a stopgap to fit the flashing tool's MRAM staging buffer and
was reverted: `leafos/src/pack.c:385-386` refuses a medallion that is not
176x176 because there is no scaler, and a transport buffer is not a design
input.

### 13.3 Dither at blit, never in the pack

The pack stores **undithered** RGB444. Dithering is the blit's single pass,
applied once per frame over the work buffer at panel coordinates
(`leafos` CATALOG.md §3.6). A dither stored in the file would be dithered a
second time on the panel — two ordered-dither passes over an
already-quantised image, which turns a cover into noise — so the packer has no
dither stage at all, by design and by exclusion.

`tools/rust/tests/test_pack.rs` and `picapack --selftest` check this from the bytes: every
artefact must contain pixels that are **not** RGB222 panel levels (a stored
dither, or stored panel levels, would fail), and the generated stand-in's large
flat areas must come back exactly flat (a dither pass would make them noisy).

### 13.4 Why neither size is derived from the other

Each artefact is box-downscaled **from the cover master on its own**, at its
own source resolution — `2 x edge` per axis, so the box ratio is an exact
integer:

```
MEDALLION: cover master at 352x352 -> box 2x2 -> 176x176 -> quantise RGB444
TILE:      cover master at 104x104 -> box 2x2 ->  52x52 -> quantise RGB444
```

Consequences, all of them deliberate:

- The **tile is not a crop** of the medallion and **not its resize**: the two
  never share a source sample grid, and the format defines no rescale anywhere.
  `tools/rust/tests/test_pack.rs::the_committed_tile_is_not_derived_from_the_medallion` compares
  the stored tile against both candidates (the centre 52x52 crop of the
  medallion, and a nearest-neighbour 176 -> 52 resize) and requires it to
  differ from both.
- The **medallion is not an upscale** of the tile: 176 px carry 352 source
  samples per axis, not 52 stretched.
- Deriving one from the other at **draw** time is excluded by the absence of a
  scaler; deriving one from the other at **pack** time is excluded because the
  result would be visibly worse at the larger size (176 px out of 52 loses the
  detail the medallion exists to show) and because it would make the second
  size a lie about its own resolution.

The pipeline is `art_payload()` in `tools/rust/src/cover.rs`: stage 1 decodes
the vendored JPEG with the owned `lib-jpeg` 0.3.0 (libjpeg-exact pixel path:
islow IDCT, fancy chroma upsampling, fixed-point YCbCr — no Pillow anywhere in
the gate); stages 2 and 3 are integer-only — exact box downscale and
`(v * 15 + 127) // 255` per channel, no float, no RNG, no clock. The committed
art bytes are re-derived from the ten vendored masters byte for byte, so the
goldens are re-derivable; changing the decoder is a deliberate re-baseline of
`catalog.seed.pack` and the published art files.

Determinism: the whole pipeline is a pure function of the 32-byte hash, the
entry order is `release_id` ascending, and within an entry the kinds are
`MEDALLION` then `TILE`. Two packs of one master are byte-identical.

### 13.5 Reader contract (authority: `include/pica/pica.h`)

```c
int pica_release_art_at(const pica_cat_t *cat, uint32_t release_id,
                        uint8_t kind, uint8_t *out, uint32_t cap,
                        uint16_t *out_w, uint16_t *out_h,
                        uint16_t *out_fmt);
```

Implementation: `src/art.c` (the table derivation at open is `pica_open` in
`src/catalog.c`; the section's start is
`strings_off + pica_strings_bytes(cat)`, so the header needed no new field).

| Situation | Return | Geometry out | Bytes written to `out` |
|---|---|---|---|
| well-formed descriptor, `cap >= 2*w*h` | `PICA_OK` | stored `w`, `h`, `fmt` | `2*w*h` (u16 LE RGB444) |
| `out == NULL && cap == 0` (size query) | `PICA_OK` | stored `w`, `h`, `fmt` | none |
| well-formed descriptor, `cap < 2*w*h` | `PICA_ERR_SMALL` | stored `w`, `h`, `fmt` (size and retry) | none |
| no art for this release (or no art section) | `PICA_ERR_MISSING` | `0, 0, 0` | none |
| `size != 2*w*h`, or `w == 0`, or `h == 0`, or `fmt != 1`, or `rsv != 0` | `PICA_ERR_CRC` | `0, 0, 0` | none |
| payload outside the art section | `PICA_ERR_BOUNDS` | `0, 0, 0` | none |
| NULL catalogue / geometry out, `kind` out of range, or `out == NULL` with `cap != 0` | `PICA_ERR_ARG` | `0, 0, 0` | none |

The descriptor's self-consistency is checked **before** the capacity check, so
a small buffer can never turn a corrupt descriptor into a plausible size
answer. Every refusal writes not one byte; `tests/test_art.c` checks that
against a sentinel-filled buffer, never a zero-filled one.

### 13.6 The shipped catalog, measured

Regenerate and check (the committed pack is a golden — the `pica-rust-cli`
and `picauthor-cli` CTest rows fail if it drifts):

```bash
picauthor pack --master fixtures/catalog.seed.jsonl -o /tmp/catalog.seed.pack
picapack check fixtures/catalog.seed.jsonl /tmp/catalog.seed.pack
```

`fixtures/catalog.seed.jsonl` is the shipped master: 10 releases, 10
`release_track` rows, 10 `release_cover` rows, 10 cover `asset` rows and 10
audio `asset` rows — seeded offline from `fixtures/discogs/seed-*.json`, then
cut to one song per release and given real audio
(`picauthor fetch`/`attach`). No network is needed to reproduce it. The
regeneration recipe and the determinism proof are §12; the bytes are here.

```
pica pack section sizes (bytes):
  header         48
  vocabulary     209
  roles          18
  strings        1519
  art            673964
  records+frames 1150
  total          676908
  budget         8388608
  art            10 release(s), 673600 B of pixels
  art medallion  619520 B (10 x 176x176)
  art tile       54080 B (10 x 52x52)
  audio          10 record(s) x MP3/16-bit/44100 Hz/2 ch (declared)
```

- Art table: `4 + 10 * 36 = 364 B`. Payloads: `10 * 67,360 = 673,600 B`.
  Section: **673,964 B**, which is 99.6% of the image.
- `records+frames` 1,150 B: 10 records at 36 B of core each (360 B) plus 790 B
  of frames — `ARTIST` 80, `CREDIT` 320, `LABEL` 80, `RELEASED` 80, `TAGS` 70,
  `AUDIO` 160 (10 x 16, §7.6). No record in this catalog carries `ISRC` or
  `USER`. The per-record thumbnails are gone, so the record section is what
  the music's metadata costs and nothing more.
- Image: **676,908 B** for 10 releases. Each further release adds **67,396 B**
  (67,360 of pixels + 36 of entry) plus a few hundred bytes of strings and
  record frames, not 67,360 x its track count.
- The audio itself is NOT here: 10 assets, 56.7 MB, referenced by content
  address (`audio/<sha256>.mp3`) and never inlined. The pack pays 16 B per
  record (`AUDIO`: 12 payload + 4 header) to name the id and nothing for the
  bytes.
- `sha256 a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b`
  — identical from independent packs (`tools/rust/tests/test_pack.rs` plus the
  committed file, so three hashes; and the `check` path re-derives it).

**The ceiling this catalog is measured against.** The flashing tool writes
the **firmware image** into the internal MRAM, and it refuses anything larger
than the application window:

- `FLASH_BASE = 0x00410000`, `FLASH_END = 0x00530000`,
  `APP_MAX_SIZE = FLASH_END - FLASH_BASE = 1,179,648 B (1.125 MiB)`
  — `FIRMWARE/AP510DL_TEMPLATE/tools/ap510l_flash.py:21-23`, matching the
  hardware table's application base/end (`FIRMWARE/AP510DL_TEMPLATE/docs/HARDWARE.md:14-15`)
  inside a 2 MiB MRAM (`docs/HARDWARE.md:13`).

That window bounds the **firmware image**. The catalog is not in it: it ships
to block storage (eMMC on the AP510DL EVK, ultra-low-power NAND in the
product), which is gigabytes. `DEFAULT_BUDGET` is therefore a *storage* policy
cap (8,388,608 B), and the window applies only to the deliberate inline path —
which **now accepts this catalog**:

```
  676,908 B pack
1,179,648 B APP_MAX_SIZE
  502,740 B free (42.6%), so `--budget 1179648` exits 0 and writes the same bytes
```

Both sides of that gate are asserted, not avoided:
`tools/rust/tests/test_pack.rs::committed_shipped_image_arithmetic_pins_the_budget`
runs the fitting pack (exit 0, byte-identical image) and then a budget one
byte short, which must still exit 1 and name the pack's size. Inlining
remains opt-in: fitting the window is not a reason to put a catalogue in the
firmware image, and the window is still the last constraint. The ordering that
puts it last (panel -> legibility -> capacity -> transport) is
`docs/BUDGET.md` §1 and `KIN-AGENTS/docs/GROUNDWORK.md`, "Storage topology";
this section only records what the arithmetic is, not why it is ordered that
way.

**There is no 64 MB NOR in the hardware record.** The MRAM is 2 MiB; the only
64 MiB (`512 Mbit`) part in the BOM is volatile PSRAM on MSPI0, listed as
"volatile scratch" (`FIRMWARE/KIN-v2/KIN_Apollo510D_Lite_Template/docs/HARDWARE.md:31`),
which cannot hold a catalog across power cycles. The non-volatile store for
"music, metadata, cover art" on the KIN-v2 device is a 7.84 GB eMMC
(`docs/HARDWARE.md:30`). So the catalog belongs in block storage, and any
statement of the form "the pack is small against a 64 MB NOR" has no device
behind it in this tree.

**Storage options, and their cost.** The ten-song image changed the arithmetic
that this table used to decide: the shipped image now fits the window, so the
three alternatives below are options nobody needs rather than fixes for a
refusal.

| Option | Art bytes | Image | vs the 1,179,648 B window | Cost |
|---|---|---|---|---|
| **as shipped** (176 + 52, RGB444, block storage) | 673,964 | 676,908 | 502,740 free — inline possible, not done | none; this is the design |
| 144 + 48, inline (the stopgap, tried and reverted) | 461,164 | 464,088 | 715,560 free | `leafos/src/pack.c:385-386` draws nothing at 144, and the detail face loses 32 px for a tooling buffer |
| 176 + 52, art moved out by hash | 364 (table only) | ~3.3 KB | 1,176,360 free | a format + read-path change, not a budget tweak |
| two sizes, RGB222, one byte per pixel | 337,164 | 340,088 | 839,560 free | breaks the dither-at-blit rule (§13.3) and stores panel levels, so the picture is wrong to buy a fit nobody needs |

Neither half of the image is where the space goes any more: the pack is
676,908 B and the audio beside it is 56.7 MB, addressed by content
(`audio/<sha256>.mp3`) and shared with the website. Moving art to block
storage as **content-addressed objects keyed by the release's
`cover_sha256`** — the shape audio already uses — would shrink the image to a
few KB, and it is a format decision with its own read path, not a budget
tweak. Until it lands, the pack carries its pixels inline and the window is
not the constraint.

### 13.7 Gates

- `ctest` `test_art` (`tests/test_art.c`, 333 checks): the copy path for both
  kinds, the size query, `SMALL` with geometry written and not one byte,
  `MISSING`, `CRC` (size mismatch, zero edge, wrong format, non-zero
  reserved), `BOUNDS` (payload before the table's end and past the record
  section), `ARG` **including the geometry out-params** — a NULL catalogue
  must report `0, 0, 0`, while a NULL geometry pointer is the one case that
  cannot and is asserted to leave the other two untouched; the two sizes
  differ in both dimensions; every stored channel is 4 bits; the tile is not
  a crop of the medallion; an image with no art section still opens;
  `pica_frame_is_known(0x0009) == 0`. Every refusal is checked against a
  sentinel-filled buffer.
- `ctest` `pica-rust` (`tools/rust/tests/test_pack.rs`): one entry per covered
  release (10), one 176x176 medallion and one 52x52 tile each, no record
  carrying art, stored pixels equal to §13.4's pipeline reimplemented
  independently in the test (the "RGB444, not dithered" gate), the tile
  differs from both a centre crop and a resize of the medallion, and the
  shipped image's size, the storage budget and the inline-window arithmetic
  are all pinned as goldens. The crop and resize controls are built from the
  **wire's** dimensions, with an assertion that the file's own `ART_KINDS`
  constants equal them, because a mis-strided read makes those controls pass
  for no reason.
- `ctest` `pica-rust-cli` (`picapack --selftest`): byte-identical repacks,
  one entry per covered release with both artefacts, the entry count
  independent of the record count, and the two named refusals (a malformed
  cover hash, a cover hash with no asset row).
- `ctest` `library-purity`: `src/art.c` adds no external symbol (its only
  calls are through the caller's `pica_io_t`) and no float.
- `ctest` `picauthor-cli` (`picauthor --selftest`): the seeded master and its
  JSONL export pack identically, the art entry set matches exactly the
  releases with a cover row, and a synthetic release's cover yields one entry
  shared by both of its records.

### 13.8 Not in this change

- **No dither anywhere.** By contract: dither at blit (`leafos` CATALOG.md
  §3.6).
- **No rescale.** Neither artefact is derived from the other at draw or pack
  time (§13.4).
- **No image decoder, and no real art.** Every cover asset is a 0-byte
  stand-in, so the pictures on the wire are hash-derived patterns, not sleeves
  (§12.5, "Covers"). Replacing `cover_source()` with a decoder leaves the
  wire, the accessor and both refusal paths unchanged.
- **No compression.** Art is stored; LZSS/entropy codecs are a later format
  decision with their own decode state.
- **No third size, and no per-kind skip mask.** The entry is fixed at two
  descriptors because that is the shape the two interfaces draw; a third size
  is a format decision, not a tweak, and would need its own table layout
  (§7.5).
- **No art in this change's scope beyond the numbers.** The catalogue became
  ten songs with real audio, so every count on this page moved (10 releases,
  10 records, 676,908 B); the art pipeline itself did not. `docs/THUMBS.md` is
  superseded in full and is left as history in git.

## 14. The AUDIO frame

Source: `docs/AUDIO.md:1-316`, absorbed and condensed. The `AUDIO` wire layout
is §7.6 and its breaking v3 amendment is §11.1. Every recording the seeder
writes declares its codec, sample rate and channel count (the `recording`
row's three nullable fields in the JSONL master), derived from the recorded
fixture — so the shipped pack states what the bytes are and the packer's
documented default is not load-bearing (§14.6). **Nothing here decodes
audio**: the MP3 decoder and the playback queue are separate stages, and this
section only makes a record able to say what its bytes are.

### 14.1 The problem, in one line

The fixed core carries `audio_asset` — an id — and nothing else (§6). An id
says *where* bytes are, never *what* they are, so before this frame no decoder
could be parameterised from the catalog at all: a client could find the audio
and still not know the codec, the rate, the bit depth or the channel count.
V1's slot record did carry them (`FIRMWARE_0/src/kin_catalog.h:83-86`:
`channels`, `audio_format`, `sample_rate`, `block_size`), and
`KIN-AGENTS/docs/GROUNDWORK.md` §5.1 item 3 named losing them as decisive for
the decoder stage.

### 14.2 The frame, and its sizing arithmetic

Registered id `0x000A`, not repeatable, 12 payload bytes, 16 on the wire with
the 4-byte frame header. Fields, offsets and units are §7.6; the table is not
restated here, because a second copy is how the two halves drifted before.

```
AUDIO per record:  4 (id u16, size u16) + 12 (payload) = 16 B
shipped:           10 x 16                            = 160 B
image total:       676,908 B (10 releases, 10 audio assets)
```

That is **160 B of the image — 0.02% of it**. The art table is the pack:
673,600 B of pixels for ten releases (§13.6), so audio METADATA is not a budget
question at all. The audio BYTES are a different matter: 56.7 MB, referenced
by content address and never inline (§15), because the inlining window is
1,179,648 B.

The frame is **not** stamped out of the core's `duration_s` or any other
existing field: a decoder needs four values the format did not have — codec,
channels, bits_per_sample and sample_rate — and `duration_s` (§6) is a
display length in whole seconds, not a rate.

### 14.3 The codec enum: seven codecs plus NONE

```
AUDIO (0x000A, full enum, u16 LE):
0  NONE   this record states no audio metadata at all
1  MP3
2  WAV PCM
3  FLAC
4  AAC    (reserved wire value until its crate lands)
5  Opus   (reserved wire value until its crate lands)
6  Vorbis
7  ALAC
```

The value is a `u16 LE` (0..7 legal; anything above ALAC is corrupt). The
device's only decoder today is **minimp3** (`noctilio/src/codec/mp3_embedded.c`);
values 4..7 are reserved values that a reader validates (codec range and
legal bit depth) but cannot decode until their crates land (WP-E). Legal
`bits_per_sample` per codec is the table in §7.6.

Consequences worth stating:

- **An unknown codec is a refusal, not a fallback.** `codec > 7` is
  `PICA_ERR_CRC` (§14.5): no decoder may be handed a value the firmware
  cannot honour.
- **A codec NONE frame carries no parameters.** `channels`, `bits_per_sample`,
  `sample_rate` and `asset` must all be `0`, and so must the core's
  `audio_asset`; codecs 1..7 require non-zero, legal values.
- **Widening the enum is a wire change with a decoder behind it**, not a
  constant edit: v3 widened it on the one `AUDIO` frame (§11.1), and each new
  codec still needs a decoder that passes a test.

### 14.4 Bare Hz, and refusal is not a default

**Units.** `sample_rate` is a Hz count: `44100`, never `44`, `44.1` or `44k`.
The format is integer-only and has no unit field, so the only defence against
a kHz/Hz mix-up is that the unit is stated once here, once in §7.6 and once in
the header — and that the reader refuses `0`. A rate of `44100` at 1 kHz
interpretation would be silent garbage; there is no plausible decoder-side
correction, so the unit is part of the contract.

**A record without audio metadata is a REFUSAL for playback, not a default.**
This is the rule that matters most:

| State | Meaning | Client behaviour |
|---|---|---|
| no `AUDIO` frame (`PICA_ERR_MISSING`) | the record states nothing | refuse playback |
| `codec = NONE` (all fields zero) | the record states it has no audio | refuse playback |
| `codec = 1..7`, `asset = 0` | corrupt frame (`PICA_ERR_CRC`) | refuse playback |
| `codec = 1..7` with `asset != 0` | parameters complete | decode with that codec/channels/bits/rate |

**How the asset id is derived (it is a content address, not a row number).**
`asset` is the **first four bytes of the audio's sha256, big-endian**, and `0`
is reserved for "no audio":

    asset = int(sha256[0:8], 16)          # 0 is refused at authoring time

This was previously implied by the phrase "content-addressed id" and never
written down, which is why every frame in an earlier catalogue carried `0`
while the store held a hash: the exporter wrote `"audio": 0` unconditionally
and the packer only checked that the hash had an asset row. `picapack` now
refuses a declared hash whose id does not match its first four bytes, or which
is zero, so "declared parameters, no bytes" cannot be emitted by accident
again; it also refuses any codec 1..7 record with asset 0. The full digest
stays in the master and in `fixtures/catalog.assets.json`, and the **same key
names both media**: `audio/<sha256>.<ext>` (ext per codec, §7.6;
`audio/<sha256>.mp3` for the shipped MP3s) is the path on the board's eMMC and
the object key on R2. A host resolves the 32-bit id through that manifest; it
never has to guess or re-hash.

Every "no metadata" case is a refusal, and the reader never fills one in:
`pica_audio_at` writes not one byte on `MISSING`, so a caller that passed a
zero-initialised `pica_audio_t` reads codec NONE (the value `0` already
means NONE) rather than MP3. Guessing here would be the worst possible
failure — a decoder handed a default rate and channel count produces noise,
not an error.

### 14.5 Reader contract (authority: `include/pica/pica.h`)

`int pica_audio_at(const pica_cat_t *cat, const pica_rec_t *rec,
pica_audio_t *out)` in `src/audio.c`:

| Case | Returns | Writes |
|---|---|---|
| one `AUDIO` frame, self-consistent | `PICA_OK` | codec, channels, bits_per_sample, sample_rate, asset |
| no `AUDIO` frame | `PICA_ERR_MISSING` | **nothing** — codec stays NONE |
| any malformed/self-disagreeing frame: wrong size; codec > 7; NONE with any non-zero field; codec 1..7 with channels outside 1..2, illegal bits, rate 0 or asset 0; asset differing from the core's; or a repeated `AUDIO` frame | `PICA_ERR_CRC` | **nothing** |
| payload outside the image | `PICA_ERR_BOUNDS` | **nothing** |
| NULL catalogue, NULL record, NULL `out` | `PICA_ERR_ARG` | **nothing** |

There is no fallback and no dual-frame preference: the stricter refusals are
deliberate:

- **a second `AUDIO` frame is refused.** `ARTIST` and `CREDIT` are repeatable
  and order-significant; a decoder handed two parameter sets would have to
  guess, so `AUDIO` is a singleton with teeth.
- **codec NONE carries no parameters, and codecs 1..7 carry all of them.**
  A NONE frame with any non-zero field is a contradiction, not a preference.
- **the frame's `asset` must equal the core's `audio_asset`.** The packer
  writes one value into both places, so packer output can never trip this;
  hand-edited or corrupted images can, and should.

`pica_frame_is_known(0x000A)` is 1 (`src/reader.c`), which is what makes the
frame addressable through `pica_frame_at`/`pica_frame_bytes` at all. No
second audio-frame id is registered.

The accessor uses the public frame API only — it shares no private helper with
`src/reader.c`, the same way `src/art.c` keeps its own bounded read — and it
is integer-only, heap-free and clock-free like the rest of the library
(`tests/check_purity.cmake` gates that; `src/audio.c` adds no external
symbol).

### 14.6 Where the values come from, and the shipped census

**The master carries them.** Every `recording` row of the JSONL master has
three nullable fields:

| Column | Values | NULL means |
|---|---|---|
| `recording.audio_codec` | `MP3` / `NONE` | not declared |
| `recording.audio_sample_rate` | **bare Hz** (`44100`) | not declared |
| `recording.audio_channels` | `1` (mono) / `2` (stereo) | not declared |

`export` writes every row's full field set (`tools/rust/src/rows.rs`), so a
field is the only way a value can reach the review surface — that is why the
fields exist rather than the packer re-deriving anything. `rows_to_master`
(`tools/rust/src/master.rs`) emits the three keys on a track **only where the
row carries them**, so a hand-written master that omits them still packs.

The seeder writes all three for every recording it creates
(`tools/rust/src/author.rs::seed_release`), from the recorded fixture:

| Field | Source in `fixtures/discogs/<slug>.json` (or the fixture set) |
|---|---|
| `audio_channels` | `formats[].descriptions`: **`Mono` → 1**, otherwise **2** |
| `audio_codec` | the fixture set's encoder descriptor: **MP3**, the only codec the device decodes (minimp3) |
| `audio_sample_rate` | that same descriptor: **44100** (bare Hz), which is what the audio stand-in's byte count states |

The twenty-release fixture set used to derive a channel count from Discogs'
pressing notes (four pressings mark `Mono` and held 28 of its 213 records).
That rule is retired for the shipped catalogue: **the bytes are now the
authority.** `picauthor fetch` encodes each track itself and the frame states
what the encoder produced, so a mono track is mono because it was encoded
`-ac 1`, not because a pressing description said so. The rule remains
recorded here because a hand-written master may still take it: Discogs marks a
mono release **positively**, and a CD is Red Book 16-bit/44.1 kHz stereo by
definition, so *absence of a Mono marking means stereo for this set*. That
sentence is the whole derivation, it lives in `fixture_audio_channels`
(`tools/rust/src/author.rs`), and a fixture that states **both** tokens is refused
rather than resolved by precedence.

The audio stand-in's byte count is the same descriptor in numeric form:
`duration_s × 44100 × channels × 2` B of decoded PCM (176,400 B/s for stereo),
so the rate and the channel count cannot drift from the stand-in the seeder
mints. **Units:** `audio_sample_rate` is a Hz count in the master exactly as on
the wire: `44100`, never `44`, `44.1` or `44k`. There is no unit conversion on
either path, which is the point.

**The packer's rules, and its retained default.** The packer
(`tools/rust/src/audio.rs`, `audio_descriptor`) emits exactly one 12-byte
`AUDIO` frame per record: an explicit `NONE` carries codec 0 with all-zero
fields, and codecs 1..7 carry their codec, channels, `bits_per_sample`, rate
and asset. Frames follow the `USER` frames, and the track's `audio` id is
written into both the core and the frame. Values are **derived from the
master, never from a literal in the packer**:

| Source | Codec | Rate | Channels | Bits | Census says |
|---|---|---|---|---|---|
| track declares `audio_codec` / `audio_sample_rate` / `audio_channels` (and `audio_bits_per_sample` where required) | as declared | as declared (Hz) | 1 or 2 | declared; MP3 defaults to 16 | `declared` |
| track declares nothing | MP3 | 44100 | 2 | 16 | `packer default: the master declares nothing` |

The defaults stay for a hand-written or third-party master (MP3 at 44.1 kHz
stereo, 16-bit output — the fixture set's encoder and the device's only
decoder), provided the record names a non-zero asset id; asset 0 for codecs
1..7 is refused. Non-MP3 codecs require `audio_bits_per_sample` explicitly
because WAV/FLAC/ALAC have several legal widths. They are **not** load-bearing
for our seed: the census printed by `pack` reports which records took them, so
the claim is a number in the output rather than a sentence in a doc.

**Accepted inputs and no conversion.** `picapack` does not sniff or transcode
audio bytes; `audio_codec` is a declared master field. Accepted names are
`NONE`, `MP3`, `WAV`, `FLAC`, `AAC`, `OPUS`, `VORBIS` and `ALAC` (the wire
enum; 4..7 reserved values). The MP3 authoring path (`picauthor fetch`)
decodes the downloaded stream with `ffmpeg` to raw interleaved S16 PCM and
encodes the MP3 with the owned kin-lib `mp3` engine (MPEG-1 Layer III CBR,
`mp3::encode`) — no LAME sidecar.

It **refuses** (named reason, non-zero exit) rather than inventing: an unknown
codec, codec NONE carrying a rate/channel count/bits/asset, a codec with a
zero rate or a channel count outside `1..2`, illegal or missing bits for a
non-MP3 codec, any codec 1..7 record with asset 0, or an asset id that is not
a `u32`. The authoring gate refuses the same values earlier, naming the row
instead of a byte offset (`tools/rust/src/author.rs::check`).

**The shipped census, as packed.** `picapack pack` (and `picauthor pack`)
prints it with the section table:

```
  audio          10 record(s) x MP3/16-bit/44100 Hz/2 ch (declared)
```

All ten are stereo because all ten were ENCODED that way by
`picauthor fetch` (`ffmpeg -ac 2 -ar 44100` decodes to raw S16 PCM, then the
owned kin-lib `mp3` encoder writes 128 kbps MPEG-1 Layer III stereo), and the
`AUDIO` frames state what the bytes are (MP3 output width 16). The old fixture
set declared a mono/stereo split derived from Discogs' pressing notes; once
real audio exists, the encoder is the authority, not the pressing
description. A recording that is genuinely mono would be encoded mono
(channel count 1) by the same path and the census would show it.

**What the seed guarantees, and what absence still means.**

- **Every seeded recording row declares all three.** This is asserted, not
  assumed: `tools/rust/tests/test_audio_authoring.rs::seed_all_declares_the_descriptor_on_every_recording_and_channels_match_the_fixtures`
  and `tools/rust/tests/test_pack.rs::committed_records_carry_one_audio_frame_each_and_the_census_is_recorded`
  fail if a row loses one.
- **Absence in a hand-written master is still a loud refusal for playback.**
  The packer may apply its documented default so such a master still packs
  (with a non-zero asset id), but a record with no `AUDIO` frame, or with
  `codec = NONE`, is refused by the reader (§14.4). A default on the packer
  side never becomes a guess on the decoder side.
- **The mono split is a data fact, not a doc claim.**
  `tools/rust/tests/test_audio_authoring.rs` re-derives every recording's
  descriptor from `fixtures/discogs/seed-*.json` and compares it with the
  seeded rows, and `tools/rust/tests/test_pack.rs::committed_records_carry_one_audio_frame_each_and_the_census_is_recorded`
  keeps the "every record contributes exactly one row from the enum" invariant.

### 14.7 Gates

| Gate | What it proves |
|---|---|
| `ctest --preset host-debug` → `test_audio` | the 12-byte payload / 16-byte wire AUDIO sizing, fields in order, all legal codec/bits vectors (MP3, WAV, FLAC, AAC, Opus, Vorbis, ALAC), NONE zeros, repeated-frame refusal, illegal codec/channels/bits/rate/asset-0/mismatch, OK / MISSING / CRC / BOUNDS / ARG, v2 refusal with `PICA_ERR_VERSION`, and that every refusal writes not one byte of the caller's struct (`tests/test_audio.c`, 348 checks) |
| `picapack --selftest` inside `pica-rust-cli` | byte-identical repack, one 12-byte AUDIO frame per record, explicit NONE zero frame, non-MP3 records carrying the same single frame, frame asset == core asset, declared values win over defaults, the provenance split reported (default / declared), and the audio refusals named |
| `picauthor --selftest` | every seeded recording declares MP3/44100/<ch>, the channel count comes from the fixture (`Mono` → 1, unstated → 2, both refused), the re-exported JSONL carries the fields, and an `AAC` codec is refused with the row named |
| `pica-rust` (`tools/rust/tests/test_pack.rs`, `tests/test_audio_authoring.rs`) | a second implementation parses the shipped pack and checks the census against the fixtures, the per-record byte cost, the frame/core agreement, the derivation from a master that declares other values, that every seeded recording row declares its descriptor, and that the packer's own census reports zero defaulted records for our seed while still reporting `packer default` for a master that declares nothing |
| `test_audio_authoring` (`tools/rust/tests/test_audio_authoring.rs`) | the authoring path end to end: `seed-all` writing all three on 213 recordings, the channel count matching each fixture's `formats[].descriptions`, a re-export carrying them on every recording row, byte-identical reseed, and the fallback still applying to a hand-written master |
| `library-purity` | `src/audio.c` adds no heap/RNG/clock/libm/stdio symbol and no float, like every other source file |

### 14.8 Not in this change

- **No decoder and no playback.** This stage makes a record able to describe
  its audio; the MP3 decode path and the queue are separate stages
  (`KIN-AGENTS/docs/GROUNDWORK.md` §5.1 items 4–7). Codecs 4..7 are wire
  values only until their crates land (ADR 0007 WP-E).
- **No `block_size`.** V1 carried a 16-bit ADPCM block alignment
  (`kin_catalog.h:86`); MP3 is a bitstream, not a block codec, so there is
  nothing for that field to mean here. If a block codec is added, it comes
  with its own amendment and its own decoder.
- **No bitrate, no gain, no ReplayGain, no gapless/encoder-delay fields.**
  None of them parameterises minimp3's decode call, and every one would be a
  value the packer could only guess.
- **No audio bytes in the image.** Assets stay separate blobs addressed by id.
  The ten shipped fixtures DO provision audio: every recording carries a real
  `audio_asset` and a matching `audio/<sha256>.mp3` (§15).
- **No rate other than the fixture set's 44.1 kHz.** The master can express
  any bare Hz count the wire can carry and the packer packs whatever a track
  declares (`tools/rust/tests/test_pack.rs::declared_audio_values_are_derived_not_constant` packs 48 kHz
  mono), but no recorded fixture states a different rate, so none is invented.

## 15. The audio bytes and their manifest

Source: `docs/AUDIO-ASSETS.md:1-200`, absorbed and condensed. §14 is the
frame: what a record states about its audio. **This section is the other
half** — where the audio actually lives, how its 32-bit id is derived, and how
a host turns that id into a file without hashing anything.

The one-sentence version: **the image carries ids, never bytes.** The shipped
catalog's audio is 56.7 MB; the image that references it is 676,908 B
(`docs/BUDGET.md` §2).

### 15.1 The id rule

`core.audio_asset` and the `AUDIO` frame's `asset` are the **first four bytes
of the audio's sha256, big-endian**, and `0` is reserved for "no audio":

```
asset = int(sha256[0:8], 16)      # 0x00000000 is refused, see below
```

Consequences, all of them deliberate:

- **It is not a row number.** The id is a function of the bytes alone: two
  catalogs that reference the same master name the same id, and no database
  sequence can disagree with the file.
- **`0` means "no audio", not "asset zero".** A hash beginning `00000000`
  cannot name its asset, so both the authoring path and the packer refuse it
  (`tools/rust/src/master.rs::content_asset_id`; `picapack` refuses a declared hash whose id
  does not match its first four bytes, or is zero). A codec 1..7 record with
  `asset = 0` is refused at the wire (`PICA_ERR_CRC`) and by the packer; only
  codec NONE carries asset 0 (§7.6, §14.4).
- **4 bytes is a lookup key, not a digest.** Two different masters collide with
  probability ~2^-32 per pair; the full sha256 stays in the master and in the
  manifest, and a host that needs certainty compares it after the lookup
  (§15.4).
- **Nothing on the wire carries the full digest.** The frame is exactly 16
  bytes with the payload (§7.6); a 32-byte hash on every record would cost
  320 B here, and 6,816 B in the 213-record seed, to say what the manifest
  already says. §14.3 states the rule; this section states the storage it
  implies.

### 15.2 The manifest: `fixtures/catalog.assets.json`

One JSON object, one entry per vendored asset, ordered by release title:

```json
{
  "assets": [
    {
      "id": 3033238804,
      "sha256": "b4cb8d142a11cd0530d97de0102f9ea485bad0ee40200076b50d982e1456ee94",
      "key": "audio/b4cb8d142a11cd0530d97de0102f9ea485bad0ee40200076b50d982e1456ee94.mp3",
      "bytes": 7407116,
      "duration_s": 462.866667,
      "release": "A Love Supreme",
      "artist": "John Coltrane",
      "title": "Part I - Acknowledgement",
      "encoded": {"bitrate": "128k", "channels": 2, "codec": "MP3",
                  "sample_rate": 44100}
    }
  ]
}
```

| Field | Why it is in the manifest |
|---|---|
| `id` | the 32-bit value the wire carries (§15.1); `int(sha256[0:8], 16)` |
| `sha256` | the full content address: the file's name, and the check a host does after a lookup |
| `key` | the SAME string on both media (§15.3) — the only path a client needs |
| `bytes`, `duration_s` | what a player and a size pre-flight need before opening the file |
| `release`, `artist`, `title` | human audit: which song this id is, so a wrong match is visible without decoding |
| `encoded` | the descriptor the `AUDIO` frame must state; `tools/rust/tests/test_pack.rs` checks the wire against it |

`fixtures/audio/provenance.json` is the deeper audit behind the manifest — for
each digest, the Discogs video it was resolved from, the resolution strategy
(`videos[]` match or search fallback), the recording id it was attached to and
the ffprobe facts. The manifest says *what is*; provenance says *where it came
from*.

**How the manifest is maintained: it is DERIVED, never hand-edited.**
`picauthor manifest --master fixtures/catalog.seed.jsonl` writes
`fixtures/catalog.assets.json` from the JSONL master and the provenance, and it
calls `content_asset_id` in `tools/rust/src/master.rs` rather than re-deriving
it — one function, so a manifest and a pack cannot disagree about what an id
means. `picauthor fetch` writes the `asset` row and the recording's
`audio_sha256` / codec / rate / channels / duration, plus
`fixtures/audio/provenance.json`; `manifest` projects them.

This was a hand-maintained file until it was caught in review: the doc claimed
a generator that did not exist. Either half would have been worse than the
fix — a claimed-but-missing tool, or a file that silently drifts from the
store it describes.

Three independent checks hold it to the wire, so the relation between an id,
its digest and its records cannot drift silently:

- the packer refuses a hash with no `assets` row and refuses a declared id
  that is not the hash's first four bytes, or is zero
  (`tools/rust/src/pack.rs`);
- `tools/rust/tests/test_pack.rs::committed_records_carry_one_audio_frame_each_and_the_census_is_recorded` asserts the
  manifest's id set equals the wire's (so an entry that outlives its record
  fails), that each `id` equals `int(sha256[:8], 16)`, and that each `key` is
  `audio/<that sha256>.mp3`;
- `tools/rust/tests/test_author.rs::committed_master_carries_the_vendored_audio`
  asserts every `audio_sha256` in the committed master is a manifest member
  whose file exists and hashes to its own name.

What those checks do NOT read is the manifest's descriptive columns: `release`,
`artist`, `title`, `bytes`, `duration_s` and the `encoded` block. No gate
compares them to the store, to `provenance.json` or to the file, so a
mislabelled title or a stale byte count on a live id passes. That is the exact
cost of a manifest whose descriptive half is not derived, and it is why the
fields are duplicated in `provenance.json` (which `picauthor fetch` writes) — a
reader who needs a machine-written byte count reads that, not this file.

`fixtures/audio/selection.json` records the track -> video decision.

### 15.3 One key, two media

The eMMC path and the R2 object key are the **same string**:

```
manifest key    audio/b4cb8d14....mp3          <- canonical, no leading slash
eMMC (device)   /audio/b4cb8d14....mp3         <- filesystem path = "/" + key
R2  (website)   audio/b4cb8d14....mp3          <- object key = key
```

The leading slash belongs to the FILESYSTEM, not to the key: it is the one and
only difference between the two media, and keeping it out of the manifest is
what makes `key` usable on both.

That is the whole integration. A host that holds `(id, sha256)` from the
manifest can provision the device from the object store with a copy, and a
client that holds only `id` can ask the manifest for the key and read either
medium. Nothing about the bytes — bitrate, duration, channels — is inferred
from the path; those live in the `AUDIO` frame and the manifest.

The naming rule is `audio/<sha256>.<ext>` (ext per codec: mp3/wav/flac/aac/
opus/ogg/m4a, §7.6; the shipped files are `.mp3`): lowercase hex, no
subdirectories, no release or track name in the path. A file whose bytes change is a different
file with a different name, so a stale client can never read a replaced master
under an old key: the id would no longer match the name.

Audio is **never inline**: no pack section holds audio bytes (§7.5 covers art;
there is no audio payload section at all), so the image is transport-bound by
art and metadata only. This is the same shape §13.6 names as the destination
for art, already realised for audio.

### 15.4 Resolving an id without re-hashing

Read, in this order:

1. `pica_audio_at(cat, rec, &audio)` — gives `audio.asset` (and refuses on a
   missing/malformed frame, or when the frame and the core disagree; §14.5).
2. `asset == 0` -> refuse playback. There are no bytes.
3. Look `asset` up in the manifest's `id` column -> `key`, `sha256`, `bytes`.
   This is a **dictionary lookup on a 4-byte key**; nothing is hashed, and the
   whole 56.7 MB does not have to be read.
4. Open `key` on whichever medium serves it (eMMC path or R2 object) and read
   `bytes` bytes.

Re-hashing is only needed when the caller does not trust the medium: after a
download, a host can check the file against the manifest's `sha256` once and
record the result. It is an integrity check, **not** part of resolving an id —
which is the point of the key being an id rather than a digest.

`tools/rust/tests/test_pack.rs::committed_records_carry_one_audio_frame_each_and_the_census_is_recorded`
checks the id from the manifest is the id on the wire and in the core, and
checks the id is `int(sha256[:8], 16)` per record, so a manifest that disagrees with the image
fails the gate rather than sending a device to the wrong file.

### 15.5 The shipped assets

Ten songs, one per release, **56,683,742 B (56.7 MB)**, all MP3 / 44100 Hz /
2 ch. The list, with digests, is §12.2.

Sizes are real bytes on disk, not estimates: each row's `bytes` is cross-checked
against `fixtures/audio/mp3/<sha256>.mp3` by
`tools/rust/tests/test_author.rs::committed_master_carries_the_vendored_audio`,
which also recomputes the digest.

**Rights.** These are commercial masters located through Discogs' video links,
decoded with `ffmpeg` and encoded with the owned `lib-mp3` encoder to a
development fixture format. The pack references them by content hash;
shipping them is a licensing decision, not an engineering one
(`picauthor fetch`, "Rights" §12.2). The bytes under
`fixtures/audio/mp3/` are gitignored for that reason — the manifest, the
selection and the provenance are committed, the masters are not.

### 15.6 Gates that hold this

| Gate | What it pins |
|---|---|
| `tools/rust/tests/test_pack.rs::committed_records_carry_one_audio_frame_each_and_the_census_is_recorded` | frame `asset` == core `audio_asset`, every value non-zero and equal to a manifest id; each record's `(codec, channels, rate)` and `asset` equal the recorded provenance; one 16-byte `AUDIO` frame per record (160 B for ten), against a 1,150 B records+frames section |
| `tools/rust/tests/test_author.rs::seed_all_reseed_is_idempotent_and_pipeline_reproduces_the_committed_catalog` | the committed JSONL is reproduced by the pipeline, so the digests in it are machine-produced |
| `tools/rust/tests/test_author.rs::committed_master_carries_the_vendored_audio` | every `audio_sha256` is a file on disk whose content hashes to its own name |
| `tools/rust/src/pack.rs` refusal | a declared hash whose id is not its first four bytes, or is zero, cannot be packed |

## 16. Accessor vocabulary

Every name the reader exposes, with the declaration, the implementation and
what it answers. This is the **accessor half** of a render map and nothing
more: pica does not back-reference a consumer (`kin-engines/AGENTS.md`), so
the screen -> field half is `leafos` `docs/CATALOG.md`'s job and is not
written here.

Every row was verified by grepping the symbol in this tree — the pica header
and the source file — and a name that did not grep is absent from this table
rather than guessed. `grep -c` over header and sources is the check:
28 declared in `include/pica/pica.h`, 28 defined across the four sources, and
the two sets are equal (there is no accessor declared without an
implementation, and none implemented without a declaration).

| Accessor | Declared | Defined | Answers |
|---|---|---|---|
| `pica_open` | pica.h:183 | `src/catalog.c:75` | validate the image at `base`; fill the catalog header state |
| `pica_vocab_bytes` | pica.h:186 | `src/catalog.c:246` | byte size of the vocabulary table |
| `pica_roles_bytes` | pica.h:187 | `src/catalog.c:253` | byte size of the credit-role table |
| `pica_strings_bytes` | pica.h:188 | `src/catalog.c:260` | byte size of the string table (art section starts here) |
| `pica_art_bytes` | pica.h:189 | `src/catalog.c:293` | byte size of the release art section |
| `pica_records_bytes` | pica.h:190 | `src/catalog.c:306` | byte size of the record section |
| `pica_tags_len` | pica.h:193 | `src/catalog.c:180` | `TAGS` bitmask length in bytes for this catalog |
| `pica_crc32` | pica.h:196 | `src/catalog.c:55` | the header's CRC32 (IEEE) |
| `pica_record_at` | pica.h:216 | `src/reader.c:71` | record `index`'s fixed core, by walking from `records_off` |
| `pica_record_end` | pica.h:219 | `src/reader.c:114` | offset just past a record (core + frames) |
| `pica_frame_at` | pica.h:232 | `src/reader.c:144` | the `frame_index`-th frame of a record |
| `pica_frame_is_known` | pica.h:236 | `src/reader.c:126` | 1 if the id is registered (or user-defined) |
| `pica_frame_bytes` | pica.h:240 | `src/reader.c:182` | bytes of a frame's payload, bounded by frame and image |
| `pica_artist_count` | pica.h:252 | `src/reader.c:220` | how many `ARTIST` frames a record carries |
| `pica_artist_at` | pica.h:256 | `src/reader.c:241` | the `occ`-th `ARTIST` sid, in billing order |
| `pica_credit_at` | pica.h:260 | `src/reader.c:264` | the `occ`-th `CREDIT` role + sid |
| `pica_label` | pica.h:264 | `src/reader.c:288` | the `LABEL` sid |
| `pica_released` | pica.h:267 | `src/reader.c:310` | the packed `RELEASED` date (y, m, d) |
| `pica_isrc` | pica.h:271 | `src/reader.c:335` | the 12 ASCII `ISRC` bytes |
| `pica_iswc` | pica.h:272 | `src/reader.c:351` | the 11 ASCII `ISWC` bytes |
| `pica_tag_bit` | pica.h:276 | `src/reader.c:367` | whether vocabulary bit `v` is set |
| `pica_user_at` | pica.h:282 | `src/reader.c:399` | the `occ`-th `USER` frame's name and value |
| `pica_release_art_at` | pica.h:317 | `src/art.c:117` | one release's `MEDALLION` or `TILE` pixels, or the size query (§13.5) |
| `pica_audio_at` | pica.h:359 | `src/audio.c:60` | one record's codec, channels, bits_per_sample, bare-Hz rate and asset id, from the one 12-byte `AUDIO` frame (§14.5) |
| `pica_string_fold` | pica.h:366 | `src/catalog.c:381` | the folded bytes of string `sid` |
| `pica_string_canon` | pica.h:368 | `src/catalog.c:398` | the canonical UTF-8 bytes of string `sid` |
| `pica_vocab_name` | pica.h:372 | `src/catalog.c:415` | the folded name of vocabulary entry `v` |
| `pica_role_name` | pica.h:374 | `src/catalog.c:430` | the folded name of credit role `r` |

Read with the refusals, not instead of them: `PICA_ERR_SMALL`, `_MISSING`,
`_CRC`, `_BOUNDS` and `_ARG` mean what §8, §13.5 and §14.5 say, and every one
of them writes nothing to the caller's buffer. A caller that treats a refusal
as a value has a bug, not a default.

## 17. What the gates prove, and what they do not

The pica gate (`ctest --preset host-debug`: the C reader suites plus the Rust
workspace `cargo test --locked`, 81 tests, and the two CLI golden rows) proves
the **packer** and the **authoring path** — a second implementation parses the
shipped bytes and compares them against the layout in §0–§7 — and it proves
**four literal sets in the documents**: the shipped size, the vendored audio
volume, the one-key-two-media shape, and the live pack digest. It refuses the
retired figures by name (`STALE` in
`tools/rust/tests/test_pack.rs::committed_docs_pin_the_shipped_image`).

It proves **no prose.** A passing suite is not evidence that a sentence in
this document is true; it is evidence that the bytes match the tables and that
the documents quote the measurements those tables imply. Every claim here that
a gate does not read is either derived from a `file:line` above or is listed
below as not established.

Not established by anything in this tree, and therefore stated as a question
rather than filled in:

- **Which interface draws which accessor.** That is `leafos`'s map, and this
  document deliberately has no screen names in it (§16).
- **What the packed-but-unconsumed fields are for.** §16 lists every accessor
  the reader exposes; whether a consumer calls one is not pica's business and
  is not asserted here.
- **The manifest's descriptive columns.** §15.2 states which gates read them:
  none do, and the section says so rather than implying coverage.
