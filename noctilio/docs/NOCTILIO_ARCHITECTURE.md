# Noctilio — architecture decision record

> **In plain terms.** This is the *why* document, not the *how to call it*
> document. To use the library, start at the [repo README](../README.md) and
> the public headers. Everything below is still the authority when a design
> decision is disputed: it is kept so the same argument is not re-litigated.

Noctilio is a standalone, self-owned, cross-platform C DSP library. It is a
sibling to the KIN firmware repo, not embedded in it. Every DSP primitive is
written in-house: **no CMSIS-DSP, no dr_libs, no rubberband, no Accelerate/vDSP.**
Targets ARM Cortex-M55 (Helium/MVE) and macOS/Linux (SSE/NEON/scalar).

Internal processing is F32; S16 conversion happens only at I/O boundaries.

---

## Foundation decisions (settled 2026-08-16)

| # | Decision | Choice |
|---|----------|--------|
| 1 | Build system | CMake + Ninja |
| 2 | Testing | CTest + `assert` |
| 3 | SIMD strategy | Compile-time backend selection: `scalar \| sse \| neon \| mve` |
| 4 | Floating point | Float32 everywhere |
| 5 | Sample format | Interleaved stereo F32 internally, S16 at boundaries |
| 6 | Licensing | Proprietary / KIN-only |

## Spectrogram / tile engine decisions (settled 2026-08-16)

| # | Decision | Choice |
|---|----------|--------|
| 7 | Zoom strategy | **Hybrid** — real multi-resolution pyramid for overview, on-demand re-FFT from PCM for detail finer than the pyramid |
| 8 | Tile payload | **u8 quantised dB magnitude** (1 byte per time-frequency cell) |
| 9 | Host integration | **In-process** — the Swift app links the C library directly; tiles pushed in real time |
| 10 | Rendering | **Metal** — u8 values uploaded as a texture, colormap applied in the fragment shader |

Decision 8 follows from the bit budget: dB is perceptual, so 8-bit quantisation
over a 100 dB range (~0.39 dB per step) is visually indistinguishable from F32
while costing a quarter of the memory.

Decision 10 is what makes zoom artifact-free. The texture holds **values, not
colours**; the colormap is applied *after* sampling. Zoom therefore transforms
numeric magnitudes and the colour ramp is applied last, so it can never resample
already-coloured pixels. This is the "vector instead of bitmap" requirement.

---

## Why the pyramid holds real spectra, not a mip

A mip built by averaging 2×2 blocks of the finest level is **not** the same
signal as a true STFT at that resolution: a coarser tier has a longer analysis
window — better frequency resolution, worse time resolution — which cannot be
synthesised from finer data. Averaging produces the soft, smeared look users
recognise as "zoomed out and blurry".

So every tier is a genuine STFT with its own window and hop. The cost of that is
much lower than it appears. For tier *L*, with `fft(L) = fft0·2^L` and
`hop(L) = hop0/2^L`:

```
frames_per_second(L) = sample_rate / hop(L)
bins(L)              = fft_size(L)/2 + 1
work(L)              = frames_per_second(L) · bins(L) · log2(fft_size(L))
                     ∝ 4^L · (log2 fft0 + L)
```

Work grows as `4^L`, so the finest tier dominates the geometric sum and

```
Σ 4^L  /  4^(K-1)   →   4/3
```

**The whole pyramid costs roughly 33% more than computing the finest tier
alone** — real spectral data at every zoom tier for a third more work.

Value count shares the same `4^L` growth, so total pyramid *memory* is likewise
~4/3 of the finest tier. The finest tier is the budget problem, and it is what
forces the windowed design below.

---

## Why the tile cache must be windowed and bounded

At 48 kHz, a finest tier of fft 4096 / hop 256 costs:

```
187.5 frames/s × 2049 bins = 384,000 bytes/s   (u8)
```

| Tier | fft | hop | frames/s | bins | bytes/s |
|------|-----|-----|----------|------|---------|
| 0 | 256 | 4096 | 11.7 | 129 | 1,512 |
| 1 | 512 | 2048 | 23.4 | 257 | 6,014 |
| 2 | 1024 | 1024 | 46.9 | 513 | 24,060 |
| 3 | 2048 | 512 | 93.8 | 1025 | 96,100 |
| 4 | 4096 | 256 | 187.5 | 2049 | 384,000 |

A four-minute song is therefore **~92 MB** of tiles at the finest tier — fine on
a desktop, impossible on the device, which has **256 KiB** of free shared SRAM
(owner decision, 2026-10: raised from 190 KiB when the combined footprint was
measured; see *The memory constraint is the binding one*). Even a coarsest
whole-song overview (~180 KB at hop 16384) consumes most of it.

