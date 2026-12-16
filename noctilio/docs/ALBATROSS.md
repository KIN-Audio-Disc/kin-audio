# Albatross — the noctilio transport contract

> **In plain terms.** "Transport" means the small set of facts that describe
> where a song is: is it playing, and where are we in it. This document says
> what that state machine owns (status, time, key) and what it must never own
> (the queue, storage, artwork, or an audio sink).

Albatross is the transport state machine inside noctilio. It is not a separate
engine, not a queue, not a codec and not a sink. Its public surface is
`include/noctilio/noctilio_transport.h`; this document is the authority for the
semantics that header only names.

The behavioural reference is `KIN-CONNECT/docs/PLAYBACK.md` and
`KIN-CONNECT/docs/STATE.md`. The six statuses and their legal transitions are
ported deliberately: an illegal verb is a no-op, not an error. A transport that
throws because a button was pressed twice is worse than one that ignores it.

## Status table

| from | `play` | `pause` | `stop` | `tick` | `seek` |
| --- | --- | --- | --- | --- | --- |
| `idle` | — | — | — | — | — |
| `loading` | `playing` | — | `idle` | — | `paused` at that position, `ended` at the duration |
| `playing` | — | `paused` | `idle` | advance, `ended` at the duration | move, `ended` at the duration |
| `paused` | `playing` | — | `idle` | — | move, `ended` at the duration |
| `ended` | `playing` at `0` | — | `idle` | — | move, `paused` below the duration |
| `unavailable` | — | — | `idle` | — | — |

`—` means the input value is returned unchanged.

Leaving `ended` for an earlier position is `paused`, never `playing`. Seeking
from `loading` also lands in `paused`: loading means “loaded, not started”, not
“no position”. A scrub must not silently start audio.

## Owned nouns

- `status`: one of the six explicit values above.
- `track`: a canonical `(release_id, track_no)` pair, from pica/weaver. This is
  not a pica record id, a content-addressed audio id, a filesystem path, or a
  KIN Connect string fingerprint.
- `position_ms` and `duration_ms`: signed milliseconds. `-1` means unknown;
  zero means zero. Unknown is never coerced to a finished track.
- `error`: a consumer-defined refusal code when status is `unavailable`.

## Not owned

- queue order, membership, repeat and shuffle — weaver owns these.
- file bytes, pack mounting, art decode, littlefs or HTTP — pica and the hosts.
- wall time — every tick is injected by the caller.
- actual audio rendering — `noctilio_process` and the track primitives.
- sink authority — KIN Connect's takeover machine and each host's player.

## C form

The functions are pure value reducers: they take a state and return the next
state. They do not mutate the caller's struct unless the caller assigns the
result. No allocation, clock, stdio, libm, RNG or callback is permitted. The
link-all and source-set gates in noctilio's CMake and `scripts/engine-sources.mjs`
must include the new source; the transport golden test must pass in every SIMD
lane because it links the same library.

## Web ABI

`wasm/noctilio_web_abi.h` exposes the same transport to WebAssembly as
`nw_transport_*`. Every entry is int32-only at the ABI boundary and forwards
to the C verb below; one module-level state value is updated by assignment.
No second state machine, allocator, clock or callback is added, and none of
the statuses or transitions above change.

| Web export | C form |
| --- | --- |
| `nw_transport_init` | `noctilio_transport_init` |
| `nw_transport_load` | `noctilio_transport_load` (track key + int32 duration) |
| `nw_transport_play` | `noctilio_transport_play` |
| `nw_transport_pause` | `noctilio_transport_pause` |
| `nw_transport_stop` | `noctilio_transport_stop` |
| `nw_transport_tick` | `noctilio_transport_tick` |
| `nw_transport_seek` | `noctilio_transport_seek` |
| `nw_transport_report_duration` | `noctilio_transport_report_duration` |
| `nw_transport_unavailable` | `noctilio_transport_unavailable` |
| `nw_transport_status` | `noctilio_transport_status` |
| `nw_transport_has_track` | `noctilio_transport_has_track` |
| `nw_transport_release_id`, `nw_transport_track_no`, `nw_transport_position_ms`, `nw_transport_duration_ms`, `nw_transport_error` | read the corresponding `noctilio_transport_state_t` field |

Mutators answer `NOCTILIO_OK` even when the state machine ignores an illegal
verb: that is a no-op, not an ABI error. Nonsense arguments answer
`NOCTILIO_ERR_PARAM` and leave the state untouched: negative `tick`/`seek`,
`track_no` below 1 or above `UINT16_MAX`, `release_id` below 0, a duration
below `-1`, and an error code outside `0..UINT16_MAX`. `duration_ms == -1`
stays the unknown value. Readbacks never fail; an int64 position beyond
`INT32_MAX` is reported clamped, never wrapped. `nw_transport_error` is the
transport's own refusal code, not the result of the last ABI call.

## Versioning

The transport is an additive public ABI inside noctilio. Its first release is
governed by the normal noctilio version header and annotated tag; no separate
version number or wire format is introduced. Changing a status value, a field
order, or an illegal-transition result is an ABI break. Adding a verb is a
minor change and must come with golden vectors.
