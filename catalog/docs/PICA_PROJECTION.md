# PICA_PROJECTION — canonical → Pica master → v3 wire

Status: **projection only**. `docs/RELEASE_SONG.md` and the schema remain the
authority; the validator is `kin-catalog validate` in `catalog/tools/rust`. `pica/`'s v3 wire carries one 12-byte
`AUDIO` frame with the full codec/bits enum (`pica/docs/CATALOG.md` §7.6,
§11.1, project pica 3.0.0); this module adds no global id, frame id, record
core or asset manifest. The projected master keeps `format_version` 2 (the
master JSON format); the pack header wire version is 3.
`catalog/tools/rust/src/project.rs` reads a validated `kin-release-song/1`
document and returns `(master, losses)`; `kin-catalog project` is its CLI.

The master is validated first with the Rust validator in `kin-catalog`. Any named refusal
raises a projection refusal (message: the joined `CODE <json-path>: <detail>`
strings; `.codes` carries the unique codes) and nothing is projected.

## Exact field mapping

| Pica master field | Canonical source |
|---|---|
| `format_version` | const `2` (master JSON format; the pack header wire version is `3`) |
| `vocabulary` | sorted unique `songs[*].tags` |
| `roles` | `["PRODUCER", "WRITER"]`; no other role has a wire slot |
| `releases[*].id` / `.title` | `release.release_id` / `release.title.canon` |
| `releases[*].cover_sha256` | `release.cover.sha256`, only when `cover` exists |
| `tracks[*].id` | pack-local row number `1..n` after sorting by `(release_id, track_no)` |
| `.title` / `.line` / `.track_no` / `.duration_s` | `song.title.canon` / `song.line.canon` / `song.track_no` / `song.duration_s` |
| `.album_id` / `.artist_id` / `.art` | `song.release_id` / const `0` / const `0` |
| `.audio` | `song.audio.asset_id` (the digest-derived u32; not identity) |
| `.artists` | `song.artists[*].name.canon`, sorted by `artists[*].order` (billing order) |
| `.credits` | `PRODUCER`/`WRITER` credits only, in canonical order, with `name.canon` |
| `.label` / `.released` | `release.label.canon` or `""` / a copy of `release.released`, only when present |
| `.isrc` / `.iswc` | `song.identifiers.isrc` / `.iswc`, only when present |
| `.tags` | sorted `song.tags`; every tag is in `vocabulary` |
| `.custom` | `{custom[*].name: custom[*].value}` plus projected USER credits; omitted when empty |
| `.audio_sha256` | `song.audio.sha256`, only when present |
| `.audio_codec` / `.audio_channels` / `.audio_sample_rate` / `.audio_bits_per_sample` | `song.audio.codec` / `.channels` / `.sample_rate_hz` / `.bits_per_sample`, in the exact names and units `picapack.audio_descriptor` reads (bare Hz int, u8 channels, `NONE`/`MP3`/`WAV`/`FLAC`/`AAC`/`OPUS`/`VORBIS`/`ALAC` string; `audio_bits_per_sample` only when the canonical audio carries `bits_per_sample`) |
| `assets` | sorted unique set of all `audio.sha256` values plus `cover.sha256` |

A `NONE` audio row projects codec `NONE`, rate `0`, channels `0`, `audio = 0`
and no `audio_sha256`/`audio_bits_per_sample`: `audio_descriptor` forbids any
parameter alongside `NONE`. An MP3 row without `bits_per_sample` lets the
packer use the only legal MP3 output width (16); every non-MP3 codec carries
`bits_per_sample` and projects `audio_bits_per_sample`. `art = 0` on every
record: release art lives in the pack's release art section, not in a record
frame.

Packer emission follows the single-frame v3 contract: every record carries
exactly one 12-byte `AUDIO` frame. `NONE` records carry codec `0` with all
zero fields; codecs `1..7` carry codec, channels, `bits_per_sample`, sample
rate and the asset id (which must be non-zero and equal to the core's
`audio_asset`). All codecs use the same frame; there is no second audio
frame and no legacy fallback.

A `USER` credit has no wire credit role. It becomes
`custom["credit:" + role_name.fold] = name.canon` and reports
`UNMAPPED_CREDIT_ROLE`; the canon name is never case-folded or guessed. If
that projected custom name is already present — from a canonical `custom` row
or another USER credit — the projection refuses with
`DUPLICATE_PROJECTED_CUSTOM_NAME` rather than overwriting either value.

### Pack-local id rule

`tracks[*].id` exists only to order pack rows and is **not canonical
identity**. Reordering songs by `(release_id, track_no)` renumbers these ids;
the identity stays the pair, projected as `(album_id, track_no)`. No digest,
path, ordinal or custom name is promoted to an id, and no new global id is
invented.

## Losses

Losses are unique names in deterministic order (release before songs):

- `ART_SOURCE_REQUIRED` — a cover is present. The master carries only its
  hash; the packer additionally needs the vendored RGB444 source image for
  that hash. No image bytes are invented or generated here.
- `UNMAPPED_CREDIT_ROLE` — a USER credit was projected into `custom`, not a
  `CREDIT` frame.

Both are reported to the caller and written by `--loss-out`; neither changes
the frozen wire. A collision is a refusal, not a loss.

## Consumer projections

The canonical pair survives the Pica hop unchanged: canonical `(release_id,
track_no)` → master `(album_id, track_no)` → pica record core offsets 18 and
12 (`pica/docs/CATALOG.md` §6). `catalog/tools/rust/tests/test_project_pica.rs` parses those core
fields from the packed bytes and asserts equality with the canonical doc.

KIN Connect consumes the canonical document directly through
`packages/interconnect/src/kin-catalog.ts` (`parseCanonical` /
`viewFromCanonical`); its fingerprint ids are host projections, not identity.
leafOS needs no ABI change: the already-exported `lk_wasm_queue_release` and
`lk_wasm_queue_track` (`leafos/src/wasm_bridge.c:2649-2657`, export list
`leafos/CMakeLists.txt:1238-1239`) carry the same pair from the transport queue,
and `lk_wasm_audio_asset` resolves bytes through the asset manifest. Neither
consumer re-parses the master or invents an id.

## Purity and CLI

Packer input stays a pure function of the projected master: the same master
JSON packs to the same bytes on repeated calls, with no packer state, clock,
RNG or mutation of the master. Tests call `picapack.pack_master(master)` twice
and compare pack bytes.

```sh
kin-catalog project CANONICAL.json [-o master.json] [--loss-out losses.txt]
```

`stdout` is `OK <canonical-path>` followed by `LOSS <code>` lines, or
`REFUSAL <canonical-path>: <codes>` on failure (exit 1). JSON is sorted,
indented two spaces, UTF-8 and newline-terminated; a refusal writes no file.
Without `-o` no master file is written (the run only reports status/losses),
matching `kin-catalog ingest`.
