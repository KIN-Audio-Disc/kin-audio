# kin-picapack — pica packer + picauthor (Rust)

The owned Rust workspace for the pica v3 packer **and** the JSONL authoring
path. It is the byte-parity port of the retired Python `tools/picapack/` and
`tools/picauthor/` tools while linking the sibling `kin-lib` rlibs, and keeps
every pica policy rule (the fold, the `pica-cover-ingest/1` admission contract,
the crop → box → RGB444 pipeline, the AUDIO descriptor rules, the JSONL master
mapping and the v3 wire packing) in KIN-owned code. Zero third-party crates;
no Python runtime and no Pillow anywhere in the pica gate.

## What is here

- `src/lib.rs` — library crate `kin-picapack` (crate name `picapack`).
- `src/bin/picapack.rs` — CLI binary `picapack`: `pack`, `check`, `--selftest`.
- `src/bin/picauthor.rs` — CLI binary `picauthor`: `seed`, `seed-all`, `check`,
  `pack`, `export`, `import`, `manifest`, `report`, `art-publish`, `select`,
  `prune`, `fetch`, `run`, `attach`, `--selftest` (the JSONL master authoring
  path; command table in `../picauthor/README.md`).
- `src/fold.rs` + `src/fold_table.rs` — the pica fold: NFKD + casefold to
  ASCII (table generated from Python 3.15 `unicodedata` 17.0.0), whitespace
  collapse, `empty fold`/`fold byte out of range` refusals.
- `src/ingest.rs` — `pica-cover-ingest/1`: magic sniff, header geometry,
  dimension/pixel caps, alpha/animation/EXIF-orientation refusals, then the
  decode through `lib-jpeg` (0.3.0 caller-owned scratch API: `info` +
  `rgb8_len` + `decode_scratch_len` + `decode_rgb8_scratch`), `lib-png` and
  `lib-webp`.
- `src/cover.rs` — `cover_source`, `cover_source_bytes`, `box_downscale`,
  `quantise444`, `art_payload`, `art_payloads`, the vendored cover lookup by
  sha256 and the art-section constants.
- `src/audio.rs` — the AUDIO descriptor (`CATALOG.md` §7.6, §14): codec,
  channels, bits, bare-Hz rate, asset, the legal bits per codec, defaults and
  every named refusal.
- `src/pack.rs` — `pack_master`, `StringTable`, `pack_art_section`, the
  section `report()`, the wire walkers (`art_offset_at`, `art_entries`,
  `record_frame_ids`, `record_audio`) and the v3 constants (`PICA_VERSION` 3,
  one 12-byte `AUDIO` frame `0x000A`, no `0x000B`, explicit NONE emits codec 0
  with all-zero fields).
- `src/master.rs` — `.json` masters and `.jsonl` masters (`rows_to_master`,
  the single JSONL → master mapping; `.db`/`.sqlite` refused by name),
  `content_asset_id`.
- `src/rows.rs` — the JSONL master store (`pica-master-jsonl` v1): the twelve
  tables, primary keys, `INSERT OR IGNORE`/`REPLACE` semantics, canonical
  export (`export`), and the SQLite-refusal helper.
- `src/author.rs` — the Discogs fixture → master-row mapping (`seed_release`,
  `seed_fixture`, `seed_catalog_dir`, `fixture_audio_channels`,
  `parse_duration`, `split_shares`, …), the offline-only seeder and the
  pre-pack integrity gates (`check`).
- `src/art.rs` — release art as a content-addressed artefact: the manifest
  `art[]` entries, `publish` to `fixtures/art/<sha256>.rgb444`, and the named
  refusals `ART_MISSING` / `ART_MALFORMED` / `ART_SIZE` /
  `ART_DIGEST_MISMATCH` with `--allow-missing-art`.
- `src/manifest.rs` — the derived `fixtures/catalog.assets.json` (audio
  `assets[]` + art `art[]`) and the audio `report`.
- `src/audiofetch.rs` — the offline audio workflow: `select` (from the
  fixtures' `videos[]`), `prune`, `fetch` (`yt-dlp` downloads the source,
  `ffmpeg` decodes it to raw interleaved S16 PCM, the owned kin-lib `mp3`
  engine encodes the CBR MP3 — no LAME sidecar — and `ffprobe` verifies the
  result), `run`, and `attach` (the offline replay of
  `fixtures/audio/provenance.json`).
