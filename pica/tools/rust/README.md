# kin-picapack — pica packer (Rust)

The owned Rust workspace for the pica v3 packer. It is the byte-parity port of
the Python `tools/picapack/picapack.py` and `tools/picapack/cover_ingest.py`
while linking the sibling `kin-lib` rlibs, and keeps every pica policy rule
(the fold, the `pica-cover-ingest/1` admission contract, the crop → box →
RGB444 pipeline, the AUDIO descriptor rules and the v3 wire packing) in
KIN-owned code.

## What is here

- `src/lib.rs` — library crate `kin-picapack` (crate name `picapack`).
- `src/bin/picapack.rs` — CLI binary `picapack`, subcommands `pack`, `check`,
  and `--selftest` (same flags, defaults, stdout, stderr and exit codes as the
  Python tool).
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
- `src/master.rs` — `.json` masters and picauthor `.jsonl` exports
  (`rows_to_master`, the single DB/JSONL → master mapping, ported so the JSONL
  path cannot diverge from the authoring tool).
- `src/selftest.rs` — `--selftest`: byte-identical repack, section report and
  budget, the art pipeline and art-section offsets, every named refusal, the
  AUDIO derivations and census, the header check and the file round-trip.
- `tests/` — ports of `tests/test_pack.py`, `tests/test_cover_ingest.py` and
  `tools/picapack/test_cover_source.py` plus a `kin-lib` link proof.

## Dependencies

Zero third-party crates. The workspace links the sibling `kin-lib` rlibs by
relative path from this directory:

```
../../../../kin-lib/crates/lib-{json,sha256,deflate,base64,utf,jpeg,png,webp}
```

From `kin-audio/pica/tools/rust` the four `..` levels land on `FIRMWARE`, so
`kin-lib` must be a sibling checkout beside `kin-audio`. `Cargo.lock` is
committed. `.cargo/config.toml` keeps Cargo output under `pica/build/rust`
(ignored), never in the tracked tree.

## Commands

```sh
cd pica/tools/rust
cargo test --locked
cargo run --locked -- --selftest
cargo run --locked -- pack ../../fixtures/master.sample.json -o /tmp/sample.pica
cargo run --locked -- check ../../fixtures/master.sample.json /tmp/sample.pica
cargo run --locked -- --budget 1179648 pack ../../fixtures/catalog.seed.jsonl -o /tmp/seed.pack
```

## Parity status — parity-proven

Byte-identical with the Python packer, verified against it:

- `fixtures/master.sample.json` → 729 B, sha256
  `6fd0dbc8c1d57bf3d43869a95893a5654144ea4173a715b0a498bb3061625797`
  (the whole wire: fold, string table, frames, AUDIO, header, CRC and the
  section report).
- `fixtures/catalog.seed.jsonl` with its `release_cover` rows removed → 2,944 B,
  sha256 `2112d01b45a47940e4080a86d6bd2443fd02540f4b498c54aeabfdb914ac5655`,
  and the ten-record declared-audio census line.
- **`fixtures/catalog.seed.jsonl` with its covers** → 676,908 B, sha256
  `a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b`, byte for
  byte the committed `fixtures/catalog.seed.pack`; `picapack check` agrees.
- The `rows_to_master` JSONL → master mapping for `fixtures/catalog.seed.jsonl`.
- All nine committed `fixtures/cover-ingest/golden/` files
  (`valid-sample-{jpg,png,webp}` × `rgb444-104`, `rgb444-176`, `rgb222-52`).
- The ten pinned 104-px cover digests (`tests/test_cover_source.rs::PINNED_104`)
  over the vendored masters in `fixtures/cover/`.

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

### The Python tool is still present, pending picauthor

`tools/picapack/picapack.py`, `tools/picapack/cover_ingest.py`,
`tools/picapack/requirements.txt` (Pillow 13.0.0, the CI decode oracle) and
their CTest rows stay until the SQLite authoring path is settled:
`tools/picauthor/picauthor.py` imports `picapack.py`, so the Python packer
cannot be retired before the picauthor sidecar/SQLite decision (see the
`Deferred` note below). Pillow is the committed goldens' oracle, so keeping it
installed is how the goldens stay independently reproducible.

Deferred, not a parity gap:

- SQLite masters (`.db`/`.sqlite`) — `lib-*` has no SQLite crate and the
  sidecar decision for `tools/picauthor` is pending; `load_master_any` refuses
  them by name and points at the JSONL export.

## Gate

`pica/CMakeLists.txt` requires Cargo and registers two CTest rows:
`pica-rust` (`cargo test --locked` here, 0 tests ignored) and `pica-rust-cli`
(`ctest_cli.cmake`: `--selftest` green with no `GAP` line and the nine
goldens re-derived, the pinned sample pack digest, `check`, the named budget
refusal, the seeded catalog pack byte-identical to `catalog.seed.pack`, the
untouched seed golden and the three pinned JPEG cover-ingest goldens).
