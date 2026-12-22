# picauthor — the JSONL master-catalog authoring path (Rust)

`picauthor` is the Rust binary in `tools/rust` (`src/bin/picauthor.rs`, shared
library modules in `src/`), over the same owned `kin-lib` rlibs as `picapack`.
Owner decision 2026-12-21 (option C): **SQLite is dropped from picauthor.**

The **JSONL master** (`pica-master-jsonl` v1: one header line
`{"format": "pica-master-jsonl", "version": 1}` plus one
`{"row": {...}, "table": "..."}` line per row, tables in dependency order, rows
in primary-key order) is the **one authoring authority**. The committed
`fixtures/catalog.seed.jsonl` is that file. Every command mutates the JSONL
master in memory and writes it back canonically; there are no migrations, no
SQLite, and no `.db` path — `--db`, `migrate` and a `.db`/`.sqlite` master are
refused by name.

The packer (`picapack`, same workspace) stays the single byte-authority:
`picauthor pack` runs the integrity gates and then packs through
`picapack::pack::pack_master` — the master is never a second format. The
committed golden `fixtures/catalog.seed.pack` (676,908 B, sha256
`a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b`) is
reproduced byte for byte from `fixtures/catalog.seed.jsonl`.

Host-only tooling: zero third-party crates, no network in the authoring path.
Nothing here ships on the device; the freestanding rules (`src/`, `include/`)
are untouched.

## Commands

All commands take `--master M.jsonl` (default `./master.jsonl`; `--jsonl` is an
accepted alias). The binary is built at `pica/build/rust/debug/picauthor` by
the workspace (or `cargo run --locked --bin picauthor -- …` from
`tools/rust`).

