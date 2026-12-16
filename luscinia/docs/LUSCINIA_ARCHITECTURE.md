# Luscinia — V2 architecture and specification

> **Status: specification only (2026-10-23).** No implementation exists. Nothing
> in this repository links against this folder. This document exists so that
> the knowledge paid for by `noctilio`'s deleted voice subsystem, and by two
> shipped defects found in `gyrfalcon` and `noctilio` this quarter, survives the
> deletion.

## 0. How to read this

Sections 1–3 are the *why*: the post-mortem and the boundaries. Sections 4–13
are the *what*: the proposed architecture, in enough detail to implement without
re-deciding anything already decided. Section 14 is the *knowledge*: engine
lessons that are expensive to relearn and apply to any engine in this
repository. Section 15 is the *gate plan*. Section 16 is what still needs an
owner decision before code starts — read that one first if you are the owner.

## 1. Post-mortem: the deleted `noctilio` voice subsystem

Deleted 2026-10-23 in commit `ef79e923` (`git show ef79e923` for the full
argument, `-689 LOC` and `7,584 B` of `.bss` reclaimed). The reasoning is
condensed here because it is the founding argument for this engine.

**What was there.** `src/core/voice.c` (203 LOC) and `src/core/voice.h`
(157 LOC) held: a 32-slot voice array, a steal-by-lowest-level allocator, a
per-voice volume/pan/filter setter, and a 5-state envelope enum with
`note_on`/`note_off` transitions. `tests/test_voice.c` (133 LOC) exercised the
allocation and state bookkeeping. `tests/test_voice_unwired.c` (196 LOC) pinned
the fact that `noctilio_process` never read any of it — rendering with three
voices allocated was asserted byte-identical to rendering with none.

**What was actually missing.** Everything that makes it a synthesizer:

| expected of a synth | present |
|---|---|
| oscillator / phase accumulator | none |
| wavetable or waveform data read | none — `noctilio_waveform_t` was declared and never read by any source file; `layers[].data` never read |
| per-sample envelope application | none — the envelope computed a coefficient (`voice.c:34,44`) that nothing consumed |
| decay and sustain states | never assigned anywhere in `src/`; only ATTACK and RELEASE were reachable, so the "5-state" envelope had 3 states |
| sample playback | none |
| rate from configuration | hardcoded `48000.0f` (`voice.c:34,44`) |

**The costs.** 7,584 bytes of static RAM (`.bss` singleton `g_voice`), ~689 LOC
including tests, and — the expensive part — a public surface that promised
capability: `NOCTILIO_MAX_VOICES 32` and `noctilio_config_t.max_voices`, neither
of which any code read. A reader of `noctilio_types.h` would reasonably conclude
the library could synthesize. It could not.

**The four lessons, stated so this engine does not repeat them.**

1. **Do not ship the scaffolding of a subsystem before its signal path.** Voice
   allocation, stealing and note-on bookkeeping are the *easy* 200 lines. They
   are worthless without the 400 hard ones (oscillator, envelope math, mixing,
   anti-aliasing). Build the signal path first and let allocation grow around
   it, never the reverse.
2. **An enum is not an implementation.** Five envelope states in a header with
   two reachable is worse than a two-state envelope, because it advertises
   capability that has no code behind it.
3. **Never publish a knob nothing reads.** `max_voices` was in the public config
   struct and read by nothing. If a field exists, a gate must read it.
4. **A rate is not a constant.** Hardcoding 48 kHz against a configurable engine
   rate is a latent resampling bug the moment anyone changes the config. Take
   the rate from the config, once, at init, and assert the relationship in a
   test.

## 2. Why a separate engine and not a corner of the audio library

`noctilio` is a processing engine: it loads, resamples, mixes, filters, limits,
analyses and renders pre-existing audio. A synthesizer is a *generator*: it has
no source file, its output is a function of parameters and note events, and its
hot loop is per-voice DSP rather than per-track bus work. The two share only
"produces F32 frames".

Keeping them separate keeps each one's scope honest, keeps the audio library's
RAM budget free for buffers, and gives the synthesizer its own version, gate
set and release cadence. The integration point is a frame handoff, which is the
narrowest possible coupling.

