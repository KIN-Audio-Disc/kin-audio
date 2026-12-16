# Decoder backends — one facade, many backends

**Architecture decision record. PROPOSAL ONLY.**

> **Path note.** Unqualified paths are inside the `noctilio/` subtree of the
> `kin-engines` repository (for example, `src/codec/codec.c` is the file whose
> full repo path is noctilio/src/codec/codec.c). Paths written
> `AP510DL_TEMPLATE/...` are relative to the workspace root
> `/Volumes/SanDisk/KIN/FIRMWARE/`; that repository is a *consumer* of this one
> and is cited here only as evidence, not as a file this document changes.

## Owner decisions (2026-12-14)

Recorded by the owner as **decided, not open forks**. They change the direction
of this proposal only: no code, no dependency import, no vendored file, no wire
change and no schema change is authorised by them. Each cost/risk line prices
the decision; none of them invents a new live rule.

1. **Vendor `dr_flac`, `dr_mp3` and `dr_wav` under `third_party/` in a later,
   gated change.** Verified upstream facts: the mackron/dr_libs `LICENSE` offers
   Public Domain (Unlicense) **or** MIT-0 at the user's choice; its `README.md`
   calls these "public domain, single file audio decoding libraries";
   `dr_flac.h` is v0.13.5 and exposes `drflac_allocation_callbacks`; `dr_mp3`
   is based on minimp3; `dr_wav` is the WAV loader/writer. This **reopens the
   "no dr_libs" line at `docs/NOCTILIO_ARCHITECTURE.md:10` for codec libraries
   only** — every DSP primitive stays in-house. dr_flac is **not** claimed to be
   heap-free: its allocation-callback model needs an audit against our no-heap
   / no-stdio device rule before an adapter can land.
   *Cost/risk:* three single-file headers plus provenance records; a failed
   heap/stdio audit blocks the FLAC adapter, not the repository.
2. **`third_party/README.md` is the vendoring authority.** It already records
   upstream URL, exact commit, per-file sha256, an unmodified upstream FILE
   plus at most one documented build-configuration TU, no header in the public
   surface, no transitive dependency and the licence rationale for minimp3.
   The three dr_* rows in §7 are a *plan* to extend that file when
   implementation starts; this change creates no `third_party/` file.
   *Cost/risk:* hashes and licence text are cheap to write but must be checked
   against the bytes at import time; a wrong hash is a false provenance claim.
3. **Reclaiming `g_noc` headroom is accepted as necessary work.**
   `noc_engine_t g_noc` is defined at `src/core/engine.c:27`; it is 57,752 B of
   `.bss` (98% of static RAM) and the cheapest source of further headroom at
   `docs/NOCTILIO_ARCHITECTURE.md:270-283`, against 17,460 B measured at
   `docs/NOCTILIO_ARCHITECTURE.md:240-262`. Goal, not implementation: free
   roughly 20 KiB without behaviour change, gated by the existing combined
   256 KiB RAM gate.
   *Cost/risk:* engine-state restructuring can change behaviour; the gate is
   the arbiter, and no particular restructuring is decided here.
4. **libfoxenflac (astoeckel) is a design reference only, never vendored.** Its
   licence is LGPL-2.1-or-later, incompatible with noctilio's proprietary
   licence for code copying. Its state-machine / arbitrary-buffer / no-seek
   design is useful to study; its upstream `fx_flac_size` (external file
   src/foxen-flac.c:1797-1815, not present in this repository) is fixed state
   plus max_channels × max_block_size × 4 bytes — about 40 KiB for subset
   stereo 48 kHz, far beyond the measured headroom. Nobody should re-propose
   it as a vendored dependency or copy its code.
   *Cost/risk:* a re-proposal wastes review; the footprint alone would not fit.
5. **Later convergence with the shipped image.** The template's separate
   dr_mp3 playback path (`AP510DL_TEMPLATE/src/audio_player.c:27-28,52,286,514-575`,
   in an image that does not compile noctilio per
   `AP510DL_TEMPLATE/src/creative_guest.h:186-188`) is to be replaced by the one
   facade in a later, separately gated change. It is **not** done here.
   *Cost/risk:* a coordinated consumer release with its own gate; until then
   two MP3 paths still exist, exactly as §2.3 records.

## 1. Status