- `src/commands.rs` — the `picauthor` subcommand implementations.
- `src/pyjson.rs` — Python-`json`-compatible serialization (`sort_keys`,
  `indent=2`, `ensure_ascii=False`) so the JSONL export, the manifest,
  provenance, selection and `art-publish --json` are byte-identical to the
  committed goldens.
- `src/selftest.rs` — `picapack --selftest`: byte-identical repack, section
  report and budget, the art pipeline and art-section offsets, every named
  refusal, the AUDIO derivations and census, the header check and the file
  round-trip.
- `src/author_selftest.rs` — `picauthor --selftest`: the whole JSONL path
  offline (seed idempotency, JSONL round-trip, every named refusal, the pack
  gate, golden pack parity, manifest byte parity, the full
  `seed-all -> prune -> attach -> export` pipeline, art refusals, one passing
  run of every subcommand).
- `tests/` — ports of the retired Python suites: `test_pack.rs`,
  `test_cover_ingest.rs`, `test_cover_source.rs`, `test_art_manifest.rs`,
  `test_author.rs`, `test_audio_authoring.rs`, `test_fetch_tools.rs` (the
  `fetch`/`run` subprocess path over fake `yt-dlp`/`ffmpeg`/`ffprobe` plus the
  real owned `mp3` encoder and decoder), plus `test_kinlib_links.rs`.
- `ctest_cli.cmake` / `ctest_picauthor.cmake` — the two CLI golden/refusal
  rows.

## Dependencies

Zero third-party crates. The workspace links the sibling `kin-lib` rlibs by
relative path from this directory:

```
../../../../kin-lib/crates/lib-{json,sha256,deflate,base64,utf,jpeg,png,webp,mp3}
```

From `kin-audio/pica/tools/rust` the four `..` levels land on `FIRMWARE`, so
`kin-lib` must be a sibling checkout beside `kin-audio`. `Cargo.lock` is
committed. `.cargo/config.toml` keeps Cargo output under `pica/build/rust`
(ignored), never in the tracked tree.

## Commands

```sh
cd pica/tools/rust
cargo test --locked
cargo run --locked --bin picapack -- --selftest
cargo run --locked --bin picapack -- pack ../../fixtures/master.sample.json -o /tmp/sample.pica
cargo run --locked --bin picapack -- check ../../fixtures/master.sample.json /tmp/sample.pica
cargo run --locked --bin picapack -- --budget 1179648 pack ../../fixtures/catalog.seed.jsonl -o /tmp/seed.pack
cargo run --locked --bin picauthor -- --selftest
cargo run --locked --bin picauthor -- pack --master ../../fixtures/catalog.seed.jsonl -o /tmp/seed.pack
cargo run --locked --bin picauthor -- manifest --master ../../fixtures/catalog.seed.jsonl --out /tmp/assets.json --art-dir /tmp/art
```

## Parity status — parity-proven

Byte-identical with the retired Python tools, verified against the committed
goldens:

- `fixtures/master.sample.json` → 729 B, sha256
  `6fd0dbc8c1d57bf3d43869a95893a5654144ea4173a715b0a498bb3061625797`
  (the whole wire: fold, string table, frames, AUDIO, header, CRC and the
  section report).
- `fixtures/catalog.seed.jsonl` with its `release_cover` rows removed → 2,944 B,
  sha256 `2112d01b45a47940e4080a86d6bd2443fd02540f4b498c54aeabfdb914ac5655`,
  and the ten-record declared-audio census line.
- **`fixtures/catalog.seed.jsonl` with its covers** → 676,908 B, sha256
  `a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b`, byte for
  byte the committed `fixtures/catalog.seed.pack`; `picapack check` agrees and
  `picauthor pack --master fixtures/catalog.seed.jsonl` reproduces it.
- The `rows_to_master` JSONL → master mapping for `fixtures/catalog.seed.jsonl`.
- All nine committed `fixtures/cover-ingest/golden/` files
  (`valid-sample-{jpg,png,webp}` × `rgb444-104`, `rgb444-176`, `rgb222-52`).