Therefore:

- **On device** — the cache holds a bounded sliding window (a few seconds) plus
  at most one coarse whole-song tier. Detail outside the window is re-derived by
  re-decoding and re-FFTing through a host-supplied PCM source callback.
- **On desktop** — RAM is free, so the host retains full history and
  `max_tiles` / `max_history_s` are set large. The engine does not care which.

The engine never owns PCM. When it needs samples outside the caller-fed stream
(for refinement) it asks the host through `noctilio_pcm_source_fn`. Desktop
reads a RAM buffer; device seeks and decodes from the file. This keeps the
engine portable and honest about the cost.

---

## Thread model

Exactly **one producer** thread (audio/render thread calling
`noctilio_spectro_push`) and any number of consumers reading tiles. Tiles are
append-only and immutable once published; the cache only overwrites the oldest
tile and publishes a monotonically increasing generation counter per slot.
Consumers read the generation before and after copying and retry on mismatch
(seqlock), so a torn tile is never returned. **No locks on the producer path** —
it stays allocation-free and bounded for real-time use.

---

## Tile geometry and encoding

A tile is 128 frequency bins × 128 time frames = 16,384 u8 values:

```
values[bin * NOCTILIO_TILE_FRAMES + frame]
```

row-major, one row per frequency bin, row stride 128. This maps directly into a
GPU texture region with x = frame (time), y = bin (frequency) — no transpose.

```
value = (dB - db_floor) / (db_ceil - db_floor) * 255      floor -100, ceil 0 dB
```

Consumers must treat `NOCTILIO_ERR_NOT_FOUND` (tile evicted or not yet produced)
as *unknown*, never as silence.

---

## Audio-path decisions (settled 2026-08-16)

| # | Decision | Choice |
|---|----------|--------|
| 11 | Gain staging / pan | **Balance** for stereo content (unity at centre, attenuate-only); equal-power **pan law** only for mono sources |

Decision 11 came out of orchestrator verification of the A1–A10 fixes, not from
the audit itself. The default stereo render path was measured attenuating
**−6.02 dB**: an equal-power pan law was applied twice to stereo material — once
per track, once on the master bus — each contributing 1/√2 at centre, so a
full-scale file rendered at half amplitude.

An equal-power pan law is the right model for placing a *mono* source into the
stereo field. For *stereo* material a pan control is really a balance control:
unity at centre, attenuating only the opposite channel, never boosting.

```
left_gain  = (balance > 0) ? (1 - balance) : 1
right_gain = (balance < 0) ? (1 + balance) : 1
```

A stereo file with every control centred now renders at exactly unity.

---

## Measured performance

Two lanes, always named. Every number in this section comes from
`tools/spectro_bench` (scalar backend, 60 s of simulated audio). The lanes
differ by roughly an order of magnitude because the Debug lane also carries
ASan/UBSan at -O0, so a Debug figure must never be read beside a Release one.

**Release** (`host-release`, -O3), measured 2026-08-16:

| Config | realtime_load |
|--------|---------------|
| 5 tiers, finest fft 4096 / hop 256 | **0.0207** |
| 6 tiers, finest fft 8192 / hop 128 | **0.0850** |

(A 2026-10-21 re-run on a faster host measured 0.0120 and 0.0462 in the same
lane. Same build type, different machine — not a regression either way.)

**Debug + ASan/UBSan** (`host-tools` preset, the lane `spectro_bench_gate`
runs in), measured 2026-10-21: the same two configs measure **0.2377** and
**0.9824**. That is why the gate's absolute headroom ceiling is 0.5 on the
5-tier config rather than a Release-shaped number: 2.1x the Debug baseline,
~42x the Release baseline, and still low enough that a 3x slowdown fails.

Isolated tier cost scales **×4.06** and **×4.22** per tier at the top of the
range (Release, 2026-08-16; the `4^L` prediction). A 2026-10-21 Release re-run
measured ×3.94 and ×4.21.

### The "4/3" is pyramid cost ÷ finest-tier cost

It is **not** decode/render and it is **not** a per-tier cost ratio: it is the
cost of computing the whole 5-level pyramid divided by the cost of the finest
tier alone — the claim that all the coarser levels together cost about a third
more than the level that dominates.

| Build type | whole pyramid ÷ finest tier | header prediction |
|------------|-----------------------------|-------------------|
| Debug + ASan (`host-tools`) | **1.361** | 4/3 = 1.333 |
| Release (`host-release`) | **1.39** (1.37–1.42 across runs) | 4/3 = 1.333 |

The 1.359/1.361 figure quoted in the changelog and in earlier revisions of
this page is the **Debug** measurement. The Release figure is 1.39.

