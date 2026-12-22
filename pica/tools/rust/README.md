# kin-picapack — pica packer (Rust)

The owned Rust workspace for the pica v3 packer. It ports the retired
`tools/picapack/picapack.py` and `tools/picapack/cover_ingest.py` while linking
the sibling `kin-lib` rlibs, and keeps every pica policy rule (the fold, the
`pica-cover-ingest/1` admission contract, the crop → box → RGB444 pipeline, the
AUDIO descriptor rules and the v3 wire packing) in KIN-owned code.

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
  decode through `lib-jpeg` / `lib-png` / `lib-webp`.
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

## Parity status and the named `lib-jpeg` gap

Byte-identical with the retired Python packer, verified against it:

- `fixtures/master.sample.json` → 729 B, sha256
  `6fd0dbc8c1d57bf3d43869a95893a5654144ea4173a715b0a498bb3061625797`
  (the whole wire: fold, string table, frames, AUDIO, header, CRC and the
  section report).
- `fixtures/catalog.seed.jsonl` with its `release_cover` rows removed → 2,944 B,
  sha256 `2112d01b45a47940e4080a86d6bd2443fd02540f4b498c54aeabfdb914ac5655`,
  and the ten-record declared-audio census line.
- The `rows_to_master` JSONL → master mapping for `fixtures/catalog.seed.jsonl`.
- PNG and WebP cover ingest: all six committed `fixtures/cover-ingest/golden/`
  bytes (`valid-sample-png`, `valid-sample-webp` at 104, 176 and 222-52).

**OPEN — JPEG cover decode.** The committed JPEG goldens and
`fixtures/catalog.seed.pack` (676,908 B, sha256
`a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b`) cannot be
reproduced with the pinned `kin-lib` `lib-jpeg`:

1. All ten vendored masters (`fixtures/cover/*.jpg`) are 600x600-class
   progressive 4:4:4 JPEGs — 75 × 75 × 3 = 16,875 blocks, over
   `MAX_FALLBACK_BLOCKS = 4096` in `crates/lib-jpeg/src/decode.rs`, so
   `lib-jpeg::decode_rgb8` refuses them with `BufferTooSmall`. The packer
   surfaces that as the named `COVER_DECODE_FAILED` refusal, never as pixels.
2. Where `lib-jpeg` does decode (the 400x400 4:2:0 `valid-sample.jpg`), the
   pixels are not byte-identical to libjpeg/Pillow: `lib-jpeg` uses an integer
   Loeffler IDCT and nearest-neighbour chroma replication while libjpeg uses
   its own IDCT and fancy chroma upsampling (measured: 447,951 of 480,000
   samples differ, mean |Δ| 9.7, max 92). `kin-lib`'s own
   `crates/lib-jpeg/tests/fixtures/PROVENANCE.md` states the same fact and
   compares with a tolerance (max ≤ 16, mean ≤ 2.0), not byte parity.

Consequences, all asserted by the tests in `tests/test_cover_ingest.rs` and
`tests/test_cover_source.rs`:

- `picapack pack fixtures/catalog.seed.jsonl` refuses today (every release
  carries a vendored JPEG cover).
- The three `valid-sample-jpg` goldens and the ten `PINNED_104` digests are
  recorded as `#[ignore]`d tests plus one active test per gap that FAILS the
  moment lib-jpeg reaches byte parity, so the flip is mechanical.
- The Python packer (`tools/picapack/picapack.py`), its `cover_ingest.py` and
  `requirements.txt` (Pillow) stay until that parity lands: ADR 0007 says
  "Pillow is removed only when the parity goldens pass".

Deferred, not blocked on JPEG:

- SQLite masters (`.db`/`.sqlite`) — `lib-*` has no SQLite crate and the
  sidecar decision for `tools/picauthor` is pending; `load_master_any` refuses
  them by name and points at the JSONL export.

## Gate

`pica/CMakeLists.txt` requires Cargo and registers two CTest rows:
`pica-rust` (`cargo test --locked` here) and `pica-rust-cli`
(`ctest_cli.cmake`: `--selftest`, the pinned sample pack digest, `check`, the
named budget refusal and the untouched `catalog.seed.pack` golden).