**Proposed, not implemented.** This ADR records a design settled in-session; it
authorises **no** code change, no wire change and no schema change. Every
interface, registry and backend below is described in the future/proposed
voice. No file other than this ADR was created or modified to record the
decision. The owner decisions above settle forks 1 and 3 of §6; forks 2 and 4
remain open. Implementation has not started and no file was vendored by this
change.

## 2. Context — three decoder islands

### 2.1 The generic noctilio decoder

`src/codec/codec.c:43-77` defines one private `struct noctilio_codec_ctx`: a
`FILE *`, type/rate/channel/cursor fields, a caller-owned read callback plus
`user`, a 2,048-byte (`NOC_CODEC_STAGING_BYTES`, line 43) staging array, a
`source` flag (lines 64-70) and an `is_decoder` flag. Lines 74-77 assert that
this struct fits and aligns inside the public instance. The source-backed entry
point takes a **caller-owned 4096-byte instance** (`noctilio_codec_instance_t`,
`include/noctilio/noctilio_codec.h:52-74`; the read-callback contract is at
lines 35-53; the open contract at lines 76-94). `noctilio_decode_open_source()`
initialises that storage in place with no `calloc` and no `fopen`
(`src/codec/codec.c:481-491`).

Only WAV S16 is reachable: the header promises "WAV S16 PCM is the ONLY codec
reachable here" (`include/noctilio/noctilio_codec.h:84-88`), and the path-based
opener explicitly refuses MP3, FLAC and Opus with
`NOCTILIO_ERR_NOT_IMPLEMENTED` (`src/codec/codec.c:438-441`). A byte-source
context has no seek: `noctilio_decode_seek()` returns
`NOCTILIO_ERR_NOT_IMPLEMENTED` for it (`src/codec/codec.c:607-613`).

**No AIFF decoder exists.** Verified by bounded search: no occurrence of
`aiff` (case-insensitive) in `noctilio/src`, `noctilio/include`,
`noctilio/tests` or `noctilio/docs` **excluding this ADR itself**, and no AIFF
member in the codec enums (`include/noctilio/noctilio_types.h`). This is an
absence finding, not a citation to a file.

### 2.2 The embedded MP3 decoder

`src/codec/mp3_embedded.c:41-48,52-63,66-118` is a separate translation unit:
it `#include`s the vendored minimp3 (CC0) implementation directly at line 51
(provenance at header lines 22-28), uses a 4 KiB compressed-byte stage and a
one-frame PCM scratch (lines 55-62), and pins the private struct into the
public 16,384-byte blob with two `_Static_assert`s (lines 112-118). The public
header `include/noctilio/noctilio_mp3.h:3-30` states the device path has no
file, no `FILE *`, no stdio and no heap; the instance union is at lines 67-77,
the read callback at 83-97, and the **separate** status enum
(`noctilio_mp3_status_t`) at lines 103-120. Output is interleaved S16 stereo
frames (header lines 3-17; `noctilio_mp3_read()` signature at
`mp3_embedded.c:363-365`; mono is upmixed in place at lines 250-258).
Instance cost is measured in the header at lines 53-66 (15,456 B struct in a
16,384 B blob); the *stack* cost is a ~17.7 KiB scratch frame inside one
`noctilio_mp3_read()` call (header lines 63-66).

### 2.3 Shipped device playback does not compile noctilio

The device image explicitly says "This image does NOT compile noctilio"
(`AP510DL_TEMPLATE/src/creative_guest.h:186-188`). Its player pulls in dr_mp3
(`AP510DL_TEMPLATE/src/audio_player.c:27-28`), holds a `drmp3` instance
(line 52), initialises it with asset read/seek/tell callbacks (line 286), and
drives I2S from `drmp3_read_pcm_frames_s16()` in `audio_player_task()`
(lines 514-575; stereo upmix and S16→F32→S16 conversion at lines 530-566).

Consequence: **two MP3 decoders** (minimp3 here, dr_mp3 in the template),
**two status vocabularies** (`noctilio_err_t` /
`noctilio_mp3_status_t` here versus `audio_player_status_t` there), and
**two stereo-normalisation paths** (`mp3_embedded.c:250-258` versus
`audio_player.c:530-539`).

There is **no vtable, no backend registry and no data-source object in
noctilio today**. Verified by bounded search: `vtable`, `registry` and
`data_source` have zero hits under `noctilio/include` and `noctilio/src`.

### 2.4 Reference only: miniaudio 0.11.26

miniaudio is **a reference design, not vendored here**. In the upstream header
(0.11.26 per `MA_VERSION_MAJOR/MINOR/REVISION`, `miniaudio.h:3748-3750`):