### The memory constraint is the binding one

All byte figures below are the output of `noctilio_spectro_footprint()` — the
same query that gates init. They are **build- and backend-independent** (the
allocations do not vary by SIMD backend or optimisation level; verified byte
for byte between `host-tools` and `host-release`). `realtime_load`, by
contrast, is host timing and is not a device guarantee.

One table, seven measured parts:

| Config | tiers (fft/hop) | cache | staging (finest) | window | fftbuf | ring | peaks | plans | **total** | 256 KiB |
|--------|-----------------|-------|-------------------|--------|--------|------|-------|-------|-----------|---------|
| Desktop A (10 s window) | 5, 256/4096..4096/256 | 480.5 KB | 576.0 KB (272.0) | 31.0 KB | 62.0 KB | 62.0 KB | 0.4 KB | 62.4 KB | **1274.2 KB** | OVER |
| Desktop B (10 s window) | 6, 256/4096..8192/128 | 944.9 KB | 1104.0 KB (528.0) | 63.0 KB | 126.0 KB | 94.5 KB | 0.7 KB | 126.4 KB | **2459.6 KB** | OVER |
| D4096 (3 s window) | 3, 1024/1024..4096/256 | 144.1 KB | 496.0 KB (272.0) | 28.0 KB | 56.0 KB | 35.0 KB | 0.1 KB | 56.2 KB | **815.5 KB** | OVER |
| D2048 (3 s window) | 3, 512/1024..2048/256 | 144.1 KB | 272.0 KB (144.0) | 14.0 KB | 28.0 KB | 21.0 KB | 0.1 KB | 28.2 KB | **507.5 KB** | OVER |
| D1024 (3 s window) | 3, 256/1024..1024/256 | 144.1 KB | 160.0 KB (80.0) | 7.0 KB | 14.0 KB | 14.0 KB | 0.1 KB | 14.2 KB | **353.5 KB** | OVER by 163.5 KB |
| DEV preset (5 slots) | 2, 256/512..512/256 | 80.1 KB | 80.0 KB (48.0) | 3.0 KB | 6.0 KB | 6.0 KB | 0.1 KB | 6.1 KB | **181.3 KB** | FITS |

The device has **256 KiB** of free shared SRAM, so everything above the DEV row
is desktop-only as configured.

#### The budget is the SUM of two halves (closed 2026-10, owner decision)

The two footprint gates used to measure complementary halves of the same SRAM
and each passed against its own 190 KiB notion of the budget:

| half | measured by | figure (device profile) |
|---|---|---|
| static RAM (`.data` + `.bss` of every library object, cortex-m55 `-Os`, MVE) | `test_size_budget` (cross-compiles with `arm-none-eabi-gcc`) | **59,028 B** |
| configured buffers (the seven parts, DEV preset) | `test_spectro_footprint` / `noc_footprint_query` | **185,656 B** (181.3 KB) |
| **sum = peak RAM demand** | `test_size_budget` — THE gate | **244,684 B (239.0 KB)** |

Neither gate could see the sum, and the sum was **over 190 KiB all along**. The
budget is now **256 KiB = 262,144 B**, defined **once** in
`tests/noc_budget.cmake` and read by both gates (the C tests get it as the
generated `noc_budget.h`; no test file restates the number). The combined
assertion — static RAM + buffers ≤ 262,144 B — is the real gate, printed with
both halves separately so a reader sees which half grew:

```
NOCTILIO_RAM_GATE test_size_budget static_ram=59028 buffers=185656 sum_ram=244684 budget=262144 headroom=17460 status=OK
```

Current headroom: **17,460 B (17.1 KiB)**. Each half is still asserted alone
too, because a half that grows past the whole budget is a failure even if the
other would shrink to compensate.

The static half fell by exactly 7,584 B when worklist P1.2 deleted the voice
subsystem: that was the unwired `g_voice` singleton in the (now deleted)
`src/core/voice.c`. It was the only `.bss` that subsystem owned.

`.text` (22,433 B on the same profile at the time of writing; text+data+bss =
81,461 B) is **not** charged to this budget: it is flash-resident on the
device. Both gates print it alongside so nobody has to guess — text + data +
bss + buffers = 267,089 B, and that is a flash question, not an SRAM one.
`.text` moves with every code change; the **RAM** half (59,028 B) is what the
budget is about.

> **The number to attack if this tightens again: `g_noc`.** The global engine
> struct in `src/core/engine.c` is **57,752 B of `.bss`** on its own — 98% of
> the static half and 22% of the whole budget. It is per-track state (track
> structs, resamples, codec handles, spectrum ring); it has never contained
> voice fields. Shrinking it, or placing the spectro arena inside a single
> engine-owned block, is the cheapest source of headroom by an order of
> magnitude.

