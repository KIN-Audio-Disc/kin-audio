# RELEASE_SONG — the canonical `kin-release-song/1` contract

Status: **authoritative**. This file, `catalog/schema/kin-release-song-1.json`
and `catalog/src/validate.py` are the authority for release and song data in
KIN. The authority lives in `kin-engines`, not in KIN-AGENTS: KIN Connect,
leafOS and the web consume it from this repository. Pica remains a
proof-of-concept serialization/projection of this model; its v2 wire
(`pica/docs/CATALOG.md`) is unchanged by this contract except for the
additive `AUDIO2` amendment (`pica/docs/CATALOG.md` §7.7, §11.1, ADR 0007 §2)
— this contract accepts its codec/key set and `bits_per_sample`, and adds no
record core or asset manifest of its own.
Phase 1 is the foundation: contract, schema, validator, golden fixture, tests
and gate wiring. It does not include an ID3 importer, a Pica projector or any
consumer change.

## 1. Identity

Identity is **ONLY** `(release_id, track_no)`, per
`KIN-AGENTS/docs/SHARE-BUNDLE.md:84-103`: `release_id` is pica's record
`album_id` and `track_no` is pica's record `track_no`. The pair is the whole
key. A record ordinal, a path, a fingerprint, a rating, an ISRC, a digest or a
custom name is never promoted to identity; where a source cannot be projected
to the pair without guessing, the operation refuses by name. **No new global
id is invented.** The digest-derived `audio.asset_id` names bytes, not a track
(`pica/docs/CATALOG.md` §15.1).

## 2. Fields

Top level: `schema` is the const `kin-release-song/1`; `release` is one object;
`songs` is a non-empty array. Every object closes with `additionalProperties:
false`; an undeclared field is a refusal, never ignored.

A **text object** is `{canon, fold}` everywhere (release/song titles, display
artist, label, artist names, credit names and `role_name`). `canon` is the
authoritative non-empty string; `fold` is a non-empty printable-ASCII string
(`^[ -~]+$`). The validator checks the shape of `fold`, not a folding
algorithm; the canonical text is never replaced by its fold.

| Place | Required | Optional |
|---|---|---|
| `release` | `release_id` integer 1..4294967295; `title`, `display_artist` text | `label` text; `released` `{y:1..9999, m:1..12, d:1..31}`; `cover` |
| `release.cover` | `sha256` (64 lowercase hex); `art` array | — |
| `cover.art[]` | `kind` `MEDALLION`\|`TILE`, `sha256`, `w`, `h`, `fmt` const 1 (RGB444), `bytes` | — |
| `songs[]` | `release_id`, `track_no` integer 1..65535, `title`, `line` text, `duration_s` integer ≥1, `artists`, `credits`, `tags`, `identifiers`, `audio`, `provenance` | `custom` |
| `artists[]` | `name` text, `order` integer ≥0 (`order` is billing order, not an id) | — |
| `credits[]` | `role` `PRODUCER`\|`WRITER`\|`USER`, `name` text | `role_name` text — required for `USER`, forbidden for `PRODUCER`/`WRITER` |
| `tags[]` | unique printable-ASCII strings | — |
| `identifiers` | — | `isrc` `^[A-Z0-9]{12}$`, `iswc` `^T[0-9]{10}$` |
| `audio` | `codec` `NONE`\|`MP3`\|`WAV`\|`FLAC`\|`AAC`\|`OPUS`\|`VORBIS`\|`ALAC`, `channels` 0..2, `sample_rate_hz` 0..192000, `asset_id` 0..4294967295 | `bits_per_sample` 8\|16\|24\|32, `sha256`, `key` `^audio/<sha256>\\.(mp3\|wav\|flac\|aac\|opus\|ogg\|m4a)$`, `bytes` ≥0 |
| `provenance` | `source_refs` array of `{system, key}`, `id3` array of `{id, encoding 0..3, language, description, flags 0..255, value_base64}` | — |
| `custom[]` | unique folded-ASCII `name`, string `value` | — |

