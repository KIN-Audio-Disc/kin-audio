# Ping-pong — two tracks, one automatic hand-off

> **In plain terms.** You load two tracks into slots 0 and 1, tell noctilio
> which one starts and how long the crossfade should be, and then render.
> When the playing track runs out, noctilio rewinds the other one and either
> cuts straight to it or fades between them. When the playing track runs out
> again, it comes back. If you give it two beat trackers, it can instead
> start that hand-off a moment *before* the end, when the two tracks' beats
> line up. That is the whole feature: no pins, no cascade, no leafOS
> involvement.

Implementation: `include/noctilio/noctilio_pingpong.h`, `src/core/pingpong.c`.
Gate: `tests/test_pingpong.c` (`ctest -R test_pingpong`). All WAV fixtures,
including the two click tracks, are generated in memory by the test and
written to per-process temp files; no binary fixture is committed.

## What it does

The controller is a small host-driven state machine on top of the existing
track, event and crossfade APIs. It changes no DSP and owns no audio buffer.

1. `noctilio_pingpong_start()` checks the config and engine state, drains
   stale completion bits, rewinds both slots and starts the chosen track.
2. The host renders and, once after each `noctilio_process()` (or after a
   batch of renders), calls `noctilio_pingpong_tick()`.
3. `tick()` drains the sticky event mask. On EOF of the **current source**
   with no fade in progress, it rewinds the other slot with
   `noctilio_track_stop()` — that rewind is what makes each replay start at
   frame 0 — and either plays the destination directly or starts a crossfade
   from the current track into it.
4. When the fade's `CROSSFADE_DONE` bit arrives, `tick()` promotes the
   destination to current. The next EOF starts the hand-off back.

Only the current source's EOF can act. An EOF from the other slot, and events
that cannot act in the current fade state, are cleared when drained and
discarded — that is deliberate, so no later tick can re-act on a stale bit.
Repeated ticks with no new render return 0 and trigger nothing. A failure to
start the configured fade falls back to a direct switch instead of leaving
the engine with a stopped source and no completion event. `stop()` aborts an
in-flight fade, stops both tracks and resets the state; `shutdown()` does the
same, so a re-init cannot inherit the previous project's current track.

## The setting: off to 10 seconds

`fade_ms` is a `uint32_t` in milliseconds:

| Value | Meaning |
|---|---|
| `0` | **Off** — direct cut on EOF, no crossfade object is started |
| `1 .. 9999` | Linear/EQUAL_POWER/EXPONENTIAL crossfade of that many ms |
| `10000` | Maximum, 10 seconds; above this `start()` returns `NOCTILIO_ERR_PARAM` |

The curve is one of `NOCTILIO_CROSSFADE_LINEAR`,
`NOCTILIO_CROSSFADE_EQUAL_POWER` or `NOCTILIO_CROSSFADE_EXPONENTIAL`. The
duration is the engine's crossfade duration, not a beat count: 1000 ms at
48 kHz is 48,000 fade frames, regardless of track tempo.

For a future leafOS settings byte, represent the range as 0–100 hundredths
of the maximum (`byte = fade_ms / 100`, host restores `fade_ms = byte * 100`):
`0x00` is off, `0x64` is 10,000 ms, 100 ms per step.

## Host usage

```c
#include "noctilio/noctilio.h"   /* umbrella includes noctilio_pingpong.h */

noctilio_config_t cfg = { 48000u, 128u, 2u };
noctilio_pingpong_config_t pp = {
    .start_track = 0u,
    .fade_ms = 1000u,           /* 0 = off; max 10000 */
    .curve = NOCTILIO_CROSSFADE_EQUAL_POWER,
};

noctilio_init(&cfg);
noctilio_track_load(0u, "intro.wav");
noctilio_track_load(1u, "verse.wav");
noctilio_pingpong_start(&pp);

for (;;) {
    noctilio_process(out, frames);
    uint32_t transitions = noctilio_pingpong_tick();  /* once per render */
    (void)transitions;  /* optional: log, UI, analytics */
}
/* on exit */
noctilio_pingpong_stop();
noctilio_shutdown();
```

Do not call `noctilio_drain_events()` elsewhere while the controller is
active: the mask is a single sticky word, and a second consumer would steal
the EOF/DONE bits the controller needs. `current_track()` and `active()` are
plain observers and may be read at any time.

## Web / wasm bridge (`nw_pingpong_*`)

The wasm ABI (`wasm/noctilio_web_abi.h`) flattens the config into scalars —
**no struct pointer crosses the ABI**:

```js
nw_pingpong_start(start_track, fade_ms, curve); // 0..1, 0..10000, 0..2
nw_pingpong_stop();                             // NOCTILIO_OK (0)
nw_pingpong_status();                           // -1 inactive; 0/1 = current track
nw_pingpong_tick();                             // 0/1/2 transitions
```

`start_track` is 0 or 1; `fade_ms` is 0 (direct cut) through 10000
(`NOCTILIO_PINGPONG_MAX_FADE_MS`); `curve` is 0/1/2 for LINEAR / EQUAL_POWER /
EXPONENTIAL. Out-of-range scalars return `NOCTILIO_ERR_PARAM` (2) as int32
**before** any state change (even if the engine is not initialised). Other
`start` failures are the engine's error code; `stop` always returns OK.
The controller adds no second state machine — these are thin wrappers over
the same C functions described above.

