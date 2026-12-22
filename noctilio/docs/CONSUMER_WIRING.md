# Consumer wiring — noctilio → kin-lib (first shim: lib-mp3)

Status: **MP3 shim prepared and gated in the opt-in lane; no consumer pin added.**
The default engine build still uses vendored minimp3. Nothing here changes a
pin, tag or release record.

## 1. Real state at the time of the change

- `kin.lib-image-scope` is **done** in the brief (run record: stage 1 `lib-png`
  c84d9cb, stage 2 `lib-jpeg` 0.2.0 e923e21, stage 3 `lib-webp` e9f4f74;
  main gate 338 workspace tests, 12 C smokes, both no_std cross checks).
- `kin-lib` on `main` was clean at `e9f4f74`; `git worktree list` showed only
  the main checkout — no in-flight image-scope worktree to wait for.
- `kin.lib-consumer-wiring` is **queued**, blocker `null`, gate
  `cd /Volumes/SanDisk/KIN/FIRMWARE/kin-lib && ./scripts/gate.sh`.

## 2. Exact API facts (why the shim is possible)

Authority: `KIN-AGENTS/docs/ADR/0004-kin-lib.md:81` — "When a codec moves to
`kin-lib`, `noctilio` keeps a **thin shim** that calls the `lib-*` C ABI".
Package order: `KIN-AGENTS/docs/ADR/0007-pica-kin-lib-deep-integration.md:128`
(WP D: "noctilio shim (`lib-mp3`/`lib-wav`/`lib-flac`) ... pin `kin-lib` in
`kin-audio`").

`kin-lib/crates/lib-mp3/include/lib_mp3.h`:

| Fact | Value | Line |
|---|---|---|
| ABI revision | `LIB_MP3_ABI_VERSION 1U` | 48 |
| Caller instance | `LIB_MP3_INSTANCE_BYTES 16384U`, union aligned to `uint64_t` | 54, 73–76 |
| Read callback | `uint32_t (*)(void *user, uint8_t *dst, uint32_t capacity)` | 82 |
| Statuses | `OK=0, PARAM=1, INSTANCE=2, IO=3, STREAM=4, TRUNCATED=5, BUFFER_TOO_SMALL=6` | 91–107 |
| Info | `uint32 rate/bitrate/frames; uint16 frame_samples; uint8 channels/layer` (16 B) | 114–120 |
| Stereo | `int16 left; int16 right` (4 B) | 124–126 |
| Entry points | `lib_mp3_open` / `_read` / `_get_info` / `_close` | 139, 160, 168, 176 |

`kin-audio/noctilio/include/noctilio/noctilio_mp3.h` declares the same shapes
under noctilio names: 16 KiB instance (line 67), matching read callback
(line 84), statuses 0–5 (lines 100–120), identical info/stereo layout and the
same four calls (lines 153–196). Both decode the **same committed 17,135-byte
fixture to FNV-1a64 `0x5c13e0ea27427c1d`**:
`kin-lib/crates/lib-mp3/tests/c_link_smoke.c:26` and
`noctilio/tests/test_mp3_embedded.c:79` (fixtures sha256-identical). The facade
archive is `libkincapi.a` (`kin-lib/crates/lib-capi/Cargo.toml:19`) with the
`mp3` feature enabled by default (line 43); `kin-lib/scripts/gate.sh:28`
already proves `lib_mp3_*` links from that archive on the host.

Conclusion: the ABI is **stable** (revision 1, host link smoke green) and the
image-scope work is **landed**, so neither blocker from the original brief
applies. The remaining blocker is the **consumer pin** (§5).

## 3. What landed in this pass

- `noctilio/shim/mp3_kincapi.c` — a four-call adapter: each `noctilio_mp3_*`
  entry point delegates once to `lib_mp3_*`; compile-time assertions pin
  instance/info/stereo/callback/status equivalence. No decoder state, no
  tables, no `mp3dec_*` code, no allocator, no stdio.
- `noctilio/cmake/kincapi_symbols.cmake` — symbol-level proof: the shim object
  must refer to all four `lib_mp3_*` symbols, must contain no `mp3dec_*` and
  no allocator reference. Missing `nm`, missing object or unparseable output is
  a `FATAL_ERROR`, not a skip.
- `noctilio/CMakeLists.txt` — opt-in `NOCTILIO_KINCAPI_SHIM` (default OFF) adds
  the shim library, builds `libkincapi.a` in kin-lib's own build directory and
  registers `test_mp3_kincapi` (the **unchanged** existing golden test) plus the
  symbol check. The default `noctilio` archive still compiles
  `src/codec/mp3_embedded.c`; the existing `test_mp3_embedded`, arena-purity,
  link-all and wasm source-drift gates are untouched.
- `noctilio/CMakePresets.json` — `kincapi-shim` configure/build/test presets
  (own build directory, `NOCTILIO_KINCAPI_SHIM=ON`). The repository-root
  `host-debug` gate is unchanged.

Prepared, not landed: the shim static-library target is a build-graph seam
for the proof; it is **not installed or exported** in `noctilioConfig.cmake`,
and no consumer outside this lane switches to it. Making it a shipped target
needs the pin decision below.

## 4. Gate proof

Default (fallback) gate, from the repository root:

```
cd /Volumes/SanDisk/KIN/FIRMWARE/kin-lib && ./scripts/gate.sh
cd /Volumes/SanDisk/KIN/FIRMWARE/kin-audio && cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug
```

Opt-in shim lane:

```
cd /Volumes/SanDisk/KIN/FIRMWARE/kin-audio/noctilio
cmake --preset kincapi-shim
cmake --build --preset kincapi-shim
ctest --preset kincapi-shim
```

`test_mp3_kincapi` is the existing golden test compiled against the shim, so
the same format/golden/determinism/truncation/corrupt/guard assertions are
proved on both decoders. The symbol test proves delegation rather than a
second implementation.

Measured results (all commands exit 0):

- kin-lib gate: `cargo test --locked --workspace` through all 12 C link
  smokes; tail `lib-webp C link smoke OK`; `git status` on `main` clean at
  `e9f4f74` — no kin-lib source was changed by this pass.
- kin-audio root `host-debug`: 4/4 engines passed, noctilio 42.02 s;
  `ctest -N` on `build/host-debug` still reports **45** tests (the fallback
  lane is unchanged).
- `kincapi-shim` lane: 47/47 tests passed; `test_mp3_embedded`,
  `test_mp3_kincapi` and `test_mp3_kincapi_symbols` are tests 1–3 and all
  passed. The shim binary printed
  `decoded: frames=47232 rate=44100 channels=2 pcm_fnv1a64=0x5c13e0ea27427c1d`,
  `determinism: two decodes identical; chunk 1152 == chunk 1000` and
  `truncated: status=5 ... after frames=46080` — the same golden and named
  refusals as the fallback. The symbol check printed
  `6 undefined symbol(s); lib_mp3_open/read/get_info/close present, no mp3dec_*, no allocator`.

## 5. Blocker and owner decisions

- **Pin (open).** ADR 0005's dialect for this consumer is a
  `third_party/kin-lib` gitlink commit
  (`KIN-AGENTS/docs/ADR/0005-owned-library-pinning-versioning-linking.md:77`).
  This pass deliberately adds **no pin**: the shim resolves
  `NOCTILIO_KIN_LIB_DIR` (default `../../kin-lib`) and builds the facade from
  that source. Owner must decide the pinned commit and add the gitlink before
  any release, device image or cascade step.
- **Default decoder (open).** Switching the live device path from minimp3 to
  lib-mp3 is a separate decision: it changes a 15 KiB caller instance and the
  build's dependency on a Rust archive. Both are proved here, neither is
  switched by default.
- **Scope (open).** ADR 0007 WP D also names `lib-wav`/`lib-flac`, branchOS,
  leafOS and the website; this pass covers only the MP3 shim, per the dispatch.

Paths in this document are relative to
`/Volumes/SanDisk/KIN/FIRMWARE/kin-audio/noctilio/` unless prefixed with
`kin-lib/` (which means `/Volumes/SanDisk/KIN/FIRMWARE/kin-lib/`).
