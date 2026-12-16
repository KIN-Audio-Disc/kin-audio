# picauthor — SQLite master-catalog authoring path

The packer (`tools/picapack/picapack.py`) stays the single byte-authority.
`picauthor` keeps the *master* in a SQLite DB, reviews it as JSONL, and
packs **through** `picapack.pack_master` — the DB is a convenience, never a
second format. Packing the DB and packing its JSONL export yields
byte-identical images (proved in `--selftest`).

Host-only tooling: Python 3 + stdlib `sqlite3`. Nothing here ships on the
device; the freestanding rules (`src/`, `include/`) are untouched.

## Commands

All commands take `--db PATH` (default `./master.db`).

| Command | What it does |
|---|---|
| `migrate` | Apply pending forward-only migrations from `migrations/` (`0001_initial.sql`, then `0002_*.sql`, …), once each, recorded in `schema_migrations` |
| `seed [--fixture F \| --online --release-id N]` | Seed one release. Default: the recorded Discogs fixture, **no network**. `--online` fetches `api.discogs.com/releases/N` instead (needs `DISCOGS_TOKEN` in the environment, never in a file). Idempotent: re-running reuses the same release/recording/work ids rather than duplicating |
| `seed-all [--dir D] [--online [--refresh]]` | Seed the whole catalog: every `seed-*.json` in `D` (default `fixtures/discogs/`), sorted, **no network**. `--online` first fetches the missing fixtures verbatim per `SEED_CATALOG` (artist/title verified before recording; a 429 stops the run, exit 3). Full procedure and rate limit: `docs/SEEDING.md` |
| `export -o OUT.jsonl` | Dump the master as JSONL (header line + one `{"table", "row"}` object per line, fixed table/PK order) — the review surface |
| `import IN.jsonl` | Load a JSONL export into the DB (migrates first; `INSERT OR REPLACE` in dependency order, one transaction) |
| `pack -o OUT.pica [--jsonl F] [--budget N]` | Run the integrity gates, then pack. `--jsonl` packs a JSONL export instead of `--db` — same bytes by construction |
| `check` | Run the pre-pack integrity gates, exit non-zero naming each refusal |

`--selftest` proves the whole path offline: migrate-from-scratch table
list, fixture seed idempotency with sockets blocked, JSONL round-trip
byte-equality, all five refusals, DB-pack == JSONL-pack bytes, and one
passing run of every subcommand above.

## Art and audio: two published artefacts, one manifest

`fixtures/catalog.assets.json` is GENERATED and carries two sections of the
same entry shape — `{id, sha256, key, bytes, release, …}` — so a consumer reads
the file once and handles either kind in one loop (the same `key` on eMMC and
on R2, `docs/CATALOG.md` §15.3):

| Section | Written by | Names |
|---|---|---|
| `assets[]` | `audio_fetch.py manifest` | `audio/<sha256>.mp3` per recording |
| `art[]` | `tools/picauthor/art_publish.py` (called by the same `manifest`) | `art/<sha256>.rgb444` per release **and per size** — MEDALLION 176x176 (61,952 B) and TILE 52x52 (5,408 B) |

An `art[]` entry adds only what a consumer cannot invent: `release_id` (the key
`pica_release_art_at()` takes), `kind` / `kind_id` (MEDALLION / TILE — the two
sizes are independent, `docs/CATALOG.md` §13.2 and §13.4), `w` / `h` / `fmt` (the wire
descriptor's own values), and `source_sha256` (the cover MASTER the pixels came
from — provenance, never the address).

