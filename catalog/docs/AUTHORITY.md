# AUTHORITY — one authority per noun

Status: **authoritative index**. This file names exactly one authority for each
noun in the unified track/album/playlist/release model. A consumer shape is a
projection with a named loss report; it never becomes a second authority. The
authority lives in `kin-engines/catalog` and its sibling contracts; KIN Connect
and the website consume it.

## 1. The identity spelling

A track's identity is **ONLY** the pair `(release_id, track_no)`. Its one
external spelling is `kin-track:<release_id>:<track_no>`.

No independent UUID, base64 id, SHA-derived id, FNV fingerprint, record
ordinal, path, ISRC, MusicBrainz id or Discogs id is track identity. An audio
SHA-256 and a cover SHA-256 are **content addresses** for bytes, not track
identity. `kin-track:<source>:<key>` in event/observation code names an
observation, never the track, and is not emitted as identity. The host id
`fingerprint('kin-track:canonical:<release_id>:<track_no>')` is a deterministic
projection of the pair used by existing host nouns; it is not an authority and
is never sent back into the canonical model.

The pair's mapping authority is `KIN-AGENTS/docs/SHARE-BUNDLE.md:84-109`:
`release_id` is pica's record `album_id` and `track_no` is its `track_no`, read
from the same 36-byte core. Where a source cannot be projected to the pair
without guessing, the operation refuses by name (`UNMAPPED_SOURCE_REF`,
`UNMAPPED_ORDINAL`, `UNMAPPED_LEGACY_ID`, `AMBIGUOUS_TRACK_KEY`).

**No new global id is introduced by this model.** Playlist identity is
owner-scoped `(owner, key)` plus a revision, not a UUID minted by a host;
work-rights identity is the track pair plus its registered identifiers.

## 2. Authority per noun

| Noun | Single authority | What it owns |
|---|---|---|
| song / track | `kin-release-song/1` — `docs/RELEASE_SONG.md`, `schema/kin-release-song-1.json`, `src/validate.py` | the canonical song rows and their pair |
| release | `kin-release-song/1` `release` object | `release_id`, canonical title/artist, optional label/date/cover master |
| album / collection | the `release` object for canonical albums; `Collection` in KIN Connect is a host projection | host collections carry projected ids and an explicit pair list for playlists |
| playlist | `kin-playlist/1` — `docs/PLAYLIST.md`, `schema/kin-playlist-1.json` | owner-scoped identity, revision, ordered `(release_id, track_no)` entries |
| work / rights | `kin-work-rights/1` — `docs/WORK_RIGHTS.md`, `schema/kin-work-rights-1.json` | writer/PRO/IPI/share facts and master/producer ownership, keyed by the pair |
| `.kin` bundle manifest | `kin-bundle/1` — `schema/kin-bundle-1.json`, §5 of this document | `schema` const, ordered `entries` (`sha256`, `bytes`, `role`, optional `media_type`/`path`/`codec`) |
| catalog bytes | `pica/docs/CATALOG.md` | the frozen v3 pack wire; digest-named audio keys and content addresses (§15.1) |
| cover master bytes | `pica-cover-ingest/1` — `pica/docs/COVER-INGEST.md`, `pica/tools/picapack/cover_ingest.py` | admission policy and refusal names for user-supplied cover bytes |
| weaver slot | `weaver/docs/FORMAT.md` §3 | the 6-byte LE `(release_id, track_no)` projection; no catalog data |
| LU01 bit | `leafos/include/leafos/leafos_user.h` (LU01) | a pack-ordinal bit, valid only under the manifest's exact pack digest |

MusicBrainz release, Discogs release and service catalog rows are **external
facts**, distinct nouns from `release`. An external id is never converted into
`release_id` without a pinned mapping already present in an authority document;
none exists for Discogs here, so such a conversion is refused by name rather
than inferred from a title, artist, year or cover similarity.

## 3. Projections and their reports