The surprise is *column staging*, which is larger than the cache. It is
inherent to the tile geometry rather than a bug: a 128×128 tile cannot be
emitted until 128 hops have elapsed for its bin range, so the engine must
buffer a full column — `tiles_y × 16 KB`, i.e. 128 columns × (fft/2+1) bins.
At the finest tier that is ~256 KB per tier on its own.

Staging scales with `tiles_y`, which scales with `fft_size`. Phase 9 measured
the device candidates instead of assuming them — the table above **is** that
measurement (2026-10-21, `cmake --preset host-tools`; the byte figures are the
backend- and build-independent `footprint()` query, and a `host-release` run
prints them identically). Findings against the audit's predicted numbers:

- The per-tier staging prediction was **exactly right**: finest-tier staging
  measures 272.0 / 144.0 / 80.0 KB against 272 / 144 / 80 predicted
  (delta +0.0 KB in all three). The `tiles_y × 16 KB` model holds.
- The old "total" column **understated the true footprint by ~20%**: it
  counted cache + staging only and omitted the per-level buffers (windows,
  FFT scratch, overlap rings, peak rings) and the FFT plan twiddle tables
  (+217.7 KB on config A, +410.7 KB on config B — the `window`/`fftbuf`/
  `ring`/`peaks`/`plans` columns). `noctilio_spectro_footprint()` counts all
  seven parts, and `test_spectro_footprint` asserts they sum to the total.
  The `.rodata`/`.bss` side of the same budget is gated by the SAME gate now:
  `test_size_budget` cross-compiles the device objects, sums `size`, adds the
  configured buffers reported by `noc_footprint_query`, and asserts the total.
  A new static table can no longer hide outside the seven parts, and the two
  halves are no longer measured against two different budgets.
- **No 3-tier candidate fits 256 KiB.** The smallest, D1024, needs 353.5 KB of
  buffers (shortfall 97.5 KB) before the 65.0 KB of static RAM is counted, and
  its staging alone (160.0 KB) leaves ~96 KB for cache + buffers — about one
  tile slot, not a usable engine. Any config with finest fft ≥ 1024 and ≥ 2
  tiers, or any 3-tier config at all, exceeds the budget on staging alone or
  with a minimal cache.
- The best config that fits with a usable cache is the DEV preset: 2 tiers
  (fft 256/512, hop 512/256), 5 slots holding one full time-tile set,
  181.3 KB total. Fidelity cost vs the ADR hope: finest fft 512
  (93.75 Hz bins) instead of 1024, 2x zoom range instead of 4x.

The open decision is therefore closed as **required, not optional**: anything
beyond 2-tier/fft-512 fidelity needs the tile geometry itself to shrink on
device (e.g. 64-wide time tiles halve staging per tier), because column
staging — not the cache — is the binding cost and no tier/cache combination
at 128×128 fits.

---

## Cassette app UI decisions (settled 2026-08-16)

Chosen after reviewing the first UI against FL Studio's **Edison** as the
reference. The original brief was "cassette style" — decorative and generous —
but Edison is a dense utilitarian editor, and the first build spent ~138px of
vertical chrome around the canvas (a decorative tape-label strip, a >=120px
provider badge, and one crowded row mixing actions with readouts). Zoom and pan
were gesture-only with no visible affordance, and play — the most-used control —
was a small default AppKit button among five unrelated ones.

| # | Decision | Choice |
|---|----------|--------|
| 12 | Visual direction | **Canvas-dominant**; the cassette motif survives only as a thin tape label and a modest speed indicator |
| 13 | Canvas content | **Waveform lane above a dominant spectrogram** (Edison shows both; a waveform is the better scrubbing surface because it shows song structure) |
| 14 | Interaction | **Explicit tool buttons AND the existing gestures** — discoverable modes for new users, gestures as shortcuts for experienced ones |

Edison's principles being adopted: data gets ~65–70% of height; controls live in
thin, dense, aligned strips grouped by function; a dedicated zoom/scroll bar
provides navigation; tool modes are visible rather than hidden behind modifier
keys; padding is near zero; readouts are a single monospaced line.

Verified chrome budget: **138px → 51px** (32px control strip + 16px zoom/scroll
bar + 3px of pane gaps), with zero outer padding — panes are flush to the window
edges. Default window raised to 1240x820 (min 860x540). Play is rendered at full
strip height while every other control is `.small`, so the most-used control is
visually primary.

