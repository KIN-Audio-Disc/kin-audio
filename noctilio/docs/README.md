# Noctilio documentation

> **Boundary:** these pages own noctilio APIs and codec signatures. Device playback ownership, the player state machine and the generated connection graph live in `site/docs/AUDIO_PLAYBACK_STATE.md` and `site/docs/CONNECTIONS.md`; this image does not compile noctilio.

Start at the [repo README](../README.md) for a short tour and a working
example. These notes are split by what they are for, so you can tell a
usage guide from a decision you should not casually reverse.

## Guides — how to use a part of the engine

| Document | When to read it |
|---|---|
| [ARENA.md](ARENA.md) | You need to run where the heap is forbidden. Covers the two-call API, buffer sizing, refusals, the proof that render allocates nothing, and the paths still on the control-path heap. |
| [MP3_EMBEDDED.md](MP3_EMBEDDED.md) | You need MP3 on the device. Covers the caller-owned instance, byte-source callback, statuses, memory cost, and determinism. |
| [ALBATROSS.md](ALBATROSS.md) | You need a play/pause/position state machine above the track primitives. Covers what it owns and what it deliberately does not. |
| [BEAT_TRACKING.md](BEAT_TRACKING.md) | You need tempo/beat phase for a tempo-matched transition. Covers the causal flux + comb/PLL estimator, its settle time, unlocked state, no-bar-position limit, and why PLP is deferred. |
| [PINGPONG.md](PINGPONG.md) | You need two loaded tracks to alternate automatically with a crossfade. Covers the 0–10 s setting, the host tick contract, why byte sources cannot loop, and the optional beat-phase-aligned hand-off driven by caller-owned beat trackers. |
| [NOCTILIO_SPECTRO_GOLDEN.md](NOCTILIO_SPECTRO_GOLDEN.md) | You are consuming spectrogram tiles and need the cross-target colour contract. |

## Decision record — why the engine is shaped this way

[NOCTILIO_ARCHITECTURE.md](NOCTILIO_ARCHITECTURE.md) is the architecture
decision record (ADR). It records settled choices and the reasoning behind
them: the spectrogram pyramid, the device memory budget, the thread model,
SIMD equivalence, and defects found by earlier gates.

Read it when you are about to change a design decision. It is the authority
when a decision is disputed — a guide may be simplified, but an ADR is kept
so the same argument is not re-litigated.

## Historical audit — not a live contract

[NOCTILIO_WORKLIST.md](NOCTILIO_WORKLIST.md) is the snapshot of a 2026-10-21
audit: findings, their severity, and the order in which they were proposed.
It is useful background and a record of why some things are the way they
are, but it is **not** a list of current work. Check the code and the tests
before treating any item there as open.

## Where the API itself is documented

The public headers are authoritative for signatures and contracts:

- `noctilio_types.h` — shared types, metadata, error codes.
- `noctilio_dsp.h` — DSP primitives.
- `noctilio_playback.h` — lifecycle, rendering, tracks, crossfade, bus.
- `noctilio_codec.h` — file and caller-owned byte-source decoding.
- `noctilio_mp3.h` — embedded MP3 decoder.
- `noctilio_tiles.h` — spectrogram tiles and the PCM source callback.
- `noctilio_transport.h` — the Albatross transport.
- `noctilio_arena.h` — the no-heap lifecycle.

All of them are reachable through `noctilio/noctilio.h`.
