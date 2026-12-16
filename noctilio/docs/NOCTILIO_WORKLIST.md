# noctilio — worklist (from the 2026-10-21 audit)

Every item below came out of the six-lens audit and the numbers pass. The rule
for this list: an item is closed only when a **gate** proves it, not when a
comment says it. Items marked **deferred** are deferred by owner decision, with
the reason recorded.

Legend: **P0** = honesty/correctness, cheap · **P1** = prove something already
claimed · **P2** = capability that closes a stated gap · **P3** = needs a
decision first.

---

## P0 — the repository should stop lying to itself

### 0.1 Delete or register the orphan test
`tests/test_gain.c` — 147 lines, 19 assertions, **not registered** in
`tests/CMakeLists.txt`. It is never compiled, never run, and inflates the
assertion count. Its content was merged into `test_dsp_primitives`.
**Close:** delete the file, or register it and remove the duplicate coverage.

### 0.2 Fix doc drift inside live test files
`tests/test_tape.c:12` still asserts "Independent pitch shift is NOT
implemented (NOT_IMPLEMENTED)" — false since Phase 7. `tests/test_spectro_differential.c:6-8`
still describes the column kernel as "two separately written copies (audit D2)"
— false since Phase 5b.
**Close:** the comments match the code, and a grep for `NOT_IMPLEMENTED` in
tests finds only tests that are *about* refusing.

### 0.3 Accuracy claim vs gate
The retired changelog claimed pitch accuracy "within 0.5%" (the old claim is
still visible in `git log -S'within 0.5%'`); `tests/test_track_pitch.c`
asserts `< 0.02`; measured is **−0.46%** for +7 semitones. The claim is 25×
looser than the gate, so a real regression ships green.
**Close:** tighten the assertion to 0.01 and correct the changelog to the
measured value. If 0.01 does not hold, the tuning is what needs work, not the
threshold.

### 0.4 A commit that could not link
`spectro_column.c` was absent from `CMakeLists.txt` at `3c0daec^` and `3c0daec`
(undefined `_noctilio_spectro_push`), fixed one commit later in `3ad8a91`.
**Close:** a `link-all` gate — a target (or a `foreach` over `src/**/*.c`) that
compiles and links every source file, so a file added to the tree but not to
the build fails immediately instead of shipping. This is the cheapest gate in
the repository and it would have caught a real defect.

### 0.5 The footprint gate cannot see `.rodata` or `.bss`
`noctilio_spectro_footprint` sums **seven configured buffers**. There is no
`size` or `.map` target anywhere in `CMakeLists.txt`, so a new static lookup
table would be invisible to the 190 KiB budget.
**Close:** add a `size`-based reporting target (host and, when the toolchain is
present, `arm-none-eabi-size` on the device build) and assert the *total*
rather than seven hand-listed parts. The existing seven-part breakdown stays as
the explanation, not as the budget.

**Closed 2026-10 — and the audit's finding was worse than stated.** The
`size` target landed, and measuring both halves side by side showed the hole
the audit had only suspected: static RAM (at the time, 66,612 B) and the
configured buffers (185,656 B) were each gated against their *own* 190 KiB, and
their **sum (252,268 B = 246.4 KB) was over budget all along**. Owner decision: the budget
is **256 KiB = 262,144 B**, defined once in `tests/noc_budget.cmake` and read
by both gates; the **combined** assertion is the gate, with the halves printed
separately and headroom reported (**17,460 B** after P1.2 deleted the 7,584 B
voice singleton; it was 9,876 B before). `.text` (22,433 B) is
flash and is printed but not charged. The number to attack if it tightens:
`g_noc`, 57,752 B of `.bss` on its own — per-track state, and it never held
voice fields.

### 0.6 The bench gate is in the wrong lane
`spectro_bench_gate` is timing-normalised but costs ~107 s and has failed once
inside a fully parallel run. `tools/spectro_bench.c:274-279` deliberately does
**not** gate absolute `realtime_load`, so there is no gate on real-time headroom
at all.
**Close:** mark the bench gate as a serial/resource-locked test, and add a
headroom assertion with a wide band (it is the number that actually matters on
device) so a 3× slowdown cannot pass unnoticed.

### 0.7 Mixed-build numbers in the docs
1.359 (the pyramid/finest-tier ratio) is a **Debug** figure quoted beside
**Release** milliseconds; the footprint table is labelled Debug though the bytes
are backend-independent. The "4/3" is not decode/render as the changelog
implies — it is pyramid cost over finest-tier cost.
**Close:** every number in the ADR and changelog carries its build type, and
the 4/3 entry is re-described correctly (Release measures **1.39**).

