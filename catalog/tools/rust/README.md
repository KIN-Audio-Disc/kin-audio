# kin-catalog — catalog host tools (Rust)

The owned Rust workspace for the `catalog` host tools: the `kin-catalog`
crate/binary below and the `kin-bundle` crate/binary (`kin-bundle/`) for the
`.kin` bundle tool. It ports the retired Python modules (`src/fold.py`,
`src/id3.py`, `src/validate.py`, `src/project_pica.py`, `src/ingest.py` and
`tools/id3_import.py`, `tools/project_pica.py`) while keeping the canonical
schema and fixtures in `catalog/schema/` and `catalog/fixtures/golden/`.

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
(`cargo test --locked` for both workspace members), `catalog-rust-cli` (CLI
golden parity), `bundle-tool-cli` (`kin-bundle` pack/unpack/inspect/verify
over the committed sample bundle) and `catalog` (the remaining Python
sibling-contract / TS drift tests, which shell to `KIN_CATALOG_BIN` for
validation). `pica/tools/picapack` and `pica/tools/picauthor` stay Python for
the next ADR 0007 WP-C phase.

## kin-bundle — `.kin` bundle tool

`kin-bundle/` is the ADR 0009 migration step 3 binary crate in this workspace.
It links the same sibling `kin-lib` rlibs by relative path (`../../../../../kin-lib`
from `kin-bundle/`, zero third-party crates) plus `lib-kinfile` for the `.kin`
v1 envelope, and `#[path]`-includes `generated/rust/kin_bundle.rs` for the
`kin-bundle/1` schema id. Its tests are in `kin-bundle/tests/bundle_tests.rs`
with the committed fixture bundle `kin-bundle/tests/fixtures/sample-bundle/`.

```sh
cd catalog/tools/rust
cargo test --locked

# pack a share-bundle directory (default: raw DEFLATE per ENTR + sorted INDX)
cargo run --locked -p kin-bundle -- pack ../../tools/rust/kin-bundle/tests/fixtures/sample-bundle -o /tmp/sample.kin
# store entries uncompressed instead
cargo run --locked -p kin-bundle -- pack <dir> -o /tmp/sample.kin --no-compress

# verify then extract byte-identically
cargo run --locked -p kin-bundle -- verify /tmp/sample.kin
cargo run --locked -p kin-bundle -- unpack /tmp/sample.kin -d /tmp/sample-out

# inspect header, manifest bytes/entries and the index table without
# reading ENTR payloads (--verify additionally checks every entry CRC/SHA-256)
cargo run --locked -p kin-bundle -- inspect /tmp/sample.kin
cargo run --locked -p kin-bundle -- inspect /tmp/sample.kin --json
cargo run --locked -p kin-bundle -- inspect /tmp/sample.kin --verify
```

CLI contract:

```
kin-bundle pack <dir> -o <out.kin> [--no-compress]
kin-bundle unpack <file.kin> -d <dir>
kin-bundle inspect <file.kin> [--json] [--verify]
kin-bundle verify <file.kin>
```

Exit codes: 0 success, 1 named refusal (`REFUSAL <input>: <CODE>: <detail>` on
stdout), 2 usage error. Refusals write no output files (pack/unpack validate
before writing).

Pack walks regular files in sorted relative-path byte order (symlinks and
non-regular files are refused `UNSUPPORTED_ENTRY`), writes `MANF` as the
canonical `kin-bundle/1` manifest (sorted keys, no insignificant whitespace,
integers only, unique SHA-256), `ENTR` chunks in manifest order and the
sorted `INDX` chunk last. `manifest.json` is validated only as JSON with
`schema` `"kin-share-bundle/1"` (`SHARE_MANIFEST_JSON` /
`SHARE_MANIFEST_SCHEMA`) and stored verbatim as a `meta` entry — the full
SHARE-BUNDLE §2 contract remains `KIN-AGENTS/tools/validate-share-bundle.mjs`.

Role and media-type mapping for a bundle-relative path:

| Path | `role` | `media_type` |
|---|---|---|
| `catalog.pica` | `pica` | `application/vnd.kin.pica` |
| `catalog.assets.json` | `meta` | `application/json` |
| `audio.index` | `meta` | (omitted) |
| `manifest.json` | `meta` | `application/json` |
| `user.delta.json` | `user` | `application/json` |
| `audio/*` | `audio` | by extension (`.mp3` -> `audio/mpeg`, `.flac` -> `audio/flac`, `.wav` -> `audio/wav`, `.opus` -> `audio/opus`, `.ogg` -> `audio/ogg`, `.m4a` -> `audio/mp4`, `.aac` -> `audio/aac`) |
| `art/*` | `art` | `.rgb444` -> `application/vnd.kin.rgb444` |
| any other regular file | `meta` | by extension where known (`.json`, `.txt`, `.bin`, audio extensions); unknown omitted |

`codec` is left to the owning schema (never written by `pack`, preserved
verbatim by `unpack`/`verify`). `inspect` uses lib-kinfile's source/index APIs
and never reads entry payloads; `verify` checks envelope, index, manifest
order/bytes, every entry CRC-32 (`CHECKSUM`) and SHA-256 (`ENTRY_HASH`).

