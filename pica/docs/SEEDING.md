# SEEDING — moved to `docs/CATALOG.md` §12

This document absorbed into **`docs/CATALOG.md` §12, "The master, seeding, and
the authoring path"** — the catalog table, the ten shipped songs and their
audio, the prune, the fixture-first network rule, the rate limit, the token
discipline, the mapping rules, reseed idempotency, the determinism proof, the
pack section sizes, what is recorded but not shipped, and how to add a song.

It is kept as a pointer rather than deleted so a reference to `docs/SEEDING.md`
still resolves. It carries no numbers of its own, on purpose: the live figures
are the measurements block at the top of `docs/CATALOG.md`, and
`tools/rust/tests/test_pack.rs::committed_docs_pin_the_shipped_image` holds the
documents that do quote them to those figures.

Provenance of the move: `docs/SEEDING.md:1-382` at revision `2ee239e`, absorbed
and condensed into `docs/CATALOG.md` §12.

Nothing was authoritative here that is not authoritative there.

## The host tool is offline only (owner decision 2026-12-21, option C)

`picauthor` — the Rust binary in `pica/tools/rust` — has **no network path at
all**. The Python `--online` fetch was dropped together with SQLite when the
JSONL master became the one authoring authority, and `--online`,
`--release-id` and `--refresh` are refused by name:

```
picauthor: error: --online is gone: the host tool is offline only; the
recorded Discogs fixtures under fixtures/discogs/ are committed
```

The recorded Discogs responses under `fixtures/discogs/seed-*.json` are
committed inputs; `seed` and `seed-all` read those fixtures and nothing else.
Recording a **new** fixture is an operator step outside the host tool: fetch
`https://api.discogs.com/releases/<id>` with `curl` (token in `DISCOGS_TOKEN`
only — never in a file), verify the artist/title, and commit the response
verbatim as `fixtures/discogs/seed-<slug>.json` (`docs/CATALOG.md` §12.4,
§12.10). Only `fetch`/`run` shell out to `yt-dlp`/`ffmpeg`/`ffprobe`, and only
for the URL a fixture's `videos[]` recorded. `ffmpeg` is the decoder (arbitrary
container/codec to raw interleaved S16 PCM); the MP3 is encoded by the owned
kin-lib `mp3` engine (`mp3::encode`, `lib-mp3` 0.2.0) — no LAME sidecar.
