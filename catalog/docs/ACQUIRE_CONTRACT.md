---
kind: contract
---

# Acquire contract — one ingress for file, physical and device-pull

**Status:** design authority, proposed. This change is documentation only: no
runtime type, behaviour, pin, version or release changes are made here.

**Authority:** `FIRMWARE/kin-audio/README.md:69-77` names this repository as the
split continuation of `kin-engines` (migrated at `34a44cdd`), and names
`catalog/docs/AUTHORITY.md` (schema/work rights/playlists) and
`pica/docs/CATALOG.md` (v2 wire and audio-frame sections) as the format owners.
`KIN-AGENTS/docs/RELEASE_CASCADE.md:39-42` still names `kin-engines/kdp/ops/ops.json`
as the *wire* authority; that table governs the release cascade, not the
catalog/acquire noun, and its own scope is stated at lines 3-8 and 27-32. This
doc owns **Acquire only** and defers to those format authorities for bytes it
does not define.

## 1. Principle

1. **Compatibility is part of the device's ethos.** The device plays the
   original lossless/hi-res and broad-format bytes natively wherever it can.
   There is **no blanket normalize-to-MP3** and no acceptance gate that requires
   a transcoded copy.
2. **Original bytes are immutable.** The content address is the SHA-256 of the
   original bytes. A derived artifact is optional, per-asset, explicitly named
   and justified; it never replaces the original or changes its digest.
3. **One Acquire, one canonical asset, one job.** Every accepted source yields
   exactly one `AudioAsset` and exactly one `JobState` carrying the same
   `jobId`. No second progress/state machine may be introduced by a UI, shell
   or sync consumer.
4. **Facts are measured, declarations are labelled.** Probe measurements and
   container tag declarations are separate fields. A filename or tag never
   establishes provenance.

## 2. Accepted source kinds

`SourceKind = 'file' | 'physical' | 'device-pull'` — these three and no others.

| kind | Entry point | "Original bytes" | Locator | Extra required fields |
|---|---|---|---|---|
| `file` | Host file picker | The exact picked file bytes, unmodified | Host path | — |
| `physical` | Capture/rip UI (disc, tape, other medium) | The lossless capture master from the medium; no lossy step is inserted by Acquire | Capture session id | `medium`, `captureProfile` |
| `device-pull` | Device pull/sync request | The bytes read back from the device, verbatim | Device path | `deviceKey`, `deviceGeneration`; `derivedFrom` when those bytes are already a derivative |

## 3. Canonical `AudioAsset`

```ts
type SourceKind = 'file' | 'physical' | 'device-pull';

type SourceRef = {
  kind: SourceKind;
  locator: string;              // host path | capture id | device path
  capturedAt: number;           // safe integer epoch ms
  medium?: string;              // physical only
  captureProfile?: string;      // physical only, lossless by definition here
  deviceKey?: string;           // device-pull only, 8 lowercase hex
  deviceGeneration?: number;    // device-pull only
};

type NativeIntent = {
  codec: string;                // verbatim from the probe
  container?: string;
  sampleRate: number;
  channels: number;
  bitDepth?: number;
  playMode: 'original' | 'adapted';
  reason: 'native-supported' | 'owner-authorized-adaptation';
  deviceCapability?: string;    // id of the capability record that decided it
};

type Provenance = {
  source: SourceRef;
  originalSha256: string;       // 64 lowercase hex of the ORIGINAL bytes
  originalSizeBytes: number;    // safe non-negative integer
  originalPath: string;         // immutable original, host-side
  nativeIntent: NativeIntent;
  derivedFrom?: { sha256: string; artifactPath: string; reason: string };
};

type AudioAsset = {
  sha256: string;               // == provenance.originalSha256
  key: string;                  // first 8 hex of sha256; pica asset id
  sourcePath: string;           // == provenance.originalPath
  provenance: Provenance;       // STRUCTURED, not a free-form string
  probe: AudioProbe;            // measured codec/rate/channels/duration/bytes; tags are declarations
  normalizedPath?: string;      // OPTIONAL derived artifact; absent when the original plays natively
  deviceReady: boolean;         // means "playable as declared by nativeIntent", NOT codec === 'mp3'
  addedAt: number;
  jobId: string;                // the one job that committed this asset
};
```

`AudioProbe` keeps its current shape (`codec`, `sampleRate`, `channels`,
`durationMs`, `sizeBytes`, optional `tags`). `key` follows
`KIN-CONNECT/packages/interconnect/src/audio.ts:71-75` (first four digest bytes).

## 4. Provenance rules

1. `sha256`, `originalSha256` and `originalSizeBytes` describe only the original
   bytes from the chosen source; a derived artifact is hashed separately, if at
   all, and is never substituted into these fields.
2. `originalPath` is never overwritten. `normalizedPath` may exist only when
   `nativeIntent.playMode === 'adapted'` and names a justified, per-asset
   artifact; its absence is a valid, fully accepted asset.
3. `nativeIntent` is resolved at Acquire time against device capability.
   `native-supported` is the default for lossless/hi-res and other broadly
   supported formats. `adapted` requires an explicit owner-authorized reason
   and is not inferred from a codec list.