A shared `TimelineModel` owns the visible time range, playhead and loop region so
the waveform, spectrogram, playhead and zoom bar cannot drift out of sync; the
waveform envelope is multi-resolution (a mip) so zooming never rescans samples —
the same reason the tile engine uses a pyramid. Verified: one `TimelineModel`
instance is consumed by WaveformView, SpectrogramView, SpectrogramRenderer and
ZoomScrollBar.

## Lesson: 1-frame tests cannot validate a vector implementation

Found 2026-08-16 while finishing the gain-staging fix. Running the NEON suite
for the first time (the `neon` build had never been compiled before — the
CMakeLists SSE branch added a stray `-mfpu=neon` to the *x86* path and the NEON
branch passed GCC-only ARM flags that Apple clang rejects on arm64) produced
**17/21**, not 21/21.

The root cause was a **systematic interleaved-layout confusion**, introduced in
the original scaffold. `noctilio_stereo_f32_t` is `{ float left; float right; }`
so the buffer is interleaved (`L0 R0 L1 R1 …`), but the SIMD backends were
written as though it were planar — as if `&buf[i].left` addressed a contiguous
run of left-channel samples. `vld1q_f32(&buf[i].left)` actually loads
`[L0, R0, L1, R1]`: two frames of *both* channels.

| Function | Verdict |
|----------|---------|
| `gain_stereo_f32`, `mix_stereo_f32` | Correct — the gain is a broadcast scalar, so block-vs-channel is indistinguishable, and the two 4-float loads at `i` and `i+2` cover frames `i..i+3` exactly |
| `gain_ramp_stereo_f32` | Correct — scalar |
| `pan_stereo_f32` | **Wrong** — applied `left_gain` to frames `i..i+1` (both channels) and `right_gain` to frames `i+2..i+3`; per-channel gains applied to *time blocks* |
| `balance_stereo_f32` | **Wrong** — same error, copied from pan |
| `s16_to_f32` (NEON, MVE) | **Wrong** — loaded 4 int16 (= 2 frames) then advanced `i += 4`, so frames `i+2`/`i+3` were never written |
| `f32_to_s16` (NEON) | **Wrong** — used `32767.0f` as both the clamp bound and the scale, clamping to ±32767 then multiplying by 32767 again; the vector path and scalar tail disagreed |

### Why the suite never caught it

`test_pan`, `test_format` and `test_gain` all used **1-frame buffers**. The
vector loop requires `i + 4 <= frames`, so with one frame it never executes and
only the scalar tail runs. `test_pan` passed green against a backend whose pan
was completely broken.

**A test that never enters the vector path cannot validate a vector
implementation.** The fix is a differential test: run identical multi-frame
input (>= 64 frames, plus a non-multiple-of-4 count to exercise the tail)
through the scalar reference and through the active backend, and compare
samples. The scalar backend passes everything, so this catches the entire class
of bug rather than one instance of it.

This is the second time in this project that green tests certified the wrong
thing — the first was the audit where 13/13 passed while the library could not
produce audio. **Green means the assertions were true, not that the code is
right.**

## SIMD equivalence: which kernels are exact, which are bounded (2026-10)

`test_simd_parity` compares the active backend against symbol-renamed copies of
the scalar reference. It used to allow **1e-6 for every float kernel and ±1 LSB
for the s16 kernel**, which is not a contract — it is a blanket amnesty: a
kernel that is in fact bit-exact could drift by a whole ulp unnoticed, and a
reader had no way to tell an expected bound from a real regression.

The policy is now **per kernel and per backend**, the reason travels in the
failure message, and every kernel prints its measured worst deviation so a
regression is a number that grew:

| kernel | contract | why |
|---|---|---|
| `gain` | **EXACT** | one IEEE multiply per lane, same operand order in both paths |
| `gain_ramp` | **EXACT** | scalar in *every* backend — a per-lane ramp would split one frame's channels across the [L R L R] vector |
| `pan` | **EXACT** | shared gain computation, one multiply per lane |
| `balance` | **EXACT** | same, plus the shared ±1 clamp |
| `s16_to_f32` | **EXACT** on scalar/NEON; **broken on MVE** (see below) | int→float widen and ×2⁻¹⁵ are both exact in f32 |
| `mix` | **EXACT** on scalar/SSE; **bounded 1e-6** on NEON/MVE (measured 1.19e-07) | those shims use a FUSED multiply-add (`vmlaq_f32`/`vfmaq_f32`): one rounding where the scalar path rounds twice |
| `f32_to_s16` | **EXACT** on every backend (measured 0) | the encoder's conversion rule is one rule shared by the vector path, the scalar tail and all four backends: clamp to [−1, +32767/32768], scale by 32768, round to nearest ties-to-even |

Two findings fell out of writing that table down:

