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
| catalog bytes | `pica/docs/CATALOG.md` | the frozen v2 pack wire; digest-named audio keys and content addresses (§15.1) |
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
the same named refusal vocabulary. Golden fixtures in `fixtures/golden/` are
test data, not a second authority. `catalog/tests/` gates every contract named
above; the root CTest entry `catalog` runs those tests.