4. `derivedFrom` preserves lineage for a device-pull of an already-adapted
   artifact: the pulled bytes are the original for this asset, and the ancestral
   digest is named. Pulling never re-encodes.
5. Digest + source identity is idempotent: one content address maps to one
   asset. A second submission is a `duplicate` refusal, not a second asset or
   a second job.
6. Provenance is never inferred from tags, filenames, artwork or collection
   membership.

## 5. The single `JobState` machine

One record shape, one transition function; no UI-local or shell-local state.

```ts
type JobPhase =
  | 'queued' | 'probing' | 'resolving' | 'adapting' | 'committing'
  | 'suspended' | 'done' | 'refused';

type JobState = {
  jobId: string;                // immutable; equals the committed asset's jobId
  source: SourceRef;
  phase: JobPhase;
  progress: number;             // 0..1, non-decreasing within a phase
  assetSha256?: string;         // set once the original is hashed
  checkpoint?: string;          // issued only on suspend; opaque
  refusal?: RefusalReason;      // present iff phase === 'refused'
  detail?: string;              // human-readable reason detail
};
```

| From | Event | To |
|---|---|---|
| `queued` | start | `probing` |
| `probing` | probed | `resolving` |
| `resolving` | resolved (native playable) | `committing` |
| `resolving` | resolved (adaptation authorized) | `adapting` |
| `adapting` | adapted | `committing` |
| `committing` | committed | `done` |
| any non-terminal | suspend | `suspended` (checkpoint issued) |
| `suspended` | resume with matching checkpoint | the phase recorded in the checkpoint, same `jobId` |
| any non-terminal | cancel / codec / size / duplicate / bad resume | `refused` with the named reason |
| `done`, `refused` | any | terminal; no transition |

`resume` never allocates a new job id and never re-hashes a different source.
A refusal is a terminal `JobState`, not a thrown side channel.

## 6. Named refusals

| Reason code | Trigger | Effect |
|---|---|---|
| `ACQUIRE_REFUSE_CODEC` | Probe cannot decode the container/codec, or no native path exists and no owner-authorized adaptation is available | No asset committed; original bytes left untouched |
| `ACQUIRE_REFUSE_SIZE` | Original bytes exceed the declared per-source or device budget, or size is not a safe non-negative integer | No asset committed; no partial copy retained |
| `ACQUIRE_REFUSE_DUPLICATE` | Same `sha256` already in the library, or same `deviceKey`/`key` already present | Idempotent no-op; existing asset and its job unchanged |
| `ACQUIRE_REFUSE_CANCEL` | Operator cancels from any non-terminal phase, including `suspended` | No asset committed; partial derived bytes discarded |
| `ACQUIRE_REFUSE_RESUME` | Resume requested from a non-suspended phase, or checkpoint no longer matches the original bytes/source | `suspended` job is not resumed; no new job created |

Each refusal carries a `detail` string naming the source and the measured value
that caused it. These five codes are the complete refusal vocabulary for
Acquire; other layers keep their own codes.

## 7. End-to-end path

1. **Entry.** Picker → `{kind:'file'}`; capture UI → `{kind:'physical'}` with
   `medium`/`captureProfile`; device view → `{kind:'device-pull'}` with
   `deviceKey`/`deviceGeneration`. The caller passes one `SourceRef` to
   `acquire` and receives a `jobId`.
2. **Job created.** `JobState` enters `queued`; the UI renders this state only.
   The host shell probes and hashes the original bytes; Acquire itself performs
   no I/O.
3. **Resolution.** `probing → resolving`. Codec, size and duplicate checks run
   here; each failure goes straight to the matching terminal refusal.
4. **Native intent.** If the device can play the original, commit with the
   original path and no `normalizedPath`. Otherwise use `adapted` only with an
   owner-authorized reason and pass through `adapting`, retaining the original.
5. **Commit.** `committing → done`; one `AudioAsset` is emitted with its
   provenance and the same `jobId`. The library upserts that asset; per-asset
   job identity is therefore one-to-one.
6. **Downstream.** Sync and playback read the asset's declared playable path
   and `nativeIntent`, never assume `audio/<sha>.mp3`. Cancellation and resume
   follow the transition table; terminal states never mutate.

## 8. Drift and owner decisions (explicitly OPEN)

- `KIN-CONNECT/packages/interconnect/src/audio.ts:22-32` defines `provenance` as
  a string and `deviceReady` as a boolean; lines 66-69 hard-code
  `mp3`/`44100`/2 as device-ready; lines 77-80 hard-code `audio/<sha256>.mp3`.
  These encode the retired normalize-to-MP3 principle. Expressing this contract
  there would change runtime behaviour, so this change leaves that file
  untouched. **Owner must decide when to reconcile it**; until then this doc is
  the authority and the host type is legacy drift.
- `RELEASE_CASCADE.md` still lists `kin-engines` as the cascade's wire step;
  **owner must decide** whether to repoint that table at the split trees. That
  edit is outside this contract.
- `kin-audio` has no `AGENTS.md` (verified by directory listing); naming and
  frontmatter follow its existing `docs/UPPER_SNAKE_CASE.md` convention.

## 9. Scope

Documentation only. No code behaviour, generated view, pin, version, tag,
queue file or release is changed; nothing is committed or pushed.