- `ma_decoder` is a `ma_data_source_base` wrapper holding a
  `ma_data_source *pBackend` and its `pBackendVTable`
  (`miniaudio.h:10012-10018`); the backend vtable is
  `ma_decoding_backend_vtable` (lines 9968-9978).
- Only `onInit` and `onUninit` are mandatory; the file/memory init variants are
  optional (manual section 8.1, `miniaudio.h:2618-2628`).
- `onInit` emits a `ma_data_source **ppBackend`; a data source implements
  read, seek, get-data-format, get-cursor and get-length
  (`miniaudio.h:5840-5849`, 941-1017).
- `ma_decoder_config` carries `ppCustomBackendVTables` /
  `customBackendCount` / `encodingFormat` (lines 10005-10010); array order
  defines priority (manual lines 2651-2653; code line 63389). Custom vtables
  are tried **before** built-ins (code lines 66523-66527), and an explicit
  `encodingFormat` hint is tried first (manual lines 2576-2585).
- Failure to find a backend is `MA_NO_BACKEND` (line 4257). Trial and error
  seeks the stream back to the start after a failed vtable
  (code lines 63396-63402 and 66514-66516); that is unusable for a
  forward-only device stream.

Sources are listed in §10; no excerpt above is invented.

## 3. Decision (proposed)

1. **One vtable.** Add a proposed `noctilio_codec_backend` vtable to
   `include/noctilio/noctilio_codec.h`: mandatory `init`/`uninit`; data-source
   ops `read`, `format`, `cursor`, `length`; `seek` present **only** where a
   backend supports it and otherwise an explicitly named refusal, never a
   silent no-op. This mirrors miniaudio's split without copying its allocator
   or trial loop.
2. **One facade.** A single proposed open/read/close facade replaces the
   separate generic open/read/close family and the separate `noctilio_mp3_*`
   family at the call site. Backends remain private; no vendor type crosses the
   header, as is already the rule in `noctilio_mp3.h:22-28`.
3. **Generated registry.** A compile-time, priority-ordered registry is
   **generated** from one capability authority — the *planned* capability
   schema named `device-audio-caps-1.json` (it does not exist today; the
   repo-level catalog/schema/ directory currently holds only three other
   schemas). It is not
   hand-written and has no runtime discovery.
4. **Backends (each proposed) — adapters, not in-house codecs.** `pcm`: one
   core, with WAV and AIFF as container parsers rather than separate decoders;
   a proposed `dr_wav` adapter supplies WAV parsing. `mp3`: an adapter over the
   existing `noctilio_mp3_*` minimp3 wrapper — **no second active decoder**;
   vendored `dr_mp3` belongs to decision 5's later convergence, replacing the
   template path rather than joining it. `flac`: a proposed adapter over a
   vendored `dr_flac` (owner decisions 1–2), subject to the no-heap/no-stdio
   audit — **no in-house-written FLAC decoder is proposed**. `alac`, `opus`:
   each bounded and added only behind an explicit gate and its own
   golden/negative-control tests.
5. **No lifetime or layout change is implied by this ADR** until the owner
   forks in §6 are resolved and a separate implementation change is approved.

## 4. Selection rule (proposed)

Select the backend from the **probe-derived format hint** before opening.
There is no miniaudio-style trial-and-error and no "first backend that opens".
A missing backend returns the existing named error vocabulary in
`include/noctilio/noctilio_types.h:178-203` (`NOCTILIO_ERR_CODEC`,
`NOCTILIO_ERR_NOT_IMPLEMENTED`, `NOCTILIO_ERR_IO`, and friends; new codes are
appended, never inserted — lines 196-201). It never answers with silence and
never falls back to a transcode.

Reason: a device-pull stream cannot rewind. miniaudio's failed-backend path
seeks back to frame 0 (`miniaudio.h:63396-63402`, 66514-66516; see §10), and a
source-backed noctilio decoder is forward-only with seek refused by name
(`src/codec/codec.c:607-613`). Probe once, choose once, decode forward.

## 5. Constraints that forbid a literal miniaudio port

- **Fixed instances.** Both paths assert fit and alignment into caller-owned
  blobs: `src/codec/codec.c:74-77` (4 KiB generic),
  `src/codec/mp3_embedded.c:110-118` (16 KiB MP3). A backend cannot allocate
  an arbitrary `ma_decoder` at init.