`KIN Connect` `parseCanonical`/`viewFromCanonical` are the only canonical
parser/projection in the host. `viewFromCanonical` returns a named `losses[]`
report for every dropped credits, tags, provenance and custom row, and for a
release cover the view does not carry. The browser cover path produces
`KIN_COVER_240_RGB222`, a named derived projection of the canonical cover
master; its source, attribution and verified flag live on host nouns only and
are never written back into canonical data. `Collection(kind:'playlist')`,
`ListeningPlaylist` and `PersonalPlaylist` carry ordered pairs; their host ids
and track ids are projections, and the LU01/weaver slots are bounded
serialisations of those pairs with named refusals for duplicates, unresolved
pairs and out-of-range values.

## 4. Checkable form

The validator (`catalog/tools/rust` `kin-catalog validate`; the retired Python
`src/validate.py`) checks all sibling schemas in `schema/` with
the same named refusal vocabulary. The schema files are:

| File | `$id` |
|---|---|
| `schema/kin-release-song-1.json` | `kin-release-song/1` |
| `schema/kin-playlist-1.json` | `kin-playlist/1` |
| `schema/kin-work-rights-1.json` | `kin-work-rights/1` |
| `schema/kin-bundle-1.json` | `kin-bundle/1` |

Golden fixtures in `fixtures/golden/` are test data, not a second authority.
`catalog/tests/` gates every contract named above; the root CTest entry
`catalog` runs those tests.

## 5. `kin-bundle/1` manifest invariants

`schema/kin-bundle-1.json` is the structural authority for the `MANF` chunk of
a `.kin` container (ADR 0009). It uses the same JSON Schema keyword subset as
the sibling schemas and closes the root and every entry object with
`additionalProperties: false`; `codec` is the one open object
(`additionalProperties: true`), validated by its owning schema. The following rules are part of
`kin-bundle/1` but **cannot be expressed in JSON Schema**, so the bundle layer
enforces them and refuses by name:

1. **Canonical JSON.** `MANF` payload is UTF-8 without a BOM, object keys are
   sorted by UTF-8 bytes, there is no insignificant whitespace, only integer
   numbers appear, duplicate keys are refused, and escaping is minimal.
2. **Unique SHA-256.** `entries[i].sha256` values are unique across the whole
   manifest (64 lowercase hex); duplicate digests are refused.
3. **Entry order.** `entries` order equals the `ENTR` chunk order in the
   container; each entry's `bytes` equals that `ENTR` chunk's `raw_size`.

## 6. Generated bindings

Bindings are generated from the schemas, never edited by hand:

| Output | Generator | Authority |
|---|---|---|
| `generated/rust/kin_release_song.rs` | `tools/gen_bindings.py` | `schema/kin-release-song-1.json` |
| `generated/c/kin_release_song.h` | `tools/gen_bindings.py` | `schema/kin-release-song-1.json` |
| `generated/rust/kin_bundle.rs` | `tools/gen_bindings.py` | `schema/kin-bundle-1.json` |
| `generated/c/kin_bundle.h` | `tools/gen_bindings.py` | `schema/kin-bundle-1.json` |
| KIN Connect `kin-catalog.ts` block | `tools/gen_ts_types.py` | `schema/kin-release-song-1.json` |

The Rust modules are `no_std`-compatible borrowed data structs plus enums for
closed sets (codec, bits, credit role, cover art kind); the C headers carry the
schema-id macro, constants/enums and plain structs. Regenerate and check from
`catalog/`:

```sh
python3 tools/gen_bindings.py                  # rewrite generated/rust and generated/c
python3 tools/gen_bindings.py --check          # byte-compare committed outputs
python3 tools/gen_bindings.py --check --schema kin-bundle/1
python3 tools/gen_ts_types.py --check <kin-catalog.ts>
```

`catalog/tests/test_generated_bindings.py` runs `--check` for both schemas and
compiles every generated Rust module (`rustc --edition 2021 --crate-type lib`)
and C header (`cc -fsyntax-only`) standalone. Both generators use only the
Python standard library and the same schema keyword subset as the Rust
validator.

## Host tools (Rust)