Audio invariants: with `sha256` present, `asset_id == int(sha256[:8], 16)`
and `key == "audio/" + sha256 + "." + ext`, where `ext` is the codec's
asset-key extension: `MP3 -> mp3`, `WAV -> wav`, `FLAC -> flac`,
`AAC -> aac`, `OPUS -> opus`, `VORBIS -> ogg`, `ALAC -> m4a` (one key, two
media: eMMC path and R2 object key, `pica/docs/CATALOG.md` §15.3); `NONE`
means `channels`, `sample_rate_hz` and `asset_id` are 0 and no `sha256`,
`key`, `bytes` or `bits_per_sample` is present; a non-`NONE` codec means 1..2
channels and a rate above 0. `bits_per_sample` is the output sample width and
must be legal for the codec: MP3 16 (optional — the only legal value, and the
legacy `AUDIO` fallback reads it as 16), WAV PCM 8/16/24/32, FLAC 8/16/24,
Vorbis 16 (the `lib-vorbis` i16 profile), ALAC 16/24/32, AAC/Opus 16 (reserved
wire values until their crates land). `bits_per_sample` is required for every
non-`MP3` codec. Cover art obeys `bytes == 2 * w * h`. Every song's
`release_id` equals `release.release_id`, and the pair is unique across
`songs`. `custom` names are unique within a song.

**Ingest codec policy (not changed here).** `src/ingest.py` still normalises
ID3-tagged audio to `codec: "MP3"` and its `.mp3` key; widening ingest's
format detection/normalisation is host-tool work (ADR 0007 WP-C/WP-E), not
this contract. Non-MP3 canonical documents enter through direct
authoring/projection and are validated here.

## 3. Named refusals

Refusals are `CODE <json-path>: <detail>`; `$` is the document root, `.field`
an object member and `[n]` an array index. A refusal never partially imports.

| Code | Trigger |
|---|---|
| `MISSING_SCHEMA` / `REQUIRED` | missing `schema` / missing other required member |
| `TYPE` / `CONST` / `ENUM` | wrong JSON type / wrong const / value outside enum |
| `ADDITIONAL_PROPERTY` | field not declared by `properties` |
| `BAD_FOLD` / `PATTERN` | bad printable-ASCII fold (including tags and custom names) / other pattern mismatch |
| `MINIMUM` / `MAXIMUM` / `MIN_LENGTH` / `MAX_LENGTH` / `MIN_ITEMS` / `MAX_ITEMS` / `UNIQUE_ITEMS` | declared numeric, length or array constraint violated |
| `MISSING_PIN` | required `release_id`, `track_no` or `duration_s` pin is absent or invalid |
| `AMBIGUOUS_DATE` | TDRC and TYER years conflict; neither is guessed |
| `DUPLICATE_TRACK_KEY` | repeated `(release_id, track_no)` |
| `RELEASE_ID_MISMATCH` | song `release_id` differs from `release.release_id` |
| `AUDIO_ASSET_ID_MISMATCH` / `AUDIO_KEY_MISMATCH` | digest-derived `asset_id` / derived `key` disagrees (including a key extension that does not match the codec) |
| `NONE_WITH_PARAMETERS` / `MP3_MISSING_PARAMETERS` / `AUDIO_MISSING_PARAMETERS` | codec/parameter contradiction (NONE carrying any parameter/asset key; MP3 or another codec missing channels, rate or required bits) |
| `AUDIO_BITS_ILLEGAL` | `bits_per_sample` is not legal for the codec |
| `USER_CREDIT_ROLE_NAME_REQUIRED` / `CREDIT_ROLE_NAME_FORBIDDEN` | credit role/role_name contradiction |
| `DUPLICATE_CUSTOM_NAME` | repeated custom name in one song |
| `ART_BYTES_MISMATCH` | art `bytes != 2*w*h` |
| `UNMAPPED_ID3V1`, `UNMAPPED_POPM`, `UNMAPPED_APIC`, `UNMAPPED_TPE2`, `UNMAPPED_TDRC`, `UNMAPPED_TAG`, `UNMAPPED_COMM`, `UNMAPPED_SOURCE_REF`, `AMBIGUOUS_TRACK_KEY` | a source datum has no safe projection to this model or to the canonical pair; named here for the importer/projector, not implemented in Phase 1 |
| `UnsupportedKeywordError` | schema keyword outside the supported subset; raised with a JSON path, not ignored |

