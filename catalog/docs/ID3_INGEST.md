# ID3 ingestion — `kin-release-song/1`

Phase 2 is host-side: the Rust `kin-catalog` host tools in `catalog/tools/rust`
(zero third-party crates over the owned `kin-lib` rlibs; no mutagen/jsonschema/Pillow
and no pip install). Pica is still only a projection; the v3 wire
(`pica/docs/CATALOG.md` §7.6, §11.1, project pica 3.0.0) carries one 12-byte
`AUDIO` frame with the full codec/bits enum. The authority is
`docs/RELEASE_SONG.md`, the schema and the Rust validator (`kin-catalog validate`).

**Codec normalisation stays MP3 here.** `kin-catalog ingest` emits
`codec: "MP3"` and the `.mp3` key for every ID3 audio file it imports; the
canonical schema accepts the full codec/key set and `bits_per_sample` for
documents authored outside this importer, but widening ingest's format
detection/normalisation is host-tool work (ADR 0007 WP-C/WP-E), not this
change. `bits_per_sample` is omitted on ingest output because MP3's only
legal width is 16 and the AUDIO frame reads it as 16.

## Parser scope (`lib-id3` strict mode via `catalog/tools/rust`)

`parse_id3(data) -> Id3Document` reads at most one leading ID3v2 tag
(`version = (2,2)/(2,3)/(2,4)`, `(0,0)` when absent) and one trailing ID3v1
tag. `Id3Frame` carries `id`, `encoding`, `language`, `description`, `flags`,
`value` (payload after structural bytes) and `base64` (of `value`).
`strip_id3(data)` returns audio bytes with both tags removed; the digest is
always over those bytes.

Syncsafe tag sizes, v2.2 24-bit and v2.3 32-bit frame sizes are parsed
strictly. Text encodings are 0 ISO-8859-1, 1 UTF-16 **with BOM**, 2 UTF-16BE,
3 UTF-8. Frames with special payloads: `TXXX`/`TXX` (encoding, description,
value), `COMM`/`COM` (encoding, ISO-639-2 language, description, value),
`APIC`/`PIC` (encoding, MIME/image format, type, description, image),
`POPM`/`POP` (email, rating byte, optional counter). Other frames keep raw
bytes; `T*` frames are decoded for validation. ID3v1 fields become synthetic
text frames `VTI2`, `VTP1`, `VALB`, `VYER`, `VCOM`, `VTRK`, `VGEN` and set
`v1=True`; its track byte is never an identity.

### Parser refusals (`Id3Refusal.code`)

| Code | Trigger |
|---|---|
| `BAD_HEADER` | bad magic/short header, reserved tag-flag bits, bad syncsafe tag size |
| `UNSUPPORTED_VERSION` | any major.minor other than 2.2, 2.3, 2.4 |
| `UNSUPPORTED_FLAGS` | tag unsynchronisation/extended header/experimental/footer, or frame compression/encryption/grouping/frame-unsynchronisation/reserved bits |
| `BAD_FRAME_SIZE` | zero/invalid frame size or a frame larger than the tag |
| `BAD_TEXT_ENCODING` | unknown encoding, malformed UTF-8/UTF-16/BOM, bad language |
| `TRUNCATED_FRAME` | tag body, frame header, terminator or required payload byte missing |
| `BAD_FRAME_ID` | non-alphanumeric/short frame id or non-zero padding |

Nothing is silently repaired: no de-unsynchronisation, no extended-header skip.

## Mapping and losses (`catalog/tools/rust/src/ingest.rs`)

`ingest(data, *, release_id, track_no, duration_s, channels, sample_rate_hz,
allow_v1=False, cover_art_json=None) -> (doc, losses)`. Identity is only the
explicit integer pins; TRCK, paths, digests and ID3v1 track bytes are never
promoted. `duration_s` is also an explicit pin: ID3 has no authoritative
whole-second duration, and a placeholder would be a guess. `source_refs` records
the two identity pins as
`{system:"pin", key:"release_id=<n>"}` and `{system:"pin", key:"track_no=<n>"}`.