The catalog host tools are the Rust workspace at `catalog/tools/rust`
(`kin-catalog` library + CLI binary), porting the retired Python runtime tools
(`catalog/src/{fold,id3,validate,project_pica,ingest}.py`,
`catalog/tools/{id3_import,project_pica}.py`). The schema in `schema/`, its
authority text above and the golden fixtures are unchanged; the Rust validator
implements the same refusal vocabulary and invariants, and `catalog/tests/`
keeps only the sibling-contract and TS schema-drift tests, shelling validation
to the Rust binary. Where the cited authority sections above name
`src/validate.py` or the Python ingest/projection modules, the implementation
is now the Rust validator/ingest/projection in `catalog/tools/rust`
(`kin-catalog validate|ingest|project`); the contract text is unchanged.

- **kin-lib path dependency.** `Cargo.toml` links the owned sibling rlibs by
  relative path `../../../../kin-lib/crates/lib-{id3,json,sha256,base64,utf,deflate}`
  from `catalog/tools/rust` (that is `FIRMWARE/kin-lib` beside the `kin-audio`
  checkout; a lane worktree needs the sibling path available). Zero
  third-party crates. `lib-id3` is used in strict ingest mode only (named
  refusals, no lenient fallback); `lib-json` parses JSON and supplies refusal
  names, `lib-sha256` digests the stripped audio bytes, `lib-base64` encodes
  provenance values, `lib-utf` checks UTF-8, `lib-deflate` is linked for the
  owned commodity set. NFKD fold policy/table, schema invariants, projection
  and ingest stay KIN-owned Rust code (`src/fold.rs`, `src/fold_table.rs`,
  `src/validate.rs`, `src/project.rs`, `src/ingest.rs`); there is no Python
  bridge.
- **Subcommands.** `kin-catalog validate <schema> <instance> [--reference ref]`;
  `kin-catalog fold <text>`; `kin-catalog id3 parse|strip <audio> [--out file]`;
  `kin-catalog project <canonical.json> [-o master.json] [--loss-out losses.txt]`;
  `kin-catalog ingest <audio> --release-id N --track-no N --duration-s N
  --channels N --sample-rate N [--allow-id3v1] [--art-json art.json]
  [--out doc.json] [--loss-out losses.txt]`. Outputs are byte-identical to the
  retired Python tools (sorted keys, two-space indent, UTF-8, trailing newline;
  `OK`/`LOSS`/`REFUSAL` status lines, exit 0/1; refusals write no files).
- **Build and test.** `cd catalog/tools/rust && cargo test --locked` (the
  committed `Cargo.lock`; `.cargo/config.toml` puts Cargo output under
  `catalog/build/rust`, never the tracked tree). The `catalog` CMake root
  requires Cargo (`find_program(CARGO REQUIRED)`) and registers three CTest
  rows: `catalog-rust` (`cargo test --locked`), `catalog-rust-cli` (CLI
  golden parity: validate + project the canonical golden), and `catalog`
  (Python sibling-contract + TS drift tests, with `KIN_CATALOG_BIN` pointing
  at the built binary).
- **Deferred.** `pica/tools/picapack` and `pica/tools/picauthor` remain Python
  for the next ADR 0007 WP-C phase; `catalog/tools/gen_ts_types.py` stays.

## Bundle tool

`catalog/tools/rust/kin-bundle` is the `.kin` bundle tool (ADR 0009 migration
step 3): a Rust binary crate in the same workspace, over `lib-kinfile`,
`lib-sha256`, `lib-json`, `lib-utf` and `lib-deflate` (zero third-party crates).
It includes `generated/rust/kin_bundle.rs` for `SCHEMA_ID`; it adds no schema
and does not change `kin-catalog`.

Commands:

```
kin-bundle pack <dir> -o <out.kin> [--no-compress]
kin-bundle unpack <file.kin> -d <dir>
kin-bundle inspect <file.kin> [--json] [--verify]
kin-bundle verify <file.kin>
```

