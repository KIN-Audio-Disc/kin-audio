# kin-audio

**kin-audio is the set of small C engines that make KIN's portable music player work:**
they read songs, keep track of what plays next, and describe the catalogue those songs
come from.

It exists so the same audio code can be tested on a Mac or Linux machine, compiled into
the device firmware, and reused by a browser host — without depending on a particular
sound card or operating system.

## What you can do with it

- **Play and mix songs.** [noctilio](noctilio/README.md) loads WAV data or audio bytes,
  serves chunks to a sound card, crossfades two tracks, changes speed and pitch
  separately, shapes output with EQ and a limiter, and can draw a zoomable spectrogram.
  It also carries the Albatross transport state machine.
- **Keep a playback queue.** [weaver](weaver/README.md) is an integer-only,
  allocation-free queue: entries are 6 bytes, capacity is 64 at compile time, the
  caller-owned store is 460 bytes, and save/load uses a versioned image over a caller
  buffer. [weaver/docs/FORMAT.md](weaver/docs/FORMAT.md) is the frozen v1 wire contract.
- **Build and read catalogues.** [pica](pica/README.md) defines the v3 catalog format;
  `tools/rust` builds `picapack` (packs a master into byte-identical images) and
  `picauthor` (the JSONL master authoring path). [catalog](catalog/docs/AUTHORITY.md) owns schema, work
  rights and playlists; its host tools (`validate`, `fold`, `id3`, `ingest`,
  `project`) are the Rust `kin-catalog` workspace at
  [catalog/tools/rust](catalog/tools/rust/README.md), linking the owned sibling
  `kin-lib` rlibs (`lib-id3`, `lib-json`, `lib-sha256`, `lib-base64`, `lib-utf`,
  `lib-deflate`) by relative path. `pica`'s host tools are Rust too: SQLite and
  the Python `tools/picapack` / `tools/picauthor` tools are retired (2026-12-21).
- **Read the design before it ships.** [luscinia](luscinia/README.md) is a
  specification-only synthesizer engine at the migration commit: its source is
  preserved, but it has no CMake root and is not in the build gate.

## How it fits the KIN family

[branchOS](../branchOS) uses these engines in the device player; [leafOS](../leafOS)
consumes the queue and catalogue through pinned artefacts. Display work is in
[kin-graphics](../kin-graphics), input in [kin-motion](../kin-motion), connectivity in
[kin-wireless](../kin-wireless), and diagnostics in [kin-system](../kin-system).

## Quick start

Requires CMake 3.24 or newer, Ninja, Python 3 and Cargo (for the catalog Rust
host tools). From the repository root:

```sh
cmake --preset host-debug
cmake --build --preset host-debug
ctest --preset host-tests --output-on-failure --no-tests=error
```

Catalog host tools (Rust workspace at `catalog/tools/rust`, zero third-party
crates; depends on `../../../../kin-lib/crates/lib-*`, i.e. a sibling
`kin-lib` checkout beside `kin-audio`):

```sh
cd catalog/tools/rust
cargo test --locked
cargo run --locked -- validate ../../schema/kin-release-song-1.json \
  ../../fixtures/golden/canonical-1.json
cargo run --locked -- project ../../fixtures/golden/canonical-1.json \
  -o /tmp/master.json --loss-out /tmp/losses.txt
```

Cargo output goes under `catalog/build/rust`; the `catalog` CTest root requires
Cargo and runs `catalog-rust` (`cargo test --locked`), `catalog-rust-cli` (CLI
golden parity) and `catalog` (sibling-contract/TS drift tests).

## Proof

Those commands are the family gate, also run by
[.github/workflows/gates.yml](.github/workflows/gates.yml). The root is **not** a
superbuild: [CMakeLists.txt](CMakeLists.txt) configures and builds `noctilio`, `weaver`,
`pica` and `catalog` in their own CMake roots, then runs each engine's own CTest suite.
`luscinia` is deliberately excluded because it has no build to prove. `--no-tests=error`
fails a suite that ran nothing, and a stale engine list fails configuration.

## Repository map

- `noctilio/` — decoder, mixer, spectrogram and transport state machine, with
  `noctilio/docs/ALBATROSS.md` and `DECODER_BACKENDS.md` for the design.
- `weaver/` — queue, cursor, persistence and pica-backed loaders; its format is
  frozen in `weaver/docs/FORMAT.md`.
- `pica/` — catalog reader and deterministic packers under `pica/tools/`.
- `catalog/` — schema, work rights and playlists; `catalog/docs/AUTHORITY.md`
  names one authority per noun in the track/album/playlist model. Host tools in
  `catalog/tools/rust` (`kin-catalog`) are Rust over the owned `kin-lib` rlibs.
- `luscinia/` — specification and architecture doc only; no build target.

Each engine keeps its own CMake root, presets and build tree. A consumer pins an
engine, not this repository's revision; those pins live in the consuming projects.

## Authority and provenance

Each engine owns its format: [pica/docs/CATALOG.md](pica/docs/CATALOG.md) is the single
authority for the v2 wire and its master/seeding, art and audio-frame sections; weaver's
format document owns the save image and refusal table. Migrated from `kin-engines` at
commit `34a44cdd51ae10f39dd3c4fbb1e5a448641e6a25` (`34a44cdd`), exported from the
committed tree. Consumer pins (leafOS, branchOS, website, kin-connect) are updated
separately in those repositories.

## Licence

AGPL-3.0 for original code — see [LICENSE](LICENSE) and [NOTICE](NOTICE). Vendored
third-party components keep their own terms; in particular
`noctilio/third_party/minimp3` is CC0 1.0 Universal.