`TIT2`→song title, `TPE1`→artists in frame order (first is `line`), `TALB`→
release title, `TPE2`→display artist, full `TDRC`/`TYER` dates→`released`,
`TCON`→folded unique tags, `TSRC`→ISRC, `TXXX`→`custom` plus a `provenance.id3` row. Every
v2 frame also gets a `provenance.id3` row. `COMM`/`POPM` stay observations
(provenance only/nowhere); APIC becomes `release.cover` when the caller supplies
RGB444 descriptors. v2.2 aliases (`TT2`, `TP1`, `TP2`, `TAL`, `TYE`, `TCO`,
`TRC`, `TXX`, `COM`, `PIC`, `POP`, `TRK`) map to the same destinations.

`cover_art_json` is either one descriptor or `{"art": [descriptor, ...]}`;
each descriptor has `kind` (`MEDALLION`/`TILE`), `w`, `h`, `sha256`, optional
`bytes` and `fmt` (must be 1). `bytes == 2*w*h` and `fmt == 1` are enforced.
`cover.sha256` is the digest of APIC image bytes, never of the descriptor.

Missing `TIT2`/`TPE1`/`TALB` are omitted from the document so the validator
reports `REQUIRED`. A document is returned only when `validate()` is clean;
otherwise `IngestRefusal` carries the named validator refusals.

### Loss report (named strings; deduplicated)

| Code | Trigger |
|---|---|
| `UNMAPPED_ID3V1` | ID3v1 present and `--allow-id3v1` not given (v1 fields ignored) |
| `UNMAPPED_APIC` | APIC/PIC present but no cover descriptors, or extra APIC frames |
| `UNMAPPED_COMM` | COMM/COM (or permitted VCOM) never promoted to credit/tag |
| `UNMAPPED_POPM` | POPM/POP rating and play count are observations |
| `UNMAPPED_TAG` | a TCON/TCO-equivalent genre folds to empty |
| `AMBIGUOUS_DATE` | refusal: TDRC and TYER years conflict; no guess is made |
| `UNMAPPED_TPE2` | display artist taken from the first artist when TPE2 is absent |
| `UNMAPPED_TDRC` | TDRC/TYER is absent, year-only or free-text; no `released` field is emitted |
| `MISSING_PIN` | required `release_id`, `track_no` or `duration_s` pin is absent or invalid |
| `UNMAPPED_TXXX` | TXXX description folds to empty (no custom row) |
| `AMBIGUOUS_TRACK_KEY` | TRCK/v1 track byte present; never used as identity |

## CLI (`catalog/tools/rust` — `kin-catalog ingest`)

```
kin-catalog ingest AUDIO --release-id 1030 --track-no 1 \
  --duration-s 223 --channels 2 --sample-rate 44100 \
  [--allow-id3v1] [--art-json art.json] \
  [--out doc.json] [--loss-out losses.txt]
```

Stdout is `OK <path>` followed by one `LOSS <code>` line per loss, or
`REFUSAL <path>: <named codes>` on failure (exit 0/1). A refusal writes no
files. `--out` uses `sort_keys=True`, `indent=2`, UTF-8 and a trailing newline,
so repeated runs are byte-identical.

Text folding lives in `catalog/tools/rust/src/fold.rs` (with the generated NFKD table): `NFKD → ascii-ignore → collapse
whitespace`, with the canon's case preserved. Pica's `fold()` additionally
casefolds (lowercases); the canonical golden fixture and the pinned pairs
(`Ada Étoile`→`Ada Etoile`, `Björk`→`Bjork`) require case-preserving folds, so
this is a deliberate deviation from that one step of pica's helper. A
non-empty canon with an empty fold raises `FoldRefusal` (`EMPTY_FOLD`).