- **pack.** Walks the share-bundle directory's regular files (`manifest.json`,
  `catalog.pica`, `catalog.assets.json`, `audio.index`, `audio/*`, `art/*`,
  `user.delta.json`, and any other regular file) in sorted relative-path byte
  order and writes a deterministic `.kin` v1 file: `MANF` is the canonical
  `kin-bundle/1` JSON manifest (§5) with entries in `ENTR` order and unique
  SHA-256; `ENTR` chunks follow in manifest order (raw DEFLATE by default,
  `--no-compress` stores); `INDX` is written last sorted by SHA-256. `path` is
  the bundle-relative path; role mapping is `catalog.pica` -> `pica`,
  `catalog.assets.json`/`audio.index`/`manifest.json` -> `meta`,
  `user.delta.json` -> `user`, `audio/*` -> `audio`, `art/*` -> `art`, other
  regular files -> `meta`; `media_type` comes from the extension where known
  (`.json`, `.pica`, `.rgb444`, audio extensions, `.txt`, `.bin`) and is
  omitted otherwise; `codec` is left to the owning schema. When `manifest.json`
  is present it must be valid JSON with `schema` `"kin-share-bundle/1"`
  (`SHARE_MANIFEST_JSON`/`SHARE_MANIFEST_SCHEMA`), and its bytes are stored
  verbatim as a `meta` entry — the share manifest stays the authority and the
  full SHARE-BUNDLE §2 validator remains `KIN-AGENTS/tools/validate-share-bundle.mjs`.
- **unpack.** Verifies the envelope, reads `MANF` and validates it against
  §5 (`MANIFEST_*`, `DUPLICATE_SHA256`, `MANIFEST_ENTRY_COUNT`,
  `MANIFEST_BYTES_MISMATCH`, `MANIFEST_ENTRY_ORDER`), validates `INDX` when
  present, reads and checks every entry CRC-32 (`CHECKSUM`) and SHA-256
  (`ENTRY_HASH`), then writes each entry to its manifest `path`. Missing paths
  (`MISSING_PATH`), absolute/`..`/`.`/empty/backslash paths (`PATH_TRAVERSAL`),
  duplicate paths (`DUPLICATE_PATH`), file/directory prefix conflicts
  (`PATH_CONFLICT`) and unexpected existing files/directories in the output
  directory (`UNEXPECTED_FILE`) are named refusals; no file is written before
  verification passes. Extracting and repacking the same tree is byte-identical
  to the original pack.
- **inspect.** Prints header info, the verbatim manifest bytes (canonical
  JSON), parsed entries and the `INDX` table (sha256/offset/raw_size/
  stored_size/crc32/flags) using the lib-kinfile source/index APIs without
  reading `ENTR` payloads; `--json` emits one canonical JSON document and
  `--verify` additionally checks every entry's CRC-32 and SHA-256.
- **verify.** Full envelope + index + manifest + entry CRC-32/SHA-256
  verification; exit 0 with `OK ...`, exit 1 with a named refusal
  (`REFUSAL <file>: <CODE>...`). Container refusal names are lib-kinfile's
  (`BAD_MAGIC`, `UNSUPPORTED_VERSION`, `TRUNCATED`, `TRAILING_DATA`, `CHECKSUM`,
  `BAD_CHUNK`, `UNKNOWN_CRITICAL`, `MISSING_MANIFEST`, `DUPLICATE_MANIFEST`,
  `BAD_ORDER`, `BAD_INDEX`, `ENTRY_NOT_FOUND`, `ENTRY_HASH`, `BAD_DEFLATE`,
  `LIMIT`, `BUFFER_TOO_SMALL`, `SCRATCH_TOO_SMALL`, `INVALID_ARGUMENT`).
- **Checkable form.** `catalog/tools/rust/kin-bundle/tests/bundle_tests.rs`
  (round-trip byte identity, determinism, tampered CRC/hash, path traversal,
  duplicate paths, unsorted/duplicate-key/duplicate-sha manifests, inspect
  without payload reads) and the CTest row `bundle-tool-cli` in
  `catalog/CMakeLists.txt` over the committed fixture
  `catalog/tools/rust/kin-bundle/tests/fixtures/sample-bundle/`.