| Command | What it does |
|---|---|
| `seed <fixture.json> [--fixture F] [--cover-slug S]` | Seed one recorded Discogs fixture, **offline**. Idempotent: re-running reuses the same release/recording/work ids rather than duplicating. Default fixture: `fixtures/discogs/kind-of-blue.json` |
| `seed-all [--dir fixtures/discogs]` | Seed the whole catalog: every `seed-*.json` in `D` (default `fixtures/discogs/`), sorted, **offline**. The Python `--online` fetch is dropped — recording a fixture is an operator step (`docs/SEEDING.md`) |
| `check` | Run the pre-pack integrity gates, exit non-zero naming each refusal |
| `pack -o OUT.pica [--budget N]` | Run the integrity gates, then pack. `--budget` defaults to the packer's `DEFAULT_BUDGET` (8,388,608 B) |
| `export -o OUT.jsonl` | Canonical JSONL rewrite of the master (header line + rows in fixed table/PK order, keys sorted, non-ASCII raw) |
| `import IN.jsonl` | Merge the rows of `IN.jsonl` into the master by primary key, in dependency order (`recording_credit` is keyed by `(recording_id, role, name)`) |
| `manifest [--out OUT] [--art-dir DIR] [--no-art-write] [--allow-missing-art LIST]` | Regenerate `fixtures/catalog.assets.json` from the master + `fixtures/audio/provenance.json` + `fixtures/audio/mp3/`; writes `fixtures/art/<sha256>.rgb444` unless `--no-art-write` |
| `report` | What audio the master has: recordings with audio, bytes, per-row descriptor |
| `art-publish [--out-dir DIR] [--no-write] [--allow-missing-art LIST] [--json]` | Publish the art section only (`art/<sha256>.rgb444`) and print the entries (`--json` prints the manifest's `art` array) |
| `select [--limit N] [--out PATH]` | Offline: match each release's track titles against the fixture's `videos[]`, write `fixtures/audio/selection.json` |
| `prune [--selection PATH] [--dry-run]` | Keep only the selected recordings (12 deletions, count per step) |
| `fetch [--selection PATH] [--force] [--dry-run]` | `yt-dlp` → `ffmpeg` → `ffprobe` the selection, attach by content hash, update the JSONL master + `provenance.json` |
| `run [--limit N] [--force]` | `select` then `fetch`, then `report` |
| `attach` | Offline replay of `fixtures/audio/provenance.json` onto the master (the effect of `fetch`, from its own audit file) |
| `--selftest` | The whole JSONL path offline: seed idempotency, JSONL round-trip, every named refusal, pack gate, golden pack, manifest byte parity, the full pipeline, art refusals, one passing run of every subcommand |

`--db`, `migrate`, `--online`, `--release-id` and `--refresh` are gone and
refused by name (exit 2). A `.db`/`.sqlite`/`.sqlite3` master path is refused
by name (exit 1). `picapack` refuses the same paths.

## Art and audio: two published artefacts, one manifest

`fixtures/catalog.assets.json` is GENERATED and carries two sections of the
same entry shape — `{id, sha256, key, bytes, release, …}` — so a consumer reads
the file once and handles either kind in one loop (the same `key` on eMMC and
on R2, `docs/CATALOG.md` §15.3):

| Section | Written by | Names |
|---|---|---|
| `assets[]` | `picauthor manifest` | `audio/<sha256>.mp3` per recording |
| `art[]` | `picauthor manifest` / `picauthor art-publish` | `art/<sha256>.rgb444` per release **and per size** — MEDALLION 176x176 (61,952 B) and TILE 52x52 (5,408 B) |

An `art[]` entry adds only what a consumer cannot invent: `release_id` (the key
`pica_release_art_at()` takes), `kind` / `kind_id` (MEDALLION / TILE — the two
sizes are independent, `docs/CATALOG.md` §13.2 and §13.4), `w` / `h` / `fmt` (the wire
descriptor's own values), and `source_sha256` (the cover MASTER the pixels came
from — provenance, never the address).

The published bytes are the pack's bytes: they come from
`cover::art_payloads()` (`tools/rust/src/cover.rs`), the same function that
writes the art section of the pack — no re-quantise, no resize, no dither
(RGB444, undithered, at the pack's own two sizes). The digest is computed from
those bytes and never copied from a column; an optional declared digest map is
checked and a disagreement is refused (`ART_DIGEST_MISMATCH`). The artefacts
land in `fixtures/art/<sha256>.rgb444`, so the key names a real file on the
publishing side. Regenerating the manifest from the committed master
reproduces `fixtures/catalog.assets.json` **byte for byte** (including the
frozen `_comment` text and the `resolved_via` phrase, which are kept verbatim
for that reason).

A future KDP resource stream reads one entry and sends it: `res_declare`
(kind=image, size=`bytes`), `res_chunk` (the file at `key`), `res_commit`
(the device checks what it received against `sha256`).

```bash
picauthor manifest --master fixtures/catalog.seed.jsonl
picauthor art-publish --master fixtures/catalog.seed.jsonl --no-write --json
```

Refusals are by name, with the release spelled out — `ART_MISSING` (no cover
row), `ART_MALFORMED` (cover hash not 64 lowercase hex, a kind with no name, or
a cover hash whose bytes cannot be decoded), `ART_SIZE` (a payload that is not
`2*w*h` for its kind), `ART_DIGEST_MISMATCH` (a declared digest, or an existing
file of the same name, that disagrees with the bytes). A release that is
deliberately artless must be named in `--allow-missing-art`, so its absence is
a decision rather than a manifest that quietly forgot it.

## Catalog seed (`seed-all`)

The device catalog is twenty classic albums recorded verbatim as
`fixtures/discogs/seed-<slug>.json` (see `docs/CATALOG.md` §12.1 for the table
and §12.4/§12.10 for the operator procedure). `seed-all` seeds the directory in
sorted order, so ids are deterministic; reseeding identical fixtures exports
byte-identical JSONL (recordings match on ISRC where present, else on the
release's track position; removed tracks are pruned with orphaned works). The
seeder discovers every `seed-*.json` — there is no in-tool catalog list any
more.

Mapping notes (operator detail lives in `docs/CATALOG.md` §12.5): only audio
tracklist entries are seeded (structural `type_` rows and position-`Data`
sessions are skipped); UPC is a typed UPC identifier or a 12/13-digit Barcode;
extraartists roles map writers (`writ`/`words by`/`compos`/`lyric`,
release-level union track-level, shares split as evenly as possible),
`PRODUCER` credits (the word `producer`), and featurings (`feat` →
`recording_featuring`, billed after the primary artist); the primary release
image becomes a stand-in cover asset row linked from `release_cover` (device
`art_asset` stays 0 until real art binaries are vendored — the wire format is
frozen). The per-release audio descriptor (`audio_codec` `MP3`,
`audio_sample_rate` `44100` bare Hz, `audio_channels` from
`formats[].descriptions`: `Mono` → 1, otherwise 2; both tokens refused) is
written on every recording row.

## Master shape (the JSONL tables)

The twelve tables are the schema the retired SQLite migrations defined, now
expressed as data in `tools/rust/src/rows.rs` — `artist`, `work`, `asset`,
`tag`, `recording`, `work_right`, `recording_credit`, `recording_featuring`,
`release`, `release_track`, `release_cover`, `recording_tag`. `export` orders
them in dependency order and each table by its primary key
(`artist.id`, `work.id`, `asset.sha256`, `tag.name`, `recording.id`,
`work_right.work_id, writer`, `recording_credit.recording_id, role, name`,
`recording_featuring.recording_id, pos`, `release.id`,
`release_track.id`, `release_cover.release_id`,
`recording_tag.recording_id, tag`). Identifiers are typed fields:
`recording.isrc`, `work.iswc`, `release.upc`, `release.discogs_release_id`
(the seed upsert key; an EXTERNAL key, never a device id). Orphans are caught
by `check`, not by the file.

Derived packer mapping (the only one — `tools/rust/src/master.rs`
`rows_to_master`, shared by every path): one pack track per `release_track` row
(track id = `release_track.id`); `WRITER` credits come from `work_right`
writers; `track.rights` carries the shares; `track.audio_sha256` must name a
row in `asset`.

## Integrity gates (before packing)

`check` — and therefore `pack` — refuses, naming the reason: duplicate
ISRC (case-insensitive); a track pointing at a missing release (or recording);
a tag outside the vocabulary; rights shares not summing to 100; an asset hash
with no row (recording or cover); a featuring pointing at a missing recording;
a cover pointing at a missing release; a cover hash with no row in asset; an
audio codec outside `MP3`/`NONE`, a non-positive or non-Hz sample rate, a
channel count outside `1..2`, and a `NONE` recording carrying a rate or channel
count. The packer itself re-checks the master-shaped half plus its own gates
(malformed identifiers, unknown credit roles, empty durations, non-increasing
ids, flash budget).

## Fixture policy

`fixtures/discogs/kind-of-blue.json` is a recorded, abridged Discogs release
payload. The seeder parses artists, tracklist (positions, `m:ss` durations,
per-track ISRC/ISWC identifiers), `Written-By` / `Producer` extra-artists
(writers split 100 evenly into `work_right`; producers into
`recording_credit`), genres/styles into the tag vocabulary, and mints
deterministic fixture asset hashes. No socket opens: the host tool is offline
only (`docs/SEEDING.md`).

## Rebuilding the committed catalog offline

```bash
picauthor seed-all --dir fixtures/discogs --master /tmp/catalog.jsonl
picauthor prune    --master /tmp/catalog.jsonl --selection fixtures/audio/selection.json
picauthor attach   --master /tmp/catalog.jsonl          # replays provenance.json
picauthor export   --master /tmp/catalog.jsonl -o /tmp/catalog.seed.jsonl
cmp /tmp/catalog.seed.jsonl fixtures/catalog.seed.jsonl  # byte-identical
picauthor pack     --master fixtures/catalog.seed.jsonl -o /tmp/catalog.seed.pack
picauthor manifest --master fixtures/catalog.seed.jsonl --out /tmp/assets.json --art-dir /tmp/art
cmp /tmp/assets.json fixtures/catalog.assets.json        # byte-identical
picauthor --selftest
```