1. **The original `mix` cases were near-vacuous.** Every gain in the set was a
   power of two (0.5, −0.25, 1.0, 0.0, −1.0), so every product was exact in f32
   and the fused path was indistinguishable from the two-rounding path. Adding
   non-representable gains (0.3/0.7, 1.234/−0.9, …) is what makes the NEON/MVE
   deviation visible. A differential test whose inputs cannot distinguish the
   implementations proves nothing.
2. **The rounding rule was not uniform across paths** — found by writing this
   contract down, and fixed in the same tree. `src/platform/shim_scalar.h`
   claimed the narrow path "rounds to NEAREST, TIES TO EVEN … the rule the
   hardware backends use as well … *The rule is also what the shared scalar tail
   in dsp_kernels.c applies, so the vector path and the tail stay bit-identical*".
   The tail did **not** apply that rule — it was a plain
   `(int16_t)(l * 32767.0f)` truncating cast — so vector and tail differed by up
   to 1 LSB on the same buffer, and the encoded bytes depended on the backend
   (measured: `0.50001f` → 16384 on SSE vs 16383 in the reference). The
   conversion rule is now one rule shared by every path (clamp to
   [−1, +32767/32768], scale by 32768, round to nearest ties-to-even; SSE
   `_mm_cvtps_epi32`, NEON `FRINTN`, MVE and scalar the IEEE magic add/sub), and
   `test_simd_parity` now asserts **bit-equality** for `f32_to_s16` on all four
   backends instead of allowing ±1 LSB. A backend that drifts back to its own
   rounding fails the test rather than silently changing encoded bytes.

## MVE has runtime coverage now — and it immediately found (and fixed) a defect

Until 2026-10 the MVE backend had a **compile** gate and nothing else: it had
never executed a single instruction, on host or emulator. `test_mve_qemu`
closes that: it builds a **freestanding** Cortex-M55 image (no newlib — its own
vector table, reset handler, `memcpy`/`memset`, `sinf`/`cosf` and ARM
semihosting output), links the real `src/platform/mve/dsp_backend.c` against
symbol-renamed copies of the scalar reference, runs it under
`qemu-system-arm -M mps3-an547`, and greps the transcript for the verdict.
It **skips cleanly** when `arm-none-eabi-gcc` or `qemu-system-arm` is absent.
(QEMU's semihosting `SYS_EXIT` status is not propagated — measured: 0, 1 and 42
all come back as 1 — so the verdict is the transcript, not the exit code.)

**Defect found, then fixed.** The first run, with a fixed 8-lane input
`100 200 300 400 500 600 700 800`, came back deinterleaved:

| | lanes 0–3 | lanes 4–7 |
|---|---|---|
| expected (scalar reference) | `100 200 300 400` | `500 600 700 800` |
| MVE backend (before the fix) | `100 300 500 700` | `200 400 600 800` |

The two S16↔F32 conversions **deinterleaved the stereo layout**: MVE's
`VMOVLB`/`VMOVLT` (and `VQMOVNB`/`VQMOVNT`) take the bottom/top half of each
*element pair*, not the bottom/top half of the *vector* as NEON's `VMOVL` does,
and `src/platform/shim_mve.h` used them as if they were the NEON operation.
The device build would have decoded L/R interleaved PCM as deinterleaved
garbage, and encoded it the same way. `gain`, `gain_ramp`, `pan`, `balance`
were bit-exact and `mix` bounded under MVE, so it was specific to the two
conversion kernels.

Fixed in `src/platform/shim_mve.h` by not permuting at all: MVE has no lane
permute to undo a deinterleave (there is no `VZIP`/`VUZP` in the integer MVE
set), so the conversions use the strided halfword access that MVE provides for
exactly this — `VLDRH.S32` (four *contiguous* halfwords, each sign-extended to
a 32-bit lane) for the widen and `VSTRH.S32` (the low halfword of four 32-bit
lanes, stored *contiguously*) for the narrow. Both are element-order preserving
by construction; the narrow path clamps to the int16 range first because
`VSTRH` truncates where `VQMOVN` saturated. `test_mve_qemu` now asserts
**bit-equality** with the scalar reference for `s16_to_f32` and `f32_to_s16`
(zero tolerance, matching the host `test_simd_parity` policy; the old ±1 LSB
allowance dated from the scalar reference truncating) and pins the element
order with a hand-written interleaved vector in BOTH directions — 4 frames
(one vector iteration) and 6 frames (vector plus scalar tail). Negative
control: restoring either old sequence makes the gate print
`MVE_QEMU_FAIL s16_to_f32 layout frames=4 …` /
`MVE_QEMU_FAIL f32_to_s16 layout frames=4 lane=1 500 want 200` and fail.

---

## Status: what is implemented, and what is still open

