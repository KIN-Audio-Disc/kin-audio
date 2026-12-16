# PLAYLIST — the `kin-playlist/1` sibling contract

Status: **authoritative for playlist intent**. `schema/kin-playlist-1.json`
is the structural form; `src/validate.py` holds the named refusals;
`fixtures/golden/playlist-1.json` is test data. Identity, field meanings and the
no-new-id rule come from `docs/AUTHORITY.md` and
`KIN-AGENTS/docs/SHARE-BUNDLE.md:84-109`.

## Identity and shape

A playlist is identified by `(owner, key)` within this contract, with an
integer `revision` that changes exactly once per accepted edit. The host
spelling `kin-playlist:<owner>:<key>` is a deterministic projection of that
pair, not a UUID a host invents. `owner` is the account/device scope that owns
the intent; `key` is stable within that scope. Neither is a track id.

`entries` is an **ordered array** of `{release_id, track_no}` objects. The
order is part of the value: moving an entry is a change. A host track id, a
record ordinal, a path or a fingerprint is not an entry. Optional `pinned`
follows the LU01 limit (at most four pinned playlists); `created_at_tick` and
`updated_at_tick` are caller-supplied integers, not clock reads by this model.
`name` is a canonical text object whose `canon` must fit the LU01 16-byte name
field without guessing a truncation.

## Named refusals

In addition to the schema codes (`REQUIRED`, `TYPE`, `PATTERN`, `MAXIMUM`,
`MIN_LENGTH`, `MAX_LENGTH`, `ADDITIONAL_PROPERTY`, …):

| Code | Trigger |
|---|---|
| `PLAYLIST_DUPLICATE_ENTRY` | the same pair appears twice; order alone never disambiguates |
| `PLAYLIST_UNRESOLVED_PAIR` | a pair is absent from the supplied canonical `kin-release-song/1` reference; without a reference the document is structurally valid but unresolved |
| `PLAYLIST_OUT_OF_RANGE` | more than 64 entries, or a pair outside weaver's u32 `release_id` / u16 `track_no` bounds |
| `PLAYLIST_NAME_TOO_LONG` | `name.canon` exceeds the 16 UTF-8 bytes LU01 stores |
| `PLAYLIST_TIME_MISMATCH` | `updated_at_tick` precedes `created_at_tick` |

A refusal never partially imports: callers replace no state on failure.

## Projections

* KIN Connect `ListeningPlaylist` (derived UTC-day groups),
  `PersonalPlaylist` (owner intent) and `Collection(kind:'playlist')` carry
  ordered pairs; their `id`/`trackIds` are host projections with named losses.
* A weaver slot is 6 bytes: little-endian u32 `release_id` then u16 `track_no`
  (`weaver/docs/FORMAT.md` §3). A pair with no canonical resolution is refused,
  never written as a slot of zeroes.
* An LU01 liked bit is a **record ordinal** in one exact pinned pack, not a
  playlist entry. Without that pack digest the projection is refused
  (`UNMAPPED_ORDINAL`); a repack can renumber ordinals while pairs survive.

No host id, ordinal, UUID or digest is written back into `kin-playlist/1`.