- **No heap/stdio on device paths.** Generic source decode is initialised
  directly in the instance with no `calloc`/`fopen` (`src/codec/codec.c:481-491`);
  the MP3 path advertises no stdio and no heap at
  `src/codec/mp3_embedded.c:3-8`. The file/path decoder's `FILE *` remains
  host-only.
- **Stack.** `noctilio_mp3_read()` descends into a ~17.7 KiB minimp3 scratch
  frame (`include/noctilio/noctilio_mp3.h:63-66`); a nested backend stack must
  be budgeted, not assumed free.
- **RAM.** 256 KiB shared SRAM = 262,144 B; measured static 59,028 B plus
  buffers 185,656 B = 244,684 B, leaving **17,460 B** headroom
  (`docs/NOCTILIO_ARCHITECTURE.md:230-262`). `g_noc` is 57,752 B of `.bss` and
  is named as the cheapest source of further headroom (lines 277-283).
- **Fixed output contract.** Interleaved stereo F32 internally, S16 only at
  boundaries (`docs/NOCTILIO_ARCHITECTURE.md:20-25`;
  `include/noctilio/noctilio_types.h:28-45`), and `noctilio_config_t` carries
  only `sample_rate`, `buffer_frames` and `max_tracks`
  (`include/noctilio/noctilio_types.h:151-155`). The vtable does not add
  per-stream output configuration.
- **Web build.** Both codec translation units are excluded from wasm
  (`scripts/build-noctilio-wasm.mjs:64-76`), the exclusion set is enforced by
  the source-drift check (lines 287-306), and the linked module is parsed for a
  zero-import section (lines 308-314, 329-337). Any new backend TU must obey
  the same rule or be explicitly added to that list by a separate change.

## 6. Owner forks — 1 and 3 RESOLVED, 2 and 4 OPEN

The owner decisions above settle forks 1 and 3. Their original wording is kept
below as a record of what was decided, not as an open question. Forks 2 and 4
remain open and need owner input before any implementation.

1. **FLAC implementation route — RESOLVED by owner decisions 1 and 2.**
   Original fork: `docs/NOCTILIO_ARCHITECTURE.md:10` says "no CMSIS-DSP, no
   dr_libs, no rubberband, no Accelerate/vDSP"; a dr_flac backend therefore
   required explicitly reopening that ADR, with an in-house bounded decoder as
   the alternative. Decided: vendor dr_flac as a codec library — reopening that
   line for codecs only — with the no-heap/no-stdio audit as the gate.
2. **Wire/schema surface — OPEN.** Non-MP3 playback needs an owner decision on a
   schema/wire enum change, including the pica format bump and the resulting
   pin cascade. Cost: coordinated consumer releases; not a doc-only change.
3. **RAM trade — RESOLVED by owner decision 3.** Original fork: every new
   backend instance competes with only 17,460 B of measured headroom (§5), with
   `g_noc` the cheapest source of more; the trade was restructuring engine
   state versus dropping a planned backend. Decided: free roughly 20 KiB from
   `g_noc` without behaviour change, gated by the existing combined 256 KiB RAM
   gate; no specific implementation is chosen here.
4. **Output configurability — OPEN.** Config-driven output format/rate/dither
   would be a separate change from the vtable; this proposal keeps the F32/S16
   and config contract fixed.

## 7. Vendoring and verification requirements (plan, not executed)

`third_party/README.md` is the vendoring authority. The table below is the
planned implementation-plan row set for the three codec headers. **Nothing in
this table has been done by this document-only change:** no header, `LICENSE`,
build TU, CMake entry or test was added, and no code has started.

| planned row | upstream | licence to record | adapter intent | status |
|---|---|---|---|---|
| `dr_flac` | mackron/dr_libs, `dr_flac.h` v0.13.5 | Public Domain (Unlicense) or MIT-0 | proposed `flac` adapter, after the allocation-callback audit | planned, not vendored |
| `dr_mp3` | mackron/dr_libs, `dr_mp3.h` (minimp3-based) | same choice | only decision 5's later convergence; never a second active noctilio MP3 backend | planned, not vendored |
| `dr_wav` | mackron/dr_libs, `dr_wav.h` (WAV loader/writer) | same choice | proposed WAV parser behind the `pcm` core | planned, not vendored |

When implementation starts, each imported file gets an entry in
`third_party/README.md` with the upstream URL, the exact commit, a per-file
sha256 and the licence text copied unmodified. Import is the unmodified
upstream FILE plus, at most, one documented build-configuration TU; no header
from the tree enters `include/noctilio/`, and no transitive dependency is
introduced. These restate the existing authority, not new rules.