### 0.8 The ADR is stale in three places
`NOCTILIO_ARCHITECTURE.md` still says "Independent pitch shift is NOT
implemented" and lists "Phase 2: implement `src/spectro/*.c`" as an open item;
its two memory tables disagree with each other (1056.5/2048.9 KB vs
1274.2/2459.6 KB for the same configs); the tiles header still carries a
duplicate of the ADR strategy essay.
**Close:** one memory table, numbers from the measured `footprint()` output,
and the open-items list reflects the 15 phase commits.

---

## P1 — prove what is already claimed

**Status 2026-10-23: 1.1, 1.3, 1.5, 1.6, 1.7 gated; 1.2 closed (deleted, not
wired); 1.4 documented + tightened. Two defects were found by the gates and
have since been FIXED, with the gates now asserting them (see
`NOCTILIO_ARCHITECTURE.md` → *Defects found by the 2026-10 P1 gates*: the
init-on-inited leak and the MVE channel scramble).**

### 1.1 Two crossfade curves are never tested
`EQUAL_POWER` and `EXPONENTIAL` exist (`src/core/crossfade.c:26-32`) and no
test ever selects them; only `LINEAR` has audio coverage.
**Close:** a test per curve asserting monotonic progress, unity-ish gain at the
midpoint (equal-power sums to 0 dB within tolerance), completion, and demotion
of the from-track.

**Closed 2026-10 — `test_crossfade_curves`.** Both curves are selected through
`noctilio_process` with DC sources, so the measured output *is* the curve gain.
Measured at p = 0.5 exactly (1536/3072 frames): EQUAL_POWER g = √0.5 each side,
g₀²+g₁² = 0.999999979 (constant power, and the amplitude sum is √2 = +3.01 dB —
not unity, which the test asserts); EXPONENTIAL g₀ = 0.25, g₁ = √0.5 = 0.7071,
sum 0.9571 — it dips below unity and the test says so instead of demanding a
unity sum it does not have. Max |measured − analytic| over the whole approach:
3.0e-08, asserted at 1e-6. Completion demotes the from-track after exactly 24
calls; abort leaves the to-track PLAYING and rendering at unity.

### 1.2 The voice subsystem is reachable but unwired
~~32 voices, 5-state envelope, 6 waveforms.~~ `src/core/voice.h` states
`noctilio_process` never reads voice state; `voice.c:34,44` hardcodes 48 kHz
against a configurable engine rate.
**Close:** decide and record — wire it into the render path with a rate from the
config, or delete it. Half-alive is the worst state: it costs maintenance and
tests nothing.

**Closed 2026-10-23 — deleted, not wired.** The framing above was wrong and is
corrected here rather than quietly closed. There were **no waveforms and no
5-state envelope**: `noctilio_waveform_t` was declared and read by nothing, `layers[].data` was read by nothing, `_coeff` was written and consumed nowhere, `_level` never advanced past note-on, and `NOCTILIO_VOICE_DECAY`/`NOCTILIO_VOICE_SUSTAIN` appear only in the enum — 3 reachable states, not 5. `src/core/voice.c` was allocation and bookkeeping only: no oscillator, no phase accumulator, no wavetable, no sample read, no per-sample envelope advance anywhere in the tree. There was no synthesis code to wire, so "wire it" meant *write a synthesizer*, which is a new engine and not this item. Deleted instead: `src/core/voice.{c,h}` (360 LOC), `tests/test_voice.c` + `tests/test_voice_unwired.c` (329 LOC), and the now-referentless public knob `NOCTILIO_MAX_VOICES` / `config.max_voices` (a constant and a config field nothing in `src/` read; nine tests and three Swift call sites merely wrote it). **`test_voice_unwired` is removed with the subsystem, and that removal is the record that the contract changed** — the gate pinned a state (voices allocated, mix byte-identical) that can no longer exist. RAM: `g_voice` was 7,584 B of `.bss`, so device headroom goes 9,876 B → 17,460 B. A V2 synthesizer is a separate engine (`luscinia/`); nothing was moved there. Suite: 33/33 → 31/31 (`host-debug`, `host-sse`), and the tools lane 34 → 32.

### 1.3 No render coverage at 192 kHz
EQ and limiter are exercised at 192 k; the render path, resampler and
spectrogram are not.
**Close:** one end-to-end render test at 192 kHz asserting the same invariants
as 48 kHz (length, no NaN/Inf, bounded gain), plus a spectrogram push at 96 kHz.