The audit roadmap (`NOCTILIO_AUDIT.md` §5) ran to completion. These are the
phase commits that landed, in order — all 15 are in the tree and gated:

| Phase | Commit | What closed |
|-------|--------|-------------|
| 0 Armor | `a65cda3` | `host-neon` presets, host MVE compile gate, committed golden tile, refine-vs-pyramid differential, `spectro_bench --gate` |
| 1 Scrape | `ad1b110` | dead API/scaffolding deleted, Kaiser window fixed, shared helpers |
| 2 Tests | `41ff6e3` | 25 → 19 executables, zero assertions lost |
| 3a Headers | `2738ea5` | `noctilio.h` 502 → 19 lines behind five domain headers |
| 3b Semantics | `de1126e` | `pan` → `balance`, dB gains, `ERR_STATE`, copyable track state |
| 4a Split | `9099b52` | `mixer.c` 509 → 124, bus state and processing co-located, codec layouts merged |
| 4b SIMD | `5a9545b` | 819 → 504 backend LOC, one kernel source + intrinsic shims |
| 5a Wire | `77a6d39` | tape rate is real (persistent resampler), WAV metadata truthful, denormal/NaN defence |
| 5b Column | `b11fb0e` | one STFT column kernel; the tier invariant is gated by `memcmp` |
| 5c Power | `3c0daec` | packed real FFT (1.67x), per-level peaks, bus correlation/RMS meters |
| — build | `3ad8a91` | `spectro_column.c` registered (see `test_link_all_sources` for the gate that now makes this class of defect impossible) |
| 6 Swift | `1e35a4a` | second tile engine deleted (372 LOC), `SelfTest` 1,154 → 133 LOC |
| 7 Vocoder | `8ab7f64` | streaming OLA phase vocoder: independent pitch shift is real |
| 7b Wire | `4f7fe70` | pitch reaches the render path; pre-latency cursor contract |
| 8 Waveform | `f9b4a25` | waveform lane pages `noctilio_spectro_peaks` |
| 9 Device | `da38268` | footprint measured and enforced; the tile-geometry decision closed |

### Independent pitch shift IS implemented

`src/dsp/pitch.c` is a streaming overlap-add phase vocoder
(`noctilio_pitch_create/_process/_configure`, opaque context, no heap on the
process path, bit-exact chunking, documented 1536-sample latency). It is wired
into the render path: per-track before the tape resampler, and unlinked on the
bus. Tape-style dependent speed/pitch works independently through the
resampler, and the two compose (measured +7 semitones at rate 2.0 = 1312.5 Hz
with doubled source consumption).

The old `pitch.c` really was corrupting audio — an in-place resample followed
by in-place re-interpolation over unwritten regions injected DC (`buf[0]`
0.0 → 0.977 at +12 semitones) — and for a while the API refused honestly
while that was true. It no longer does. Contract and evidence:
`test_track_pitch` and `test_pitch_integrity`.

**Measured accuracy** — `test_pitch_integrity`, one-shot, host `host-debug`
and `host-release` (the two lanes print identical numbers for every case below
except the streaming −7 one, noted):

| Shift | measured error |
|-------|----------------|
| −12 semitones | **1.45%** (216.80 Hz for a 220.00 Hz target) — the worst case |
| −7 semitones | 0.23% (streaming context: 0.23% Debug / 0.43% Release) |
| +7 semitones | **0.46%** (656.25 Hz for 659.26 Hz) — the render-path figure, gated at 1% by `test_track_pitch` |
| +12 semitones | 0.12% |

Earlier documentation claimed "within 0.5%" across the range. That is true for
±7 and +12 and **not** for −12, which is the worst case at 1.45%. The
`test_track_pitch` 1% band is set from the +7 number (0.46%, i.e. ~2.2x
headroom); `test_pitch_integrity` still asserts 2% across all four shifts, so
the −12 result is recorded here rather than silently tightened out of a gate.

### Still open (with the reason recorded)

- **Device tile geometry 64×128.** Phase 9 proved it is *required* — no
  tier/cache combination at 128×128 fits the RAM budget for anything beyond
  2-tier/fft-512 fidelity — but the format change is blocked on GUI work that
  has not started. See the footprint findings above.
- **Device-side PCM source** (seek + decode for refinement) — a firmware-side
  concern, not this library's.
- **Pro tier (192 kHz)** tier sizing and the NCO/DMA recalc path — platform
  bring-up, untouched.
