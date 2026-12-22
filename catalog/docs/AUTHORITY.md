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

The validator `src/validate.py` checks all sibling schemas in `schema/` with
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
Python standard library and the same schema keyword subset as `src/validate.py`.