> **!!! CORRECTNESS HAZARD: NEVER call `nw_events()` in the same quantum as
> `nw_pingpong_tick()` while ping-pong is active. !!!**
> `nw_pingpong_tick()` is the **sole** consumer of
> `noctilio_drain_events()` while active. The engine exposes **one** sticky
> event mask. If the host also drains it through `nw_events()` after
> `nw_process()`, the two consumers race for the same EOF / CROSSFADE_DONE
> bits: whichever drains first swallows the transition, the controller sees
> nothing, and the hand-off is **silently lost** (no error, just a track that
> stops or loops wrongly). Call exactly one drain per render quantum:
> `nw_pingpong_tick()` when `nw_pingpong_status() !== -1`, otherwise
> `nw_events()`. Never both.

```js
nw_process(chunk);
if (nw_pingpong_status() !== -1) {
  const transitions = nw_pingpong_tick(); // sole drain while active
  // ...log/UI only; do NOT call nw_events() here
} else {
  const events = nw_events();             // normal completion polling
}
```

The parity test (`tests/wasm/parity.test.mjs`) asserts the export surface,
ABI validation, status transitions and that a tick before EOF reports zero
transitions without polling `nw_events()`.

## Honest limit: sources must be seekable

`noctilio_track_stop()` rewinds the decoder to frame 0 through
`noctilio_decode_seek()`. Path-loaded WAV tracks can seek, so they are the
supported looping case. A track loaded with `noctilio_track_load_source()`
uses the caller-owned byte decoder, whose `noctilio_decode_seek()` returns
`NOCTILIO_ERR_NOT_IMPLEMENTED`: its bytes are forward-only. `track_stop()`
still resets the public position to 0 and re-arms the tape/vocoder state,
but the source cursor cannot actually go back, so that track will not replay
from the beginning. Use path-loaded, seekable WAV sources for ping-pong.

## Aligned transitions (optional)

For a tempo-matched pair, you can let the hand-off start slightly **before**
EOF, when both tracks' beat phases agree. Nothing becomes automatic: you opt
in, and you own the beat trackers.

**Who feeds the beats.** Create two `noctilio_beat_instance_t` objects in
your own memory (8,192 bytes each), initialise them with the same sample
rate and hop, and attach one per track with `noctilio_pingpong_set_beat()`.
While rendering, push each track's **own** PCM into **its** instance with
`noctilio_beat_push()`. The controller never pushes audio into a tracker,
never allocates or copies an instance, and keeps no instance of its own —
there is no room for 16 KiB of new static RAM on the device. `NULL` detaches.
The instances must stay alive while attached.

**What counts as aligned.** `noctilio_pingpong_set_alignment()` takes
`{enabled, sample_rate, window_ms, phase_tolerance, min_confidence,
bpm_tolerance}`. `window_ms` is the lookahead: alignment is considered only
while the current source has between one frame and
`sample_rate * window_ms / 1000` frames left. The wrapped beat-phase distance
`min(|phaseA-phaseB|, 1-|phaseA-phaseB|)` must be at most
`phase_tolerance` (a fraction of a beat, 0..0.5). Both trackers must also be
locked (`bpm > 0`) with confidence at least `min_confidence` (0..1), and
their BPMs must differ by at most `bpm_tolerance`. `aligned=false` restores
the original immediate-EOF behaviour; an all-zero config is the default.
The settings can change while running. Changing them or attaching/detaching
an instance cancels the current decision.

**What happens when it fires.** The destination is rewound with
`noctilio_track_stop()` and the same fade (or direct cut when `fade_ms == 0`)
starts as on EOF. `noctilio_pingpong_tick()` reports one transition; the
current track does not change yet while a fade is pending. The source's EOF
later in the fade is ignored, and `CROSSFADE_DONE` promotes the destination.
A one-shot latch stops a second alignment in the same hand-off; it is
released by `CROSSFADE_DONE`, or once the replacement source is outside the
lookahead window. `noctilio_pingpong_alignment_status()` lets a host read the
last decision and the phase/BPM deltas (any pointer may be `NULL`) without
affecting state.

**Fallback rule.** Alignment is best-effort, never a deadline: if the two
trackers are still unlocked, too far apart in phase or tempo, or if the
window passes without a match, the ordinary end-of-source hand-off still
happens. No error is reported for a failed match. This is beat-*phase*
alignment only: there is no downbeat, bar position or guarantee that a fade
ends on a musical phrase boundary.

```c
static noctilio_beat_instance_t beat[2];   /* caller-owned, 8 KiB each */
noctilio_pingpong_alignment_t align = {
    true, 48000u, 500u, 0.08f, 0.9f, 1.0f
};

noctilio_beat_init(&beat[0], 48000u, NOCTILIO_BEAT_DEFAULT_FRAME_HOP);
noctilio_beat_init(&beat[1], 48000u, NOCTILIO_BEAT_DEFAULT_FRAME_HOP);
noctilio_pingpong_set_beat(0u, &beat[0]);
noctilio_pingpong_set_beat(1u, &beat[1]);
noctilio_pingpong_set_alignment(&align);

for (;;) {
    noctilio_beat_push(&beat[0], track0_pcm, track0_frames);
    noctilio_beat_push(&beat[1], track1_pcm, track1_frames);
    noctilio_process(out, frames);
    (void)noctilio_pingpong_tick();
}
```

The host tests pin these exact numbers: a 500 ms window at 48 kHz (24,000
frames), phase tolerance 0.08 beat (40 ms at 120 BPM), minimum confidence
0.9 and BPM tolerance 1.0. Two 120 BPM click tracks with a 480-frame phase
offset cross at a measured phase delta of about 0.02 (well inside 0.08);
with alignment disabled, with one tracker never fed (confidence 0), or with
120 versus 140 BPM (delta about 20), the switch happens only at EOF. The
compile-time checks in `tests/test_pingpong.c` and CTest's `test_size_budget`
hold the line on static RAM.