The published bytes are the pack's bytes: they come from
`picapack.art_payloads()`, imported rather than reimplemented, so nothing is
re-quantised, resized or dithered at publish time (RGB444, undithered, at the
pack's own two sizes). The digest is computed from those bytes and never copied
from a column; if the master ever pins one (an optional
`release_art(release_id, kind, sha256)` table) it is checked and a disagreement
is refused. The artefacts land in `fixtures/art/<sha256>.rgb444`, so the key
names a real file on the publishing side.

A future KDP resource stream reads one entry and sends it: `res_declare`
(kind=image, size=`bytes`), `res_chunk` (the file at `key`), `res_commit`
(the device checks what it received against `sha256`).

```bash
python3 tools/picauthor/audio_fetch.py manifest --db master.db  # both sections
python3 tools/picauthor/art_publish.py --jsonl fixtures/catalog.seed.jsonl  # art only
```

Refusals are by name, with the release spelled out — `ART_MISSING` (no cover
row), `ART_MALFORMED` (cover hash not 64 lowercase hex, or a kind with no
name), `ART_SIZE` (a payload that is not `2*w*h` for its kind),
`ART_DIGEST_MISMATCH` (a declared digest, or an existing file of the same
name, that disagrees with the bytes). A release that is deliberately artless
must be named in `--allow-missing-art`, so its absence is a decision rather
than a manifest that quietly forgot it.

## Catalog seed (`SEED_CATALOG`, `seed-all`)

The device catalog is twenty classic albums recorded verbatim as
`fixtures/discogs/seed-<slug>.json` (see `docs/SEEDING.md` for the table
and the operator procedure). `SEED_CATALOG` in `picauthor.py` maps each
slug to its Discogs release id plus the expected artist/title the online
fetch verifies. `seed-all` seeds the directory in sorted order, so ids
are deterministic; reseeding identical fixtures exports byte-identical
JSONL (recordings match on ISRC where present, else on the release's
track position; removed tracks are pruned with orphaned works).

Mapping notes (operator detail lives in `docs/SEEDING.md`): only
audio tracklist entries are seeded (structural `type_` rows and
position-`Data` sessions are skipped); UPC is a typed UPC identifier or
a 12/13-digit Barcode; extraartists roles map writers (`writ`/`words
by`/`compos`/`lyric`, release-level union track-level, shares split as
evenly as possible), `PRODUCER` credits (the word `producer`), and
featurings (`feat` → `recording_featuring`, billed after the primary
artist); the primary release image becomes a stand-in cover asset row
linked from `release_cover` (device `art_asset` stays 0 until real art
binaries are vendored — the wire format is frozen).

## Schema (`migrations/0001_initial.sql`, `0002_cover_featuring.sql`)

`artist`, `work`, `work_right` (per-writer `share`), `recording`,
`recording_credit`, `recording_featuring` (billed after the primary
artist, 0002), `release`, `release_track`, `release_cover` (0002),
`tag`, `recording_tag`, `asset` (content-addressed by `sha256`), plus
`schema_migrations` bookkeeping. Identifiers are typed columns:
`recording.isrc`, `work.iswc`, `release.upc`, `release.discogs_release_id`
(UNIQUE — the seed upsert key; an EXTERNAL key, never a device id).
`REFERENCES` clauses document intent; SQLite leaves them unenforced unless
`PRAGMA foreign_keys=ON`, so orphans are caught by `check`, not by the DB.

Derived packer mapping (the only one — `rows_to_master`, shared by the DB
and JSONL paths): one pack track per `release_track` row (track id =
`release_track.id`); `WRITER` credits come from `work_right` writers;
`track.rights` carries the shares; `track.audio_sha256` must name a row in
`assets`.

## Integrity gates (before packing)

`check` — and therefore `pack` — refuses, naming the reason: duplicate
ISRC; a track pointing at a missing release (or recording); a tag outside
the vocabulary; rights shares not summing to 100 when rights are present;
an asset hash with no row; a featuring pointing at a missing recording; a
cover pointing at a missing release; a cover hash with no row in asset.
The packer itself re-checks the master-shaped half (duplicate ISRC, bad
tags, rights, assets) plus its own gates (malformed identifiers, unknown
credit roles, empty durations, non-increasing ids, flash budget).

## Fixture policy

`fixtures/discogs/kind-of-blue.json` is a recorded, abridged Discogs
release payload. The seeder parses artists, tracklist (positions,
`m:ss` durations, per-track ISRC/ISWC identifiers), `Written-By` /
`Producer` extra-artists (writers split 100 evenly into `work_right`;
producers into `recording_credit`), genres/styles into the tag vocabulary,
and mints deterministic fixture asset hashes. No socket opens unless
`--online` is passed.