Before an adapter is accepted, each of `dr_flac`, `dr_mp3` and `dr_wav` gets its
own no-heap **and** no-stdio audit: `drflac_allocation_callbacks` and the
equivalent callback models must be shown to stay inside the caller-owned
instance and never reach malloc/free or FILE APIs on device/wasm paths. An
audit that cannot be shown refuses the adapter; dr_flac is not presumed
heap-free.

Each backend needs a golden test **and** a negative-control test. The existing
host gates to run for the future change are the no-allocation gate
(`tests/CMakeLists.txt:118-134`), MVE compile (`tests/CMakeLists.txt:157-170`)
and MVE/QEMU bit-exact runtime parity (`tests/CMakeLists.txt:172-199`),
link-all-sources (`tests/CMakeLists.txt:244-268`), and the combined 256 KiB RAM
budget `test_size_budget` (`tests/CMakeLists.txt:270-302`). These are
requirements on that future change; **this ADR-only edit runs none of them.**

## 8. What this forbids

- A second status vocabulary (all failures use `noctilio_err_t`).
- A second MP3 decoder; `mp3` wraps `noctilio_mp3_*` only.
- A hidden transcode or a silent substitution for an unsupported format.
- Trial-and-error backend probing or "first backend that opens".
- Heap or stdio on device/wasm source paths.
- Adding any backend without a golden test **and** a negative-control test.

## 9. Verification plan (for a future implementation, not run here)

Each new backend must be covered by the existing `noctilio` host gates:

```
cd /Volumes/SanDisk/KIN/FIRMWARE/kin-engines
cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug
```

- No-allocation gate: `tests/CMakeLists.txt:118-134`.
- MVE compile gate and MVE/QEMU bit-exact runtime parity:
  `tests/CMakeLists.txt:157-170` and `tests/CMakeLists.txt:172-199`.
- Link-all-sources gate (every new TU must be listed):
  `tests/CMakeLists.txt:244-268`.
- Combined 256 KiB RAM budget `test_size_budget`:
  `tests/CMakeLists.txt:270-302`, with the measurement and headroom explained
  at `docs/NOCTILIO_ARCHITECTURE.md:240-262`.
- Host↔device **differential byte identity** against the existing golden
  fixture for every backend, plus a negative-control refusal per backend.

**This document-only change runs none of those gates.** It changes no source,
no CMake file and no test.

## 10. References

- miniaudio manual: <https://miniaud.io/docs/manual/> (custom decoders, data
  sources and `encodingFormat`; version identifiers in the header above).
- miniaudio custom decoder example:
  <https://github.com/mackron/miniaudio/blob/master/examples/custom_decoder.c>
  (vtable construction and array-order priority).
- miniaudio single header:
  <https://raw.githubusercontent.com/mackron/miniaudio/master/miniaudio.h>
  (0.11.26 snapshot consulted for the line markers cited in §2.4 and §4;
  upstream `master` may drift after this ADR).

External facts used by the owner decisions above (fetched 2026-12-14; upstream
`master` can drift, so re-check the bytes at vendoring time):

- dr_libs licence alternatives (Unlicense, then MIT No Attribution):
  <https://raw.githubusercontent.com/mackron/dr_libs/master/LICENSE>.
- dr_libs README headline and its dr_flac / dr_mp3 / dr_wav table:
  <https://github.com/mackron/dr_libs/blob/master/README.md>.
- dr_flac v0.13.5 and `drflac_allocation_callbacks`:
  <https://raw.githubusercontent.com/mackron/dr_libs/master/dr_flac.h>
  (header line 3, callback struct at line 225, open API at line 761).
- libfoxenflac licence (LGPL 2.1 or later):
  <https://raw.githubusercontent.com/astoeckel/libfoxenflac/master/LICENSE>
  and the licence section of its README.
- libfoxenflac `fx_flac_size`:
  <https://raw.githubusercontent.com/astoeckel/libfoxenflac/master/src/foxen-flac.c>
  lines 1797-1815 (fixed structs plus one `sizeof(int32_t) * max_block_size`
  term per channel).

miniaudio and libfoxenflac are cited as design references only; neither is
**vendored** in this repository, and no code, licence or type from either is
proposed for import. The dr_* libraries are the sole proposed imports, and
none has been imported by this change.