## 3. Scope

**In scope.** Oscillators (multi-waveform, wavetable), sample playback, ADSR
envelopes with real per-sample application, per-voice state-variable or biquad
filter, polyphonic voice allocation with a deterministic stealing policy, pitch
and level modulation, and a deterministic block renderer.

**Out of scope, permanently.** Time and transport (a caller owns the clock),
song/pattern/sequencer data, mixing and bus routing, EQ/limiting (the audio
library already has them), file I/O and codecs, resampling to a device rate (the
engine runs at the render rate), audio device access, and anything resembling a
UI.

## 4. The contract

- **Tick-driven.** `luscinia_render(ctx, frames, dst, dt_ticks)` — no wall clock,
  no `time()`, no `clock()`. Tempo and envelopes advance from explicit deltas.
- **Byte-identical.** Same parameter history plus same tick sequence equals
  identical output bytes, on every host and every SIMD backend.
- **No allocation after init.** All state caller-owned or in the context; the
  render path allocates nothing. Proved by a gate, not by review.
- **No globals.** No file-scope mutable state; two contexts interleave in one
  process and produce identical results to running them separately.
- **Freestanding-compatible.** No libm, no stdio, no vendor SDK in the core.

## 5. Numeric core — the one decision to make before writing code

The repository's other engines differ deliberately: `gyrfalcon` and `nautilus`
are integer-only, `noctilio` is F32 by its own ADR.

**Recommendation: F32, by `noctilio`'s precedent.** Reasons: oscillator phase
accumulators and envelope curves want fractional precision; the output is
consumed by an F32 pipeline, so an integer core would add a conversion whose
scale must match the consumer's expectation exactly; and the aliasing work
(polyBLEP or mipmapped wavetables) is naturally expressed in float.

But F32 brings obligations that integer code does not have, and they must be
designed in rather than retrofitted:

- **No `-ffast-math`, ever, and `-ffp-contract=off` for parity builds.** Fused
  multiply-add changes results across architectures; a probe once showed
  clang fusing a test's *own* expression on arm64 and not on x86_64, producing a
  false byte-mismatch.
- **Identify every transcendental.** `sinf`/`expf`/`powf` are not bit-identical
  across libms. Either table them (a committed table plus interpolation is
  deterministic), or accept a documented tolerance in the parity gate.
- **State the tolerance per kernel**, not globally: the audio library shipped
  `mix` at 1.19e-07 while demanding 0 LSB elsewhere.

If the owner prefers integer, the whole document still holds; only the phase
representation (Q32 phase, Q1.15 amplitude) and the table scales change.

## 6. Signal graph and block structure

```
  note events ──> voice allocator ──> N voices ──> voice sum ──> (filter) ──> dst[frames]
                                          │
                             each voice: oscillator(s) or sample
                                          │
                                      envelope (ADSR, per sample)
```

- **Block rendering.** Render in blocks (proposal: 64 frames internal, caller
  may request any `frames` and the engine loops over blocks). One block size
  fixed at compile time keeps buffers statically sized and the vector tail
  predictable.
- **Voice sum in a scratch buffer**, then one pass of master gain. Do not
  accumulate into `dst` per voice: the audio library made the same choice for
  bus mixing and it keeps the denormal and gain-stage behaviour in one place.
- **Denormals.** Flush the tail of an envelope to exact zero rather than letting
  it decay into denormal range; a denormal penalty in a 32-voice loop is the
  classic embedded audio stutter.

## 7. Oscillators

- **Phase** as `uint32_t`, wrapping naturally at 2³². Increment is
  `phase_inc = (uint32_t)(freq * 4294967296.0 / rate)` computed once per note,
  with pitch modulation applied to the increment, not the phase.
- **Antialiasing is not optional.** A naive saw or square at 2 kHz in a 48 kHz
  engine is a wall of aliases. Two acceptable designs: **polyBLEP** (cheap, needs
  a one-sample correction at discontinuities, and must be exactly consistent at
  block boundaries) or **mipmapped wavetables** (one band-limited table per
  octave, chosen by phase increment). Choose one and write it into the ADR; do
  not ship naive waveforms and plan to fix it later — that is exactly the
  scaffolding-before-signal-path failure of the post-mortem.
