# Luscinia — the synthesizer engine

> **Status: reserved.** This folder holds a specification, not an implementation.
> There is no code here yet, and nothing in this repository links against it.

Luscinia is the nightingale. The engine is named for the bird, not for a
family: a nightingale is the canonical generator of complex, structured song,
which is what a synthesizer is. The pairing with `noctilio` is deliberate — the
bat builds a picture of a sound that already exists; the nightingale makes the
sound in the first place. (Convention in this repository is one taxonomic name
per engine: `gyrfalcon`, `noctilio`, `nautilus`, `arachnid`. Different families,
no two engines sharing a domain metaphor.)

## What it will be

An oscillator-and-envelope synthesizer: wavetable oscillators, a real
sample-playback path, ADSR envelopes, per-voice filtering, polyphonic voice
allocation with a deterministic stealing policy, and pitch/level modulation —
all integer-or-F32 deterministic, allocation-free in the render path, and
ticking on an explicit caller-supplied delta so identical input produces
byte-identical output on every host and every SIMD backend.

## Why it exists at all

`noctilio` carried a 32-voice subsystem for a while. It was deleted on
2026-10-23, and the post-mortem is worth reading before writing a line here —
it is the reason this engine exists as a separate thing rather than as a
corner of the audio library. The full account, including what to carry forward
and what to never repeat, is in
[`docs/LUSCINIA_ARCHITECTURE.md`](docs/LUSCINIA_ARCHITECTURE.md).

The short version:

- there was no synthesis code in it — no oscillator, no phase accumulator, no
  wavetable, no sample read, no per-sample envelope advance;
- the advertised five-state envelope had three reachable states, and the
  coefficient it computed was consumed by nothing;
- its rate was hardcoded to 48 kHz against a configurable engine rate;
- it published `NOCTILIO_MAX_VOICES` and a `max_voices` config field that no
  code read.

Eight hundred lines of scaffolding around an absent instrument. Deleting it
freed 7,584 bytes of static RAM and, more importantly, removed a claim the
repository could not support. Writing the real thing belongs in an engine whose
entire scope is synthesis.

## Scope

| Surface | Status |
|---|---|
| Oscillators, wavetables, envelopes, voice allocation, per-voice filter | **specified, not implemented** |
| Sequencing, transport, song/pattern data | **not in scope** — a consumer owns time |
| Mixing and bus routing | **not in scope** — hand frames to the audio library |
| Codec, file I/O, resampling | **not in scope** — a leaf engine does not do I/O |
| Audio hardware | **not in scope** — behind the platform's shim |

## Non-negotiables (inherited, and earned)

These are the same rules the other engines live under, restated here because
a synthesizer is where they are easiest to break:

- **Deterministic per tick.** No wall clock inside the engine. State advances
  on an explicit integer tick delta; the same tick sequence produces
  byte-identical output on any host.
- **No heap in the render path.** Bounded, caller-owned state. Proved with a
  counting-allocator gate that first proves *it* is live, then asserts zero.
- **No vendor SDK, no I/O, no globals.** A file-scope mutable symbol is a bug.
- **Wide with `int64_t`, never `long`.** The target is ILP32; `long` is 32 bits
  there. This defect has already shipped once in this repository.
- **Every gate must be able to fail.** An assertion compiled away by `-DNDEBUG`
  is not a gate. Mutate the code and confirm the gate goes red before
  believing it.

## Gate (proposed)

```
cmake --preset host-debug && cmake --build build/host-debug && ctest --preset host-debug
```

with `host-sse`, `host-neon` and `host-release` alongside, matching the audio
library's preset set.

## Read next

- [`docs/LUSCINIA_ARCHITECTURE.md`](docs/LUSCINIA_ARCHITECTURE.md) — the V2
  specification, the post-mortem, the inherited engine knowledge, and the open
  decisions that need an owner before implementation starts.