- **Voices are out of scope for noctilio.** Decided 2026-10-23: the voice
  subsystem was **deleted, not wired** (`src/core/voice.c`, `src/core/voice.h`,
  `tests/test_voice.c`, `tests/test_voice_unwired.c`, and the orphaned
  `NOCTILIO_MAX_VOICES` / `config.max_voices` knob — 689 LOC total). The reason
  is that there was no synthesis to wire: the module was allocation and
  bookkeeping only, with no oscillator, no phase accumulator, no wavetable, no
  sample read and no per-sample envelope advance anywhere in the tree. Its
  `noctilio_waveform_t` was declared and read by nothing; `layers[].data` was
  read by nothing; `_coeff` was written and consumed nowhere; `_level` never
  advanced past note-on; `NOCTILIO_VOICE_DECAY`/`_SUSTAIN` appeared only in the
  enum; and `voice.c:34,44` hardcoded 48 kHz against a configurable engine
  rate. The advertised "32 voices, 5-state envelope, 6 waveforms" was 3
  reachable states and zero waveforms. "Wiring" it would have meant writing a
  synthesizer, which is a new engine, not a bug fix. A V2 synthesizer is
  specified separately under `luscinia/`; nothing was moved there from here.
- **`bpm` field with no writers** (`noctilio_types.h`). Decide: delete the
  field, or build an estimator.
- **Compressed formats** (MP3 / Opus / FLAC) — deferred by owner decision
  (licensing and dependency choice). Current behaviour is detect, then refuse
  with `NOCTILIO_ERR_NOT_IMPLEMENTED`.
- **Gapless playback**, **LUFS/true-peak metering**, **WAV `LIST/INFO` + `smpl`
  metadata**, and **app-logic test restoration** — sequenced in
  `NOCTILIO_WORKLIST.md` P2; none started.

### Defects found by the 2026-10 P1 gates (all four now fixed)

Writing the P1 gates turned up four real defects. Items 1 and 2 were in `src/`,
which that pass did not own, so it **reported and gated** them; a later pass
owned `src/` and fixed both, and the gates now assert them.

1. **`noctilio_init()` on an initialised engine leaked** — FIXED.
   `src/core/engine.c` began with `memset(&g_noc, 0, sizeof(g_noc))` and never
   called `noctilio_shutdown()` first, so re-initialising abandoned the four
   heap scratch buffers (`mix_buf_a`, `mix_buf_b`, `bus_tape_buf`, `pitch_tmp`)
   **and every open codec handle** — ~4 blocks plus one `FILE*` per re-init, on
   the exact code path a host app runs on every project load. Audio was
   unaffected (the render after an init-on-inited is byte-identical to a fresh
   one). The chosen contract, documented on `noctilio_init` in
   `include/noctilio/noctilio_playback.h`, is an **implicit shutdown first**:
   init on a live engine equals `shutdown` + `init`, and a *rejected* call
   (bad config) leaves a running engine untouched. `test_reinit` asserts it —
   the two codecs the old engine had open must be closed by the re-init
   (measured by counting open file descriptors, so it holds in builds with no
   leak checker), the engine must come back with all four buffers and no codec,
   the render must stay byte-identical, and a rejected init must not disturb a
   running engine. The test frees nothing, so a regression to the old
   memset-over-live-state is a real leak that the ASan/LSan presets fail on.
2. **MVE S16↔F32 conversions scrambled the stereo layout** — FIXED, see *MVE
   has runtime coverage now* above. `test_mve_qemu` now asserts bit-equality
   and pins the element order in both directions instead of reporting
   `MVE_QEMU_KNOWN_DEFECT`.
3. **The narrow-path rounding rule was documented incorrectly, and encoded
   bytes were backend-dependent** — see *SIMD equivalence* above: the shim's
   comment claimed the scalar tail applied the same round-half-even rule as the
   vector paths, and it did not (measured 1 LSB difference on SSE). Fixed in
   the same tree by making the conversion one rule for every path; the parity
   test now asserts bit-equality for `f32_to_s16` on all four backends.
4. **Tests shared fixed `/tmp` paths** (fixed). Every WAV-writing test used a
   literal `/tmp/noctilio_*.wav`, so two overlapping gate runs — a second
   `ctest` in the same checkout, or the parallel bench lane — wrote and read the
   same file. Reproduced with three concurrent `test_track_pitch` runs: one
   aborted on `noctilio_track_load(...) == NOCTILIO_OK` (truncated file), one
   failed the pitch-frequency band (load succeeded on a half-written file, so
   the measurement was garbage). Both look like engine bugs. All such paths now
   carry the pid (`tests/noc_test_tmp.h`). Note: this is a plausible
   explanation for the "bench gate failed once inside a fully parallel run"
   recorded in the P0 pass.

The full, current list with priorities lives in `NOCTILIO_WORKLIST.md`; this
section is the ADR's summary of it and must not contradict it.