**Closed 2026-10 — `test_render_192k`.** 192 kHz render: 16,384 frames, exact
frame count and source cursor, no NaN/Inf, |x| ≤ 1, sample-accurate against the
analytic tone within the same 0.02 band the 48 kHz test uses, peak 0.5000. The
spectrogram accepts 192 kHz **and** 96 kHz: push → tile comes back, tone on
bin 32 (value 228). No failures.

### 1.4 SIMD equivalence is bounded, not exact — say so, or make it exact
`test_simd_parity` allows abs `1e-6` for f32 and ±1 LSB for s16, and in the
scalar preset it compares scalar to itself.
**Close:** either document the bound as the contract in the ADR (and keep the
test), or tighten where exactness is achievable. Do not leave a reader guessing
which backends are bit-exact for which kernels.

**Closed 2026-10 — both.** The per-kernel, per-backend contract is in
`NOCTILIO_ARCHITECTURE.md` → *SIMD equivalence*; `test_simd_parity` now asserts
EXACTNESS (value equality) for `gain`, `gain_ramp`, `pan`, `balance`,
`s16_to_f32` and `f32_to_s16`, and keeps a stated bound only where it is
structural: `mix` on NEON/MVE, where the shim uses a fused multiply-add
(measured 1.19e-07, bound 1e-6). Every kernel prints its measured worst
deviation. Two findings: the original `mix` gains were all powers of two, so the
case could not distinguish a fused multiply-add from two roundings
(non-representable gains added); and the shim's comment claiming the scalar tail
rounds like the vector path was false — the tail truncated, so the same audio
encoded to different bytes per preset. That second one is now fixed by making
the conversion one rule for every path, which is why `f32_to_s16` can be held to
bit-equality instead of ±1 LSB.

### 1.5 Engine re-initialisation is unverified
`g_noc` is a single global; `noctilio_init` on an already-initialised engine,
and `shutdown`/`init` cycles, are untested.
**Close:** a test that inits, shuts down, re-inits and renders identically
twice. Cheap, and it is the kind of thing a host app does on every project load.

**Closed 2026-10 — `test_reinit`, with a real defect found and since fixed.**
Three shutdown→init cycles render byte-identically, and a render while shut
down is `ERR_STATE` without corrupting the next init (ASan-clean). The pass
also found that **init on an already initialised engine leaked**:
`noctilio_init` memset `g_noc` without calling shutdown, abandoning four heap
scratch buffers and every open codec handle. **Fixed** — `noctilio_init` now
performs an implicit `noctilio_shutdown()` first (contract documented on the
declaration in `noctilio_playback.h`; a rejected config still leaves a running
engine untouched), and `test_reinit` asserts it: the codecs the old engine had
open are closed by the re-init (counted through `/dev/fd`, so the assertion
holds without a leak checker), the engine comes back with all four buffers and
no codec, the render stays byte-identical, and a rejected init disturbs
nothing. The test frees nothing, so the old behaviour would now be a hard
LSan failure in the ASan presets.

