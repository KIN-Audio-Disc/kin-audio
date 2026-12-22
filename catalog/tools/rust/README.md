# kin-catalog — catalog host tools (Rust)

The owned Rust workspace for the `catalog` host tools. It ports the retired
Python modules (`src/fold.py`, `src/id3.py`, `src/validate.py`,
`src/project_pica.py`, `src/ingest.py` and `tools/id3_import.py`,
`tools/project_pica.py`) while keeping the canonical schema and fixtures in
`catalog/schema/` and `catalog/fixtures/golden/`.

## What is here

- `src/lib.rs` — library crate `kin-catalog` (re-exported for consumers).
- `src/bin/kin-catalog.rs` — CLI binary `kin-catalog`, subcommands `id3`,
  `validate`, `fold`, `project`, `ingest`.
- `src/fold.rs` + `src/fold_table.rs` — KIN policy fold (NFKD table generated
  from Python's `unicodedata` version 17.0.0, ASCII-ignore, whitespace collapse,
  case preserved, `EMPTY_FOLD`/`BAD_FOLD` refusals). No third-party Unicode
  crate.
- `src/value.rs` — `lib-json` strict parse + deterministic Python-compatible
  JSON emission (sorted keys, two-space indent, UTF-8 raw, trailing newline).
- `src/validate.rs` — same keyword subset, dispatch order, named refusals and
  invariants for `kin-release-song/1`, `kin-playlist/1`, `kin-work-rights/1`.
- `src/project.rs`, `src/ingest.rs` — projection and ID3 ingest policy over
  `lib-id3` strict mode, `lib-sha256` and `lib-base64`.
- `tests/` — unit/integration ports of the retired Python tests plus the
  sibling-contract goldens and a `kin-lib` link proof.

## Dependencies

Zero third-party crates. The workspace links the sibling `kin-lib` rlibs by
relative path from this directory:

```
../../../../kin-lib/crates/lib-{id3,json,sha256,base64,utf,deflate}
```

From `kin-audio/catalog/tools/rust` the four `..` levels land on
`FIRMWARE`, so `kin-lib` must be a sibling checkout beside `kin-audio`
(`FIRMWARE/kin-lib`). `lib-id3` is used in strict mode only; no lenient
fallback and no Python bridge. `Cargo.lock` is committed. `.cargo/config.toml`
keeps Cargo output under `catalog/build/rust` (ignored), never in the tracked
tree.

## Commands

```sh
cd catalog/tools/rust
cargo test --locked
cargo run --locked -- validate ../../schema/kin-release-song-1.json \
  ../../fixtures/golden/canonical-1.json
cargo run --locked -- project ../../fixtures/golden/canonical-1.json \
  -o /tmp/master.json --loss-out /tmp/losses.txt
cargo run --locked -- fold "Ada Étoile"
```

CLI subcommands mirror the retired tools:

```
kin-catalog validate <schema.json> <instance.json> [--reference ref.json]
kin-catalog fold <text>
kin-catalog id3 parse <audio> [--out doc.json]
kin-catalog id3 strip <audio> [--out audio.bin]
kin-catalog project <canonical.json> [-o master.json] [--loss-out losses.txt]
kin-catalog ingest <audio> --release-id N --track-no N --duration-s N \
  --channels N --sample-rate N [--allow-id3v1] [--art-json art.json] \
  [--out doc.json] [--loss-out losses.txt]
```

The `catalog` CMake root requires Cargo and registers CTest rows `catalog-rust`
(`cargo test --locked`), `catalog-rust-cli` (CLI golden parity) and `catalog`
(the remaining Python sibling-contract / TS drift tests, which shell to
`KIN_CATALOG_BIN` for validation). `pica/tools/picapack` and
`pica/tools/picauthor` stay Python for the next ADR 0007 WP-C phase.