- **Wavetables are committed data**, not computed at init: a table generated at
  runtime from `sinf` is not bit-identical across libms, which breaks the
  determinism contract. Generate offline, commit the bytes, verify with a hash,
  and gate regeneration the way `gyrfalcon` gates its op-table artefacts.
- **The waveform set is an owner decision** (§16). The deleted subsystem claimed
  six and had zero; ship three that work before declaring six.

## 8. Sample playback

Pitch-shifted playback of a caller-supplied sample is a different loop from a
wavetable oscillator (interpolation, loop points, one-shot versus looping), and
the deleted subsystem's `layers[].data` was the ghost of this feature. Design it
as a second voice source, not as a special case of the oscillator:

- **Interpolation**: linear is audibly poor at large pitch shifts; cubic Hermite
  is the usual floor for a sample instrument. Whichever is chosen, it must be
  deterministic (pure integer or pure F32 arithmetic, no libm) and its error
  bounded by a gate.
- **Loop points** are sample metadata; the engine must handle one-shot, forward
  loop, and a reversed loop if the format demands it — but a leaf engine does
  not parse files, so the caller supplies the loop region.

## 9. Envelopes, done properly

The deleted subsystem's 5-state enum with 2 reachable states is the model of
what not to do. A real ADSR is:

```
IDLE ──note_on──> ATTACK ──level>=1.0──> DECAY ──level<=sustain──> SUSTAIN
                    │                      │                          │
                    └──────note_off────────┴────────note_off──────────┘
                                            │
                                            ▼
                                          RELEASE ──level<=eps──> IDLE
```

- **All five states reachable and individually gated.** Each transition gets a
  test that drives it, and the test fails if the state is skipped.
- **Per-sample application**, not per-block: amplitude changes inside a block
  are what make an attack sound like an attack.
- **Rate-independent decay**: envelope coefficients derive from the configured
  sample rate, and a test renders the same note at 48 kHz and 96 kHz and asserts
  the *envelope shape in seconds* matches within tolerance. That gate is what
  catches a hardcoded rate.
- **Release to exactly zero** and then `IDLE`, so a stolen voice can be
  identified without a level scan.

## 10. Per-voice filter

A 2-pole state-variable filter (Chamberlin or TPT/Zavalishin topology) covers
low/high/band with one structure and is numerically well understood. The
deleted code stored `filter_cutoff_hz` and `filter_q` and applied neither, so
gate the filter by its frequency response: render an impulse, take the magnitude
response, assert the −3 dB point lands within a stated tolerance of the cutoff
at a few frequencies. "The knob moves" is not a test.

## 11. Voice allocation and stealing — determinism is the whole problem

This is where the deleted code was actually correct and worth studying: it
stole the lowest-level voice. Keep the idea, make it provably deterministic.

- **Free voice first, then the lowest envelope level, then lowest index** as the
  tie-break. Without the index tie-break, two equal-level voices make stealing
  order depend on scan direction, and the gate becomes flaky.
- **A stealing decision must not depend on uninitialised state.** Zero the
  context at init, and gate it: render with two contexts created in different
  orders and assert identical output.
- **No clicks**: a stolen voice should retrigger with a short fade (2–3 ms) or
  start at the current level. Pick one, document it, gate it by asserting the
  output has no step discontinuity above a stated threshold.

## 12. Modulation

Pitch and level modulation (LFO, vibrato, tremolo) ride on the same phase
increment and amplitude multiply. Two rules: modulation rates derive from the
configured sample rate like envelopes, and an LFO is a second phase accumulator,
not a call to `sinf` — same determinism argument as wavetables.

## 13. Integration boundary

The engine produces F32 frames and nothing else. It does not know about buses,
decks, files or devices. A consumer renders it into a buffer and hands that
buffer to the audio library's mixer, or straight to a device shim. This keeps
the leaf rule intact: this engine names no consumer, and no consumer's types
appear in its headers.

