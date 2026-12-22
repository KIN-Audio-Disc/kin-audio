# pica — the music-catalog format v3 library (project 3.0.0)

> The magpie genus — the bird that collects and files things. Owned in
> kin-engines; `leafos`, firmware and the website are clients, never owners.

Freestanding, integer-only, allocation-free: no float, no heap, no RNG, no
clock.

## What is in here

| Path | Role |
|---|---|
| `docs/CATALOG.md` | **the single authority** — the v3 wire contract (§0–§11, including the breaking v3 amendment §11.1) plus the master and seeding (§12), release art (§13), the AUDIO frame (§14), the audio bytes and manifest (§15) and the accessor vocabulary (§16). Code matches it byte for byte |
| `include/pica/pica.h` | the reader contract: vtable, catalog/record/frame cursors, typed accessors |
| `src/catalog.c` | image open + section sizes + string/vocabulary/role lookup |
| `src/reader.c` | record walk + frame iteration (unknown ids skipped by size) + typed getters |
| `src/art.c` | the release art accessor: copy `2*w*h` RGB444 bytes for MEDALLION or TILE, or refuse (missing / malformed / too-small cap) |
| `src/audio.c` | the AUDIO accessor: codec, channels, bits_per_sample, sample rate (bare Hz) and the audio asset id for one record; refuses missing / malformed / repeated frames with no fallback |
| `tools/rust/` | the owned Rust workspace (`kin-picapack`): library + `picapack` (packer) and `picauthor` (JSONL authoring path) binaries over the sibling `kin-lib` rlibs, zero third-party crates — byte-parity proven against the retired Python tools including the JPEG covers (`cargo test --locked`, `tools/rust/README.md`) |
| `tools/picauthor/README.md` | the `picauthor` command table: the JSONL master (`pica-master-jsonl` v1), the seeder, the pre-pack gates, the art/audio manifest and the audio fixture workflow (the binary lives in `tools/rust`) |
| `fixtures/catalog.seed.jsonl` | the shipped master — the one authoring authority: the ten songs, one `pica-master-jsonl` v1 header plus one `{"row", "table"}` line per row |
| `fixtures/master.sample.json` | the sample master the packer selftest packs twice |
| `fixtures/master.seed.jsonl` | the seeded-master review surface (single-release Kind of Blue example, exported JSONL) |
| `fixtures/discogs/kind-of-blue.json` | the original recorded fixture the single-seed path runs from with no network |
| `fixtures/discogs/seed-*.json` | the twenty verbatim Discogs responses forming the recorded catalog (see `docs/SEEDING.md`) |
| `fixtures/catalog.seed.jsonl` | the shipped catalog's review surface: the ten songs, exported JSONL |
| `fixtures/catalog.seed.pack` | the shipped device image, packed deterministically from the catalog (one 12-byte AUDIO frame on each record) |
| `fixtures/catalog.assets.json` | the audio manifest: `id` <-> `sha256` <-> `audio/<sha256>.mp3`, the key both media share (`docs/CATALOG.md` §15.2) |
| `fixtures/audio/mp3/<sha256>.mp3` | the real audio, named by its own digest (56.7 MB; gitignored bytes) |
| `fixtures/audio/provenance.json` | the audit trail for those bytes: source video, track, ffprobe facts, size |
| `docs/SEEDING.md` | **pointer** to `docs/CATALOG.md` §12 — the seeding operator doc (catalog table, fixture-first rule, token discipline, mapping rules, pruning, determinism proof) moved there |
| `docs/ART.md` | **pointer** to `docs/CATALOG.md` §13 — release art (the two sizes, RGB444, dither-at-blit, why neither size is derived from the other, the pipeline, the measured cost) moved there |
| `docs/AUDIO.md` | **pointer** to `docs/CATALOG.md` §14 — the AUDIO frame (fields and units, the two-value codec enum, the refusal table, the packer's derived values, the census) moved there |
| `docs/AUDIO-ASSETS.md` | **pointer** to `docs/CATALOG.md` §15 — where the audio BYTES live (the id rule, the manifest, one key two media, resolving an id without re-hashing) moved there |
| `tests/` | `reader-core`, `bounds-overflow`, `forward-frames`, `test_art`, `test_audio`, `library-purity` (C); the Rust workspace's own rows are `pica-rust` (`cargo test --locked`: packer, cover ingest, JSONL authoring, art manifest), `pica-rust-cli` (`picapack` golden row) and `picauthor-cli` (`picauthor` golden/refusal row). No Python runtime is required by the pica gate |

v3 is a fixed core (36 bytes per record: what every row draw needs) plus a
per-record frame section of `(id u16, size u16, payload)` — ID3-derived. An
unknown frame id is **skipped by its size, never an error**; ids
`0x8000..0xFFFF` are user-defined. Frames ship for `ARTIST` (repeatable,
billing order), `CREDIT` (repeatable, PRODUCER/WRITER), `LABEL`, `RELEASED`
(packed y/m/d), `ISRC`/`ISWC`, `TAGS` (vocabulary bitmask), `USER`
(`name_len` + folded name + value) and `AUDIO`.

`AUDIO` (`0x000A`, 12 payload bytes, 16 bytes on the wire) is the one
non-repeatable decoder-parameter frame: codec (`u16 LE`: `0` NONE, `1` MP3,
`2` WAV PCM, `3` FLAC, `4` AAC, `5` Opus, `6` Vorbis, `7` ALAC — 4..7
reserved until their crates land), channels (`u8`), `bits_per_sample` (`u8`),
sample rate in **bare Hz** (`u32`), and the audio asset id the core also
carries (`u32`). `NONE` carries all-zero fields; codecs `1..7` require
channels 1..2, legal bits (MP3 16; WAV 8/16/24/32; FLAC 8/16/24; AAC/Opus/
Vorbis 16; ALAC 16/24/32), a non-zero rate and a non-zero asset equal to the
core's `audio_asset`. A record without an `AUDIO` frame, or with codec NONE,
is a playback refusal, not a default guess (`docs/CATALOG.md` §7.6, §14.4).
The header wire `version` is **3**; v2 packs are refused (`PICA_ERR_VERSION`).

Art is **not** a frame: it rides a per-release section (`docs/CATALOG.md`
§7.5, §13) that stores each release's cover twice — a 176x176 `MEDALLION` and a
52x52 `TILE`, both RGB444, both undithered because dithering is the blit's
single pass (`docs/CATALOG.md` §13.3). Records carry no art, so the shipped
catalog's ten records over ten releases store ten copies of each size, not one
per track.

Audio **bytes** are never in the image. The record names a 32-bit content
address and the bytes live beside the image under `audio/<sha256>.<ext>`
(`.mp3`, `.wav`, `.flac`, `.aac`, `.opus`, `.ogg`, `.m4a` per codec;
`audio/<sha256>.mp3` for the shipped MP3s) — the same key on the board's eMMC
and in the website's R2 bucket, which is why no mapping table sits between
them (`docs/CATALOG.md` §7.6, §15.3). The shipped audio is 56.7 MB against a
676,908 B image.

The reader touches storage only through the caller-supplied block-device
vtable (`pica_io_t` — the V1 `kin_flash_io_t` shape: `read`/`write`/`erase`/
`capacity`/`erase_size`; the reader calls `read` and `capacity` only), so it
is host-testable against a RAM fake. The tests bind a RAM fake and never a
file.

## Build

```bash
cd kin-audio/pica
cmake --preset host-debug && cmake --build --preset host-debug
ctest --preset host-debug
# or from the Rust workspace directly
cd tools/rust && cargo test --locked
cargo run --locked --bin picapack -- --selftest
cargo run --locked --bin picauthor -- --selftest
```

The packer refuses (named reason, non-zero exit): duplicate ISRC, a track
pointing at a missing release, a tag outside the vocabulary, malformed
identifiers, unknown credit roles, empty durations, non-increasing ids, a
malformed cover hash, a cover hash with no asset row, an unknown audio codec
or an AUDIO value it cannot represent (including missing/illegal bits,
channels/rate contradictions, or any codec 1..7 record with asset 0), a
declared audio hash whose id is not
the hash's first four bytes (or is `0`), a pack over the
declared storage budget (default 8388608 = 8 MiB; `--budget 1179648` is the
opt-in inline path, where the flashing tool's application window applies — the
shipped 676,908 B pack now fits that window, though inlining stays opt-in,
`docs/BUDGET.md` §1, `docs/CATALOG.md` §13.6 — and it reports bytes per section plus
the audio census), rights shares not summing to 100 when present, and an asset
hash with no row.

## Authoring path

```bash
cd kin-audio/pica
BIN=build/rust/debug/picauthor                            # built by the gate
$BIN seed-all --dir fixtures/discogs --master /tmp/catalog.jsonl   # 20 fixtures, offline
$BIN select --master /tmp/catalog.jsonl --limit 10 \
        --out fixtures/audio/selection.json               # track <-> Discogs video
$BIN fetch  --master /tmp/catalog.jsonl \
        --selection fixtures/audio/selection.json         # download, attach
$BIN prune  --master /tmp/catalog.jsonl \
        --selection fixtures/audio/selection.json         # keep the ten songs
$BIN attach --master /tmp/catalog.jsonl                   # replay provenance.json (offline)
$BIN export --master /tmp/catalog.jsonl -o /tmp/catalog.seed.jsonl
$BIN pack   --master fixtures/catalog.seed.jsonl -o /tmp/catalog.seed.pack
$BIN manifest --master fixtures/catalog.seed.jsonl        # regenerate catalog.assets.json + art/
$BIN --selftest
```

(`picauthor` and `picapack` are built by the gate at
`pica/build/rust/debug/`; `cargo run --locked --bin picauthor -- …` from
`tools/rust` is the same binary.) `seed` seeds one release (default: the
`kind-of-blue.json` fixture); `seed-all` seeds the whole `seed-*.json` catalog
(twenty responses, 2,242 rows). The host tool is **offline only** — the
Python `--online` fetch was dropped with SQLite and is refused by name;
recording a new fixture is an operator step (`docs/SEEDING.md`).
`picauthor fetch` is the one step that needs the network, and only for a song
whose file is not already in `fixtures/audio/mp3/`; a file that is present is
skipped, and `picauthor attach` replays the recorded provenance offline, so
the committed catalog is rebuilt with no network
(`docs/CATALOG.md` §12.7, "Determinism proof").

The JSONL master (`pica-master-jsonl` v1: a header line plus one
`{"row", "table"}` line per row) is the one authoring authority; SQLite is
gone (`--db`, `migrate` and `.db` masters are refused by name). The master,
its canonical export and the deterministic packer agree byte for byte: the
seeded master and its JSONL export pack to the identical image, and packing
`fixtures/catalog.seed.jsonl` reproduces the committed golden. The Discogs
seeder runs from `fixtures/discogs/` with no network. Full command table and
gate list: `tools/picauthor/README.md`.
