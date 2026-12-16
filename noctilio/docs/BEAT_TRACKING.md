# Beat tracking — tempo, phase and beat events

> **In plain terms.** This module listens to a stereo stream and says roughly
> how fast the beat is going and when the next beat happens. It is meant for
> tempo-matched transitions: line up two tracks' beat phases, then crossfade.
> It does **not** know where the bar starts, which beat is "one", or what
> genre the music is. `PINGPONG.md` § "Aligned transitions" shows the
> caller-owned two-instance setup that borrows this tracker for a
> before-EOF hand-off (the host pushes PCM; the engine never does).

Implementation: `include/noctilio/noctilio_beat.h`, `src/dsp/beat.c`.
Gate: `tests/test_beat.c` (`ctest -R test_beat`). All fixtures are generated
in the test — there are no binary dependencies.

## What it does, in order

1. **Mono-downmix and three bands.** Each stereo frame becomes
   `(L+R)/2`, then runs through one of three in-house F32 biquad band-pass
   filters (~250 Hz, ~1.5 kHz, ~5 kHz at 48 kHz). The filters live inside
   the instance; nothing is created at init, in `push` or in `poll`.
2. **Flux.** Each band is half-wave rectified and followed by a fast-attack /
   slow-release envelope (~2 ms / ~30 ms). At each analysis hop (128 frames
   by default, 375 hops/s at 48 kHz) the positive envelope jump is that
   band's onset energy; the three weighted jumps sum into one novelty
   scalar clipped to `0..2`. Silence produces exactly zero novelty.
3. **Comb.** A fixed 1536-hop novelty ring (4.096 s at the default hop)
   scores candidate periods from 180 down to 60 BPM by cross-summing the
   ring with itself. A sub-multiple check prevents a 120 BPM click track
   from locking to 60 BPM, and parabolic interpolation recovers a fractional
   hop period.
4. **PLL.** Once a candidate is strong enough, a period integrator follows
   it; onset intervals refine the period (they alternate 187/188 hops for a
   120 BPM click, so their average is the true 187.5-hop beat). A phase
   accumulator advances each hop and emits one event when it wraps.
   Octave or half-time changes need a 40% score win on three consecutive
   comb evaluations before they take over.
5. **Confidence.** Zero while unlocked, 0.25 at lock, then +0.1875 for each
   of up to four consistent beat intervals (1.0 after four). If onsets
   stop, confidence decays and the tracker unlocks again.

### Why three biquads instead of an RFFT plan

The brief offered either a single reused RFFT plan or three time-domain
bands. The bands were chosen because they are **strictly allocation-free at
every point**: the existing `noctilio_rfft_plan_create()` allocates its
twiddles on the heap and has no lifecycle entry point in this API, so a
caller-owned instance would either leak a plan per `init` or need a second
destroy call. Three biquads plus their envelopes take 6,504 bytes inside the
8,192-byte instance; an RFFT path would additionally need a ~4 KB window,
~4 KB work buffer and ~4 KB spectrum buffer *plus* the heap plan. The band
path is equally deterministic (F32, `-ffp-contract=off`, no libm in `push`)
and keeps `push`, `poll` and `init` honest against `ARENA.md`'s no-heap
render path.

## API

```c
#include "noctilio/noctilio.h"   /* also includes noctilio_beat.h */

static noctilio_beat_instance_t beat;  /* 8,192 bytes, caller-owned */
noctilio_beat_t view;

noctilio_beat_init(&beat, 48000u, NOCTILIO_BEAT_DEFAULT_FRAME_HOP);
noctilio_beat_push(&beat, pcm, frames);        /* any frames count */
while (noctilio_beat_poll(&beat, &view)) {
    /* one event per beat boundary; view.beat_frame is in samples */
}
noctilio_beat_state(&beat, &view);             /* current bpm/phase/confidence */
```

- `noctilio_beat_state_bytes()` returns `NOCTILIO_BEAT_INSTANCE_BYTES`.
- `noctilio_beat_reset()` returns to the unlocked state with the same
  sample rate and hop.
- `noctilio_beat_t` is `{ float bpm, phase, confidence; uint64_t beat_frame; }`.
  `bpm` is 0 while unlocked; `beat_frame` is 0 until the first beat.
- The private state is 6,504 bytes by measurement (`sizeof`), 1,688 bytes
  spare in the 8,192-byte union; `_Static_assert` in `beat.c` fails the
  build if that ever stops fitting. The cross-compiled `dsp_beat.c.o` adds
  **0 bytes** of static `.data`/`.bss` (2,788 bytes of text) — the instance
  is the only RAM storage. The `test_size_budget` gate measured 17,388 bytes
  of headroom in this tree; one 8,192-byte instance placed in device static
  RAM leaves 9,196 bytes (8.98 KiB).
- Supported hop rates: 4..512 hops/s. 48 kHz / 128 = 375 is inside that
  range; a 96 kHz / 128 stream is refused with `NOCTILIO_ERR_PARAM`
  because the fixed ring cannot then span a 60 BPM period plus a two-period
  comb window.

## Honest limits

- **Settle time.** With the default hop the comb needs at least three
  maximum periods (~3 s) and four consistent onsets before it reports full
  confidence. In the host tests, metronome fixtures lock after roughly
  3.5–4 s; do not use the estimate for a transition before then. While
  unlocked, `bpm == 0` and `confidence == 0`.
- **No bar position or downbeat.** Beat phase is periodic with the beat;
  nothing here distinguishes 1 from 3. A syncopated pattern (strong beats
  plus quieter offbeats) is treated as the strong tempo, not as double time.
- **Period range.** 60–180 BPM only. Faster/slower material is out of scope;
  the comb does not guess beyond its candidate range.
- **Causal.** Every decision uses only samples already pushed. There is no
  lookahead, no offline pass and no retroactive correction of past events.
- **PLP is deferred.** The owner-approved first stage is multi-band flux +
  comb/PLL. Causal PLP (Meier et al. 2021) is explicitly a later decision,
  not something this module implements or claims.
- **No literature scores are claimed.** The test suite pins our own
  deterministic fixtures (tempo tolerance, event frame timing, silence,
  ±2% drift, syncopation, chunk invariance, FNV hash). It does NOT assert
  a GTZAN F1 number, an "Essentia PLP" result, or a "sub-millisecond"
  accuracy claim; none of those were verified here, and Essentia has no PLP
  beat tracker to compare against.

## Determinism

`push` processes sample by sample and ends a hop only after exactly
`frame_hop` frames, so a 4096-frame push and 32 × 128-frame pushes produce
byte-identical `noctilio_beat_t` outputs. `test_beat` asserts that for every
event and for the final state; it also pins a 120 BPM event/BPM stream with
an FNV-1a hash.