- The ten pinned 104-px cover digests (`tests/test_cover_source.rs::PINNED_104`)
  over the vendored masters in `fixtures/cover/`.
- **The JSONL authoring path**: `picauthor seed fixtures/discogs/kind-of-blue.json`
  → `export` reproduces `fixtures/master.seed.jsonl` byte for byte; the full
  pipeline `seed-all -> prune -> attach -> export` reproduces
  `fixtures/catalog.seed.jsonl` byte for byte (the committed ids, rows and
  audio descriptors); `picauthor manifest` reproduces
  `fixtures/catalog.assets.json` and `fixtures/art/*` byte for byte;
  `picauthor select` reproduces nine of the ten committed selection entries
  (the tenth, release 903450, is the recorded operator-supplied URL override).

### How the JPEG cover decode is exact

`kin-lib`'s `lib-jpeg` 0.3.0 (`crates/lib-jpeg`, `docs/JPEG_ENGINE.md`) renders
libjpeg's pixel path — IJG fixed-point `islow` IDCT, fancy triangular chroma
upsampling (`h2v1` / `h2v2`) and the `jdcolor.c` fixed-point YCbCr→RGB8 — and
lifts the progressive coefficient block budget through a caller-owned scratch
API. `src/ingest.rs` sizes the buffers with `jpeg::info`, `jpeg::rgb8_len`,
`jpeg::decode_scratch_len` and then calls `jpeg::decode_rgb8_scratch`:

- the ten vendored masters are 600x600-class progressive 4:4:4 JPEGs
  (16,650–16,875 component blocks), over the legacy
  `MAX_FALLBACK_BLOCKS = 4096`; the legacy two-argument `jpeg::decode_rgb8`
  still refuses them with `BufferTooSmall` by design, and a test pins that;
- the scratch path has no block budget (`total_blocks * 136` bytes, ~2.29 MB
  for a 600x600 4:4:4 master) and is host-tool memory, not device memory.

A decode error is still a named `COVER_DECODE_FAILED` refusal with the
`jpeg: <Refusal>` detail shape, never partial pixels.

### The Python tools and Pillow are retired

`tools/picapack/*.py`, `tools/picapack/requirements.txt` (Pillow 13.0.0),
`tools/picauthor/*.py`, `tools/picauthor/migrations/` and the five Python test
modules were deleted once the Rust parity was green (owner decision
2026-12-21, option C: SQLite dropped, JSONL master is the one authoring
authority). The committed goldens and fixtures are untouched; every named
refusal and golden vector they pinned is now asserted by the Rust suites and
the two CLI rows. The gate requires only CMake, a C compiler and Cargo.

SQLite is gone, not deferred: `.db`/`.sqlite` masters are refused by name by
both binaries, and `picauthor --db` / `picauthor migrate` are refused by name.

## Gate

`pica/CMakeLists.txt` requires Cargo and registers three Rust CTest rows:

- `pica-rust` — `cargo test --locked` here (81 tests: unit 4 +
  `test_art_manifest` 12 + `test_audio_authoring` 7 + `test_author` 10 +
  `test_cover_ingest` 10 + `test_cover_source` 9 + `test_fetch_tools` 1 +
  `test_kinlib_links` 1 + `test_pack` 27);
- `pica-rust-cli` — `ctest_cli.cmake`: `picapack --selftest` green with no
  `GAP` line and the nine goldens re-derived, the pinned sample pack digest,
  `check`, the named budget refusal, the seeded catalog pack byte-identical to
  `catalog.seed.pack`, the untouched seed golden and the three pinned JPEG
  cover-ingest goldens;
- `picauthor-cli` — `ctest_picauthor.cmake`: `picauthor --selftest` green, the
  golden pack, the byte-identical manifest and art artefacts,
  `seed -> export == master.seed.jsonl`, the full pipeline `== catalog.seed.jsonl`,
  the report totals and the named refusals (`--db`, `migrate`, `.db`,
  `--online`, the budget).

The C reader suites (`reader-core`, `bounds-overflow`, `forward-frames`,
`test_art`, `test_audio`, `library-purity`) run alongside them; no row needs
Python.