The validator supports only `$schema`, `$id`, `title`, `description`, `type`,
`required`, `properties`, `additionalProperties`, `enum`, `const`, `pattern`,
`minimum`, `maximum`, `minLength`, `maxLength`, `items`, `minItems`,
`maxItems` and `uniqueItems`. It is pure Python 3 stdlib: no clock, RNG,
network or dependency. CLI: `python3 src/validate.py <schema.json>
<instance.json>` prints `OK <instance-file>` or one `REFUSAL <instance-file>:
<CODE> <json-path>: <detail>` line per refusal, exiting 0 or 1.

## 4. ID3 → canonical → Pica mapping

Pica column describes a **projection only**; it never feeds authority back into
this document. The v2 wire stays as it is (`pica/docs/CATALOG.md`).

| ID3 | Canonical destination | Pica v2 projection (PoC) | Refusal instead of guessing |
|---|---|---|---|
| `TIT2` | `songs[i].title` | `core.title_sid` | empty text → `REQUIRED`/`MIN_LENGTH` |
| `TPE1` | `songs[i].artists[j].name` in frame order; first is the billing artist and feeds `line` | `core.line_sid` + `ARTIST` frames `0x0001` | no artist → `MIN_ITEMS` |
| `TLEN` | advisory only; `duration_s` comes from an explicit pin | `core.duration_s` | missing/invalid pin → `MISSING_PIN`; never convert a guess |
| `TPE2` | `release.display_artist` when present (album artist) | no dedicated v2 field | `UNMAPPED_TPE2` if a wire slot is demanded |
| `TALB` | `release.title` | string table only; release is keyed by `album_id` | `REQUIRED` when absent |
| `TDRC`/`TYER` | `release.released` only for a full `YYYY-MM-DD` | `RELEASED` frame `0x0004` | partial/free-text date → `UNMAPPED_TDRC`; conflicting years → `AMBIGUOUS_DATE` |
| `TCON` | `songs[i].tags`, folded ASCII, unique | `TAGS` bitmask `0x0007` over the controlled vocabulary | unknown genre term → `UNMAPPED_TAG` |
| `TSRC` | `songs[i].identifiers.isrc` | `ISRC` frame `0x0005` | wrong shape → `PATTERN` |
| `TXXX` | `provenance.id3` row (id/encoding/language/description/flags/raw value); folded name/value pairs may also become `custom[]` | `USER` frame `0x0008` or user-defined `0x8000..0xFFFF` | repeated custom name → `DUPLICATE_CUSTOM_NAME` |
| `COMM` | `provenance.id3` row only | no v2 frame | promoting it to tag/credit → `UNMAPPED_COMM` |
| `POPM` | nothing: rating/count are observations, not song data | no v2 frame | `UNMAPPED_POPM` |
| `APIC` | `release.cover.sha256` over image bytes; `art[]` rows with `fmt` 1 and `bytes == 2*w*h` | release art section (§7.5, §13), never record `art_asset` | non-RGB444 or no geometry → `UNMAPPED_APIC` |
| ID3v1 | title/artist/album are audit text; its track ordinal is never identity | no projection without the pinned pack | `UNMAPPED_ID3V1` unless `(release_id, track_no)` comes from an explicit pinned source |

## 5. Consumer views

`docs/ID3_INGEST.md` is the host-side ingestion contract; `docs/PICA_PROJECTION.md`
is the PoC serialization contract. KIN Connect's
`packages/interconnect/src/kin-catalog.ts` parses this document into its own
`KINTrack`/`Collection` nouns, and leafOS carries the same pair through its
existing `lk_wasm_queue_release` / `lk_wasm_queue_track` exports. Both are
projections: neither owns this authority.

## 6. Checkable form

`catalog/schema/kin-release-song-1.json` is draft 2020-12 with `$id`
`kin-release-song/1`; `catalog/fixtures/golden/canonical-1.json` is the clean
fixture (two songs, both codecs, `bits_per_sample` on the MP3 song, both art
kinds and non-ASCII canon with ASCII fold); `catalog/tests/test_validate.py`
mutates copies of that fixture for the named refusals, including the AUDIO2
codec/extension/bit-depth rules. The CTest entry `catalog` runs unittest from the engine source
directory with `PYTHONPATH` set; the root gate lists `catalog` in
`KIN_GATE_ENGINES`.