## 14. Inherited engine knowledge

Hard-won facts from the other engines in this repository. Every one of these
cost real debugging time; none of them is specific to synthesis.

### 14.1 16-bit PCM has exactly one correct scale, and it is symmetric

- **Decode** is `s / 32768.0f` — not `/32767`. A constant 0.5 stored as 16384
  decodes to exactly 0.5.
- **Encode** is the mirror: clamp to `[-1.0, +32767/32768]`, multiply by 32768,
  and **round to nearest, ties to even**. The positive ceiling is
  `32767/32768` because `+1.0 * 32768` does not fit in `int16`; the negative
  side keeps `-1.0 -> -32768`.
- **Do not truncate.** Truncation biased every sample by up to one LSB, and
  because the decoder divides by 32768 the error is systematic: a 0.5 constant
  round-tripped to 0.499969482, a −6.1e-05 relative error, forever.
- **Do not let the rounding depend on the backend.** SSE rounds
  (`_mm_cvtps_epi32`) while a C cast truncates, so the same audio encoded to
  different bytes on different builds — a determinism bug, not a cosmetic one.
  SSE `_mm_cvtps_epi32`, NEON `vrndnq_f32` (FRINTN), and the IEEE magic
  add/sub `(x + 12582912.0f) - 12582912.0f` for scalar and MVE all implement
  ties-to-even; all four must agree byte-for-byte, and a parity gate must demand
  0 LSB rather than tolerating 1.

### 14.2 `long` is 32-bit on the target

The target is ILP32. `long` is a 32-bit type there, so widening an `int` to
`long` buys nothing. This shipped as a real defect: `gyrfalcon`'s rect path
widened to `long` for exactly this reason and still overflowed on device, and
the header comment claiming otherwise had to be corrected. **Widen to
`int64_t`.**

### 14.3 SIMD backends diverge in ways nobody predicts

Every one of these was found by a parity gate, not by reading code:

- **NEON `VMOVLB`/`VMOVLT` operate on the bottom/top half of each *element
  pair*, not of the vector** as NEON's `VMOVL` does. A stereo S16↔F32
  conversion using them deinterleaved L/R: `100 200 300 400` became
  `100 300 500 700 | 200 400 600 800`. On device that scrambles the channels.
  MVE has no lane permute to undo it; use order-preserving halfword loads.
- **Plain `VMIN`/`VMAX` propagate NaN**, while `_mm_min_ps`/scalar compares
  clamp it, so a NaN encoded to a different value per backend. Use the
  NaN-suppressing forms (`VMINNM`/`VMAXNM`, A64-only — guard for ARM32).
- **There is no rounding convert on MVE or in the ACLE**; the magic add/sub is
  the portable answer.
- **A compile-only gate does not run.** The MVE backend had a compile gate and
  had never executed; the first QEMU run found the deinterleave bug. If a
  backend ships, it runs in CI.

### 14.4 Resampling is not free, and not always present

The audio library does not resample a source file; the engine rate must equal
the file rate. That constraint is invisible until a 44.1 kHz file plays at
48 kHz. A synthesizer sidesteps it entirely — it generates at the render rate —
which is a genuine argument for keeping generation and playback separate.

### 14.5 A gate that cannot fail is not a gate

- `assert` disappears under `-DNDEBUG`. A release lane full of dead assertions
  reported `3/3 passed` for a program with no checks in it. Either keep asserts
  live (`-UNDEBUG`, as the audio library does) or use a `CHECK` macro that
  survives optimisation (`gyrfalcon` does).
- **Prove each gate bites.** Mutate the code — truncate the rounding, floor the
  ring, flip the bit order — and confirm the intended gate goes red and no other
  one does. Do this when writing the gate, not when it matters.
- **Positive-control every negative gate.** A no-allocation gate must first show
  a deliberate `malloc` is counted, or "0 allocations" may mean the hook is not
  installed.

### 14.6 Golden outputs and named gates answer different questions

A golden (a committed hash or blob) says *something moved*. It cannot say
*which property broke*, and when sixteen frames hash to one failure you learn
little. Pair goldens with per-property gates named after the claim they prove,
so a failure names the property. Goldens are also the cheapest regression
detector — keep both.