### 1.6 Allocation-free render path is enforced only by review
The claim is documented in `src/noctilio_internal.h` ("No heap here and none on
the render path") and verified by grepping today.
**Close:** a build option that links a counting allocator (or an `LD_PRELOAD`
style hook on host) and a test that renders N frames asserting zero allocations
after init. This turns a comment into a gate.

**Closed 2026-10 — `test_no_alloc`.** Mechanism: a strong `malloc`/`calloc`/
`realloc`/`free` override in the test binary forwarding to
`malloc_zone_*` on the default zone (Apple) or `__libc_*` (glibc) — the library
is static, so its calls resolve to these at link time. That works in ASan
builds too, which matters: Darwin's ASan does **not** install
`__sanitizer_install_malloc_and_free_hooks` (returns 0), and an interposed
malloc would be shadowed by the sanitizer, so the test first PROVES the hook is
live (init must show a non-zero count — it shows 4) and that a deliberate
`malloc(16)` is counted, before asserting zero. Measured zero allocations
across: a plain render, a per-track-pitch render (vocoder created lazily), a
bus-speed-2.0 render (resampler staging), and a spectrogram push + tile copy.
Skips (exit 77) where no mechanism exists rather than passing vacuously.

### 1.7 MVE has no runtime coverage
Compile gate only (`tests/test_mve_compile.cmake`), no QEMU, so the MVE backend
has never executed.
**Close:** a QEMU runner in the same test (skip cleanly when QEMU is absent),
asserting the same parity vectors as SSE/NEON.

**Closed 2026-10 — `test_mve_qemu` (and it found a defect on the first run,
now fixed).** A
freestanding Cortex-M55 image (no newlib: own vector table, reset handler,
memcpy/memset, sinf/cosf, semihosting output) of the MVE backend plus
symbol-renamed scalar-reference copies, run on `qemu-system-arm -M mps3-an547`.
Skips cleanly when arm-gcc or qemu is missing. Result: `gain`, `gain_ramp`,
`pan`, `balance` bit-exact; `mix` bounded 1.19e-07; **`s16_to_f32` and
`f32_to_s16` deinterleaved the stereo layout** (`VMOVLB`/`VMOVLT` take the
bottom/top half of each *element pair*, not of the *vector*): the device build
would have scrambled L/R PCM. Reported then as `MVE_QEMU_KNOWN_DEFECT`; **now
fixed** in `src/platform/shim_mve.h` with `VLDRH.S32`/`VSTRH.S32` (contiguous
halfword load/store — MVE has no lane permute to undo a deinterleave), and the
gate asserts bit-equality plus the element order in both directions, on 4
frames (vector body) and 6 frames (vector plus scalar tail). Still worth a
hardware confirmation run, but the gate no longer permits a silent
deinterleave: the old sequences fail it.

---

## P2 — capability that closes a stated gap

### 2.1 LUFS and true-peak
Not implemented, and it is the one measurement a mastering-adjacent product
cannot fake. BS.1770 K-weighting is two biquads — which this engine already
has, tested — plus gated integration. True peak needs 4× oversampling (the
resampler exists).
**Close:** `noctilio_meter_lufs_*` and `noctilio_meter_true_peak_*` with a
conformance test against known EBU R128 vectors.

### 2.2 Metadata: WAV `LIST/INFO` and `smpl`
Title/artist/album are never parsed (`codec.c:240-245` sets only stream
fields); loop points do not exist. Both live in RIFF chunks — no third-party
library needed, unlike the compressed formats.
**Close:** parse `LIST/INFO` into a fixed-size, no-heap metadata struct, and
expose loop points from `smpl`. Both are small and self-contained.

### 2.3 Gapless playback
Requires a design decision (pre-roll decode into the tape buffer vs a second
track). Not started.
**Close:** an ADR decision, then a test asserting no silence and no click across
a track boundary.

### 2.4 Restore the app-logic tests Phase 6 deleted
Phase 6 removed the Swift `SelfTest` app-logic coverage (1,154 → 133 LOC): WAV
upmix/reject, envelope mip, `TimelineModel` maths, offscreen render. It was
deleted, not relocated.
**Close:** those checks live somewhere — either in the Swift self-test or, better
for portability, as C-side tests of the same invariants.

---

## P3 — deferred, with the reason recorded

| Item | Why it is deferred |
|---|---|
| **MP3 decode** | Needs a library decision (minimp3 / helix / vendor). Same class as Opus and FLAC, which the owner deferred. Currently: detect, then refuse honestly. |
| **Opus decode / encode** | Deferred by owner: requires a licensing and dependency decision. |
| **FLAC decode** | Deferred by owner: same. |
| **64×128 device tile geometry** | Blocked on GUI work that has not started. The measurement (Phase 9) proved it is *required* for the budget; it cannot be implemented before the UI shape is known. |
| **Tempo / BPM** | `noctilio_types.h:167` has a `bpm` field with **zero writers**. Decide: delete the field (honest) or build an estimator (feature). Do not ship a knob nothing turns. |
| **Pro-tier 192 kHz NCO/DMA recalc** | Platform-side; belongs with the device bring-up, not the library. |

---

## Order of execution

1. **P0.1–P0.8** in one pass — they are all "make the repo honest" and mostly
   delete/annotate work. Nothing here needs a design decision.
2. **P1.5, P1.6, P1.1** — cheap gates that catch the failure classes we have
   actually hit (re-init, allocation creep, untested curves).
3. **P1.2** — *done (deleted, not wired)* — the voice decision, because it was
   either −689 LOC or +1 subsystem.
4. **P1.3, P1.4, P1.7** — coverage breadth.
5. **P2** — capability, in the order 2.2 (metadata, no deps) → 2.1 (LUFS) →
   P2.3 → P2.4.