### 14.7 Footprint must be measured additively

A size gate that measures static RAM and a separate gate that measures buffers
can both pass while their sum exceeds the device. Budget the **sum**, print both
halves on one line so a diff shows which half grew, and charge text to flash
rather than RAM — charging text would fail a device that actually fits.

## 15. Verification plan

Planned gate set, each an independent CTest entry so a failure names the
property:

| gate | proves |
|---|---|
| `oscillator-parity` | every waveform matches a committed reference table; band-limiting stays under a stated alias floor |
| `envelope-states` | all five ADSR states reachable, transitions in order, release to exact zero |
| `envelope-rate-independence` | the same note at two sample rates yields the same shape in seconds |
| `voice-allocation` | free-first, lowest-level, index tie-break; stealing is order-independent |
| `no-alloc` | counting allocator, positive control first, then zero allocations across a full render |
| `determinism` | two contexts, different creation order, byte-identical output |
| `simd-parity` | scalar vs SSE vs NEON vs MVE, 0 LSB on every kernel or a per-kernel stated tolerance |
| `footprint` | additive static RAM + buffers against one budget, both halves printed |
| `frequency-response` | filter −3 dB point within tolerance at several cutoffs |

Presets to match the audio library: `host-debug` (sanitizers), `host-release`,
`host-sse`, `host-neon`, plus a QEMU `cortex-m55` run for MVE.

## 16. Open decisions — owner, before implementation

1. **Name.** `luscinia` is this document's working choice; renaming now costs one
   `git mv` and a pass over the prose. *Luscinia* is the nightingale, the
   canonical generator of structured song, and it pairs deliberately with
   `noctilio`: the bat analyses sound, the nightingale makes it. Names considered
   and rejected: `stridula` ("stridulating" as the act of sound production —
   rejected because in Italian and Spanish *stridula* is a feminine adjective
   meaning shrill, creaky, squeaky, i.e. the opposite of what a synthesizer
   should evoke, and a name that reads as a mistake to any Romance speaker);
   `colibri` (hummingbird — fast oscillation, hovering precision, 7 chars;
   the strongest runner-up); `tettix` (Greek for cicada, 6 chars, a real genus).
2. **Numeric core.** F32 (recommended, §5) or fixed point.
3. **Waveform set.** Three that work, or the six the deleted subsystem claimed?
   Recommendation: three (saw, square, triangle) plus one wavetable slot.
4. **Anti-aliasing strategy.** polyBLEP or mipmapped wavetables (§7). This
   decision is expensive to change later.
5. **Sample playback in V2**, or oscillators only with samples deferred to V3?
   The deleted subsystem's `layers[]` suggests samples were always intended.
6. **Polyphony.** The deleted subsystem claimed 32. The real question is the
   RAM arithmetic: 32 voices × (2 oscillators + envelope + filter state) has to
   fit a budget this engine must declare for itself (§14.7).
7. **Where it eventually lives.** In this repository as a fourth live engine, or
   its own repository if it grows its own release cadence.
8. **Does it own tempo?** This document says no — the caller owns time. Confirm,
   because a sequencer-shaped feature would change that boundary.

## 17. Implementation order (when it is funded)

Emulator first, hardware second, and gate-first within that:

1. `context` + `render` that outputs silence, with the determinism and no-alloc
   gates already in place and already proven to fail when broken.
2. Phase accumulator + one naive oscillator + `oscillator-parity`. Naive first is
   acceptable *only* while the alias gate is knowingly red and the ADR says so.
3. Band-limiting (§7), which turns that gate green. This is the hard part; do it
   before adding a second waveform.
4. Envelope, with the five-state gate and the rate-independence gate.
5. Voice allocation and stealing, with the determinism gate.
6. Filter, with the frequency-response gate.
7. Sample playback, if deferred (decision 5).
8. SIMD, one backend at a time, each with the parity gate at 0 LSB.
9. Footprint gate and the declared budget.

Every step is a commit that leaves the suite green, and no step ships a knob
nothing reads.
