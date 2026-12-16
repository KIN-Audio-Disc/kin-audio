# noctilio — the static-arena variant

> **In plain terms.** Most programs ask the operating system for memory as
> they go; the device does not always have that luxury. In arena mode the
> application hands noctilio one block of memory and the engine promises not
> to allocate during init, render or shutdown. The API is two calls. The rest
> of this document is the sizing rule, the proof that the promise holds, and
> an honest list of the paths that still allocate on the control path.

`noctilio_init()` puts four scratch buffers on the heap at init. That is the
right trade on a host. On a target whose memory map is fixed at link time it is
a disqualification: the engine cannot start at all.

This document states the alternative that exists in the tree today: the caller
supplies one buffer, noctilio carves the same four regions out of it, and the
init / render / shutdown path allocates nothing.

- API: `include/noctilio/noctilio_arena.h` (installed with the rest of
  `include/noctilio/`)
- Implementation: `src/core/arena.c`
- Gates: `tests/test_arena.c` (sizing, refusals, golden render, zero
  allocations) and the `test_arena_purity` CTest entry (symbol level)

Nothing in the DSP moved. The storage moved.

---

## 1. Why leafOS needs this

leafOS's core is defined as allocation-free, and that is a rule with a
citation, not a preference:

- `leafos/AGENTS.md:19-23` — "**Integer only.** No `float`, no `double`, no libm
  (`exp`, `log`, `sin`, `pow`), **no heap allocation**, no RNG."
- `leafos/docs/OS_MODEL.md:19` — "leafos::core   pure integer state machine ←
  no clock, **no heap**, no IO, no vendor"
- `leafos/docs/KERNEL.md:87` — "No wall clock, **no heap**, no float, no vendor
  SDK."

An engine that calls `malloc()` at init cannot run under that rule no matter
what it does afterwards — the first call is already a violation. noctilio is
float DSP (it is the audio path, not the core state machine), but its *storage*
has to come from the caller like everything else on that target: static `.bss`,
sized at build time, owned by the platform layer.

Before this change there was no way to satisfy that. A host could only decide
how big the heap was and hope.

## 2. The API

```c
/* How many bytes does this config need? */
size_t noctilio_arena_bytes(const noctilio_config_t *config);

/* Initialise on caller memory instead of the heap. */
noctilio_err_t noctilio_init_with_arena(const noctilio_config_t *config,
                                        const noctilio_arena_t *arena);

/* Which storage is live? (diagnostics; the engine never needs it) */
bool noctilio_arena_active(void);
```

`noctilio_arena_t` is `{ void *base; size_t bytes; }`. Ownership stays with the
caller for the engine's whole lifetime: the engine writes the buffer and never
frees it. `noctilio_shutdown()` clears the four pointers and leaves the memory
alone.

`noctilio_init()` is unchanged and still the heap path; `noctilio_init_with_arena()`
is the same lifecycle body with a different scratch source
(`src/core/engine.c:35`, `noc_engine_start()`), so the two paths cannot drift
apart in what they configure.

## 3. The requirement

**48 kHz, 128 frames, 2 tracks: 7744 bytes.**

Measured by the gate, not by arithmetic on paper:

```
$ ./build/host-debug/test_arena
test_arena: static-arena variant (noctilio_arena.h)
  base config (48000 Hz, 128 frames, 2 tracks): 7744 bytes
  (256 frames: 14912 bytes)
```

The four regions are the four buffers `noctilio_init` used to malloc, with the
same frame counts (`NOCTILIO_ARENA_*_FRAMES`, `noctilio_arena.h:75-77`):

| region          | frames      | bytes | offset |
| --------------- | ----------- | ----- | ------ |
| `mix_buf_a`     | `f`         | 1024  | 0      |
| `mix_buf_b`     | `f`         | 1024  | 1024   |
| `bus_tape_buf`  | `4f + 8`    | 4160  | 2048   |
| `pitch_tmp`     | `f + 64`    | 1536  | 6208   |
| **total**       |             | **7744** |     |

(`f = 128`, `sizeof(noctilio_stereo_f32_t) == 8`.) `mix_buf_a` and `mix_buf_b`
are separate regions because the resampler's output must be distinct from its
input; `4f + 8` is the master tape-speed inner area at the maximum bus speed
(4.0x) plus the interpolation neighbour and the progress guard.

The requirement is a function of `buffer_frames` **only**. Sample rate and
track count do not enter it — the regions are frame counts, not time or
channel counts — so a host that re-inits at 192 kHz needs the same buffer, and
`test_arena` asserts that (`test_size_query_and_static_sizing`).

## 4. The alignment rule

`NOCTILIO_ARENA_ALIGN` is **16 bytes** (`noctilio_arena.h:56`). A base that is
not a multiple of 16 is refused with `NOCTILIO_ERR_ARENA_MISALIGNED`.

Why 16:

- it is a whole number of `noctilio_stereo_f32_t` (8 bytes), so no region can
  be handed a float pointer straddling two frames;
- it covers every scalar the render path loads from these regions, including
  `double` and `uint64_t` on the 32-bit ARM target (8-byte alignment there),
  with headroom for a vector load;
- every region is padded up to the same multiple
  (`NOCTILIO_ARENA_ALIGN_UP`), so a 16-aligned base keeps all four
  sub-buffers 16-aligned for free.

That last point is a hand-checked invariant, not a hope: `src/core/arena.c:32-41`
carries `_Static_assert`s that the alignment is a power of two and at least
`_Alignof(noctilio_stereo_f32_t)`, `_Alignof(double)` and `_Alignof(void *)`.
A wrong number fails the build instead of faulting on the target.

## 5. Sizing the buffer statically

The size query has a compile-time twin, evaluated from the same macros, so a
host never needs the engine's runtime to plan its SRAM:

```c
#include "noctilio/noctilio.h"

/* .bss, 16-aligned, exactly the requirement. NOCTILIO_ARENA_SIZE() is an
 * integer constant expression, so this is a static array, not a VLA. */
static _Alignas(NOCTILIO_ARENA_ALIGN) unsigned char
    g_engine_scratch[NOCTILIO_ARENA_SIZE(128u, sizeof(noctilio_stereo_f32_t))];

static void platform_audio_start(void) {
    noctilio_config_t cfg = { .sample_rate = 48000, .buffer_frames = 128,
                              .max_tracks = 2 };
    noctilio_arena_t arena = { g_engine_scratch, sizeof g_engine_scratch };

    if (noctilio_init_with_arena(&cfg, &arena) != NOCTILIO_OK) {
        /* named error: see §6. Nothing was configured. */
    }
}
```

The two spellings are checked against each other, not assumed equal:
`test_arena.c:214-217` asserts

```
noctilio_arena_bytes(&cfg) == NOCTILIO_ARENA_SIZE(K_BUF, sizeof(noctilio_stereo_f32_t))
noctilio_arena_bytes(&cfg) == sizeof(s_scratch)   /* the static array above */
noctilio_arena_bytes(&cfg) == 7744
```

A host that would rather compute at runtime keeps using
`noctilio_arena_bytes(&cfg)` — it returns 0 for exactly the configs
`noctilio_init()` rejects (`sample_rate == 0`, `buffer_frames == 0`, NULL), so
"no requirement" is never confused with "small requirement".

The object is small: cross-compiled for Cortex-M55 the whole TU is
**528 bytes text, 0 bytes data, 8 bytes bss** (the `s_arena` descriptor):

```
$ arm-none-eabi-size build/host-debug/tests/size_gate/core_arena.c.o
   text    data     bss     dec     hex filename
    528       0       8     536     218 core_arena.c.o
```

## 6. Refusals: a rejected arena changes nothing

Four conditions are checked in `noc_scratch_check()` (`src/core/arena.c:106`),
which writes nothing. They run **before** `noctilio_shutdown()` and before the
engine singleton is memset (`src/core/engine.c:49-53`, ahead of `noctilio_shutdown()` at `:62` and the memset at `:64`),
which is what makes
"changes nothing" an ordering property rather than a promise:

| condition                                | error                          |
| ---------------------------------------- | ------------------------------ |
| `config`/`arena` NULL, `base` NULL, bad config | `NOCTILIO_ERR_PARAM`     |
| `[base, base+bytes)` intersects `g_noc`   | `NOCTILIO_ERR_ARENA_OVERLAP`   |
| `base % 16 != 0`                          | `NOCTILIO_ERR_ARENA_MISALIGNED` |
| `bytes < noctilio_arena_bytes(config)`    | `NOCTILIO_ERR_ARENA_TOO_SMALL` |

Overlap is tested before alignment on purpose: a pointer into the engine
singleton is usually not 16-aligned either, and "misaligned" would be a
misleading name for "you handed the engine its own live state". The range is
checked against the engine singleton *and* against the arena's own descriptor
(`src/core/arena.c:125-126`) — carving over that record would break the thing
that stops `noctilio_shutdown()` from freeing caller memory. The range test
is subtraction-based (`src/core/arena.c:81`) so a caller-supplied size cannot
wrap the bound and hide an overlap.

The errors are appended to `noctilio_err_t` (`noctilio_types.h:186-194`), so
every pre-existing value is unchanged — including `NOCTILIO_ERR_NOT_IMPLEMENTED == 7`,
which `tests/wasm/parity.test.mjs` asserts.

What "changes nothing" means, and what `test_arena` checks:

- **cold engine** — still `noctilio_is_initialised() == false`, all four scratch
  pointers still NULL, `noctilio_arena_active() == false`. Never half-attached.
  (`test_refuse_too_small`, `test_refuse_misaligned`,
  `test_refuse_overlap_with_core_state`, `test_refuse_bad_arguments`)
- **running engine** — still initialised, still heap-backed, the four scratch
  pointers are bit-identical to before the refusal, and it renders the next
  block normally. (`test_refusal_leaves_running_engine_intact`)

Re-initialising on the arena follows the same re-init contract as
`noctilio_init`: init-on-initialised is shutdown-then-init, the buffer is
re-carved, a smaller config fits, and a larger one is refused without touching
the running engine (`test_reinit_on_arena`).

## 7. Proof the DSP is unchanged

The arena is a relocation of storage, so the output must be byte-identical. It
is pinned twice.

**The golden hash.** A fixed scenario — decode a deterministic WAV, 2048 frames
at defaults, master tape 2.0x, master tape 0.5x, track pitch +7 semitones
(vocoder), bus gain + balance — hashed with FNV-1a 64 over every rendered
sample, is a committed constant captured from the pre-arena tree:

```
noctilio render golden fnv1a64 = 0x982c93821e6ff115
```

`test_golden_render_unchanged` asserts it on the heap path (history did not
move) **and** on the arena path, and additionally asserts the two runs agree
with each other:

```
$ ./build/host-debug/test_arena
  golden fnv1a64: heap=0x982c93821e6ff115 arena=0x982c93821e6ff115 (committed 0x982c93821e6ff115)
  PASS: test_golden_render_unchanged
```

The scenario deliberately covers all four regions: `mix_buf_a`/`mix_buf_b`
(decode + resampler staging), `bus_tape_buf` (the 2.0x and 0.5x master tape
inner loop) and `pitch_tmp` (the +7 semitone vocoder).

**The existing CTest suite.** Unchanged and all passing, before and after
(`ctest --preset host-tests`, host-debug and host-release):

```
before: 32/32 tests passed  (no test_arena, no test_arena_purity)
after:  34/34 tests passed
```

The Node/wasm parity gate is *not* part of that count and does not currently
run at all — see §10, which is a contract boundary, not a DSP result.

`tests/test_no_alloc.c` still passes unmodified: it requires
`noctilio_init()`'s heap path to be seen by the counting allocator, and that
path is still there and still allocates the same four blocks.

## 8. Proof the arena lifecycle cannot allocate

Two gates, because they answer different questions. What they prove is the
**init / render / shutdown** path — `noctilio_init_with_arena`, any number of
`noctilio_process` calls, `noctilio_shutdown`. They do **not** prove that the
whole library is heap-free, and it is not: the vocoder, the path-based file
codec and the spectrogram engine still allocate on the control path, all of it
listed in §9.
No gate below should be read as claiming otherwise.

### 8a. Runtime — `test_arena` (counting allocator, lifecycle only)

`tests/noc_alloc_hook.c` interposes `malloc/calloc/realloc/free` in the test
binary; the library is static, so its calls resolve to the counter. The test
refuses to trust a zero before proving the hook is live (it checks that the
*heap* init is counted, and that a deliberate `malloc(16)` inside the gated
window counts exactly 1), then:

```
  PASS: test_arena_lifecycle_allocates_nothing (init + render + shutdown allocated 0 times; hook: strong malloc/calloc/realloc/free override forwarding to malloc_zone_* on the default zone)
```

Covered: `noctilio_init_with_arena`, 4096 frames of rendering, and
`noctilio_shutdown`. Zero allocations in all three.

### 8b. Symbol level — `test_arena_purity`

A runtime test cannot prove a *branch* is unreachable from the device. This gate
scans the archive's undefined symbols per object (`nm -u libnoctilio.a`,
generated script `arena_purity.cmake` from `noctilio/CMakeLists.txt`, same shape
as kestrel's `library-purity`) and constrains **every** object, not just the
core ones:

```
$ ctest -R arena_purity -V
3: -- arena-purity: 15 allocator reference(s) in the archive, all inside the allowlist (arena heap branch, fft plans, vocoder, file codec, spectro planes); the core lifecycle + dsp primitives reference none
```

The rule is an allowlist with a stated reason per entry
(`CMakeLists.txt:266-296`):

| object | may reference | why |
| --- | --- | --- |
| `arena.c.o` | `malloc`, `free` **only** | `noc_scratch_malloc()`, the heap branch |
| `fft.c.o` | any allocator | FFT plan twiddles, control path (`src/dsp/fft.c:37`) |
| `pitch.c.o` | any allocator | vocoder context + per-channel planes (`src/dsp/pitch.c:237`, `:259-277`) |
| `codec.c.o` | any allocator | file codec context (`src/codec/codec.c:226`, `:401`) |
| `spectro.c.o`, `spectro_refine.c.o` | any allocator | spectrogram planes, own subsystem + own budget knob (`src/spectro/spectro.c:259-288`) |
| **everything else** | **none** | includes `engine.c.o`, `track.c.o`, `mixer.c.o`, `bus.c.o`, `crossfade.c.o` and every dsp primitive (`filter`, `resample`, `window`, `gain`, `dsp_backend`, `spectro_cache`, `spectro_column`, `mp3_embedded`) |

So `src/dsp` and `src/codec` are **inside** the gate's view, not outside it: a
`calloc` in `dsp/gain.c` or `dsp/resample.c` fails the gate even though the
allowlisted `dsp/fft.c` may allocate. What the gate cannot see is what a
*callee* does — `track.c` calls `noctilio_pitch_create()` and `bus.c` calls it
too, so those objects reference no allocator while the call still reaches
`calloc` deeper in the library. That is exactly the §9 boundary, and it is why
the gate's claim is "the arena lifecycle's own objects cannot allocate", not
"nothing reachable from the arena allocates".

The gate is not vacuous in either direction. Verified against synthetic
archives:

- `calloc` in a `gain.c.o` member (a dsp primitive, previously outside any
  scan) →
  `arena-purity: allocator referenced outside the allowlist: gain.c.o: calloc`
- `calloc` in `arena.c.o` →
  `arena.c.o: calloc (the heap branch takes malloc/free only)`
- `malloc` missing from `arena.c.o` → the branch the gate is written against
  has moved; fail deliberately rather than silently
- no allocator symbol anywhere, or a missing core/allowlist object → the scan
  is blind; fail rather than return a false green

Taken together: 8b says the only allocator symbols the lifecycle objects
reference are `malloc`/`free` in `noc_scratch_malloc()`, and 8a says that
function is not called on the arena path. Neither says the vocoder or the file
codec is heap-free — see §9.

## 9. What this does **not** cover

The scope of this change is `noctilio_init`'s four buffers, and the gates above
are scoped to exactly that. Allocations remain in the library, all on the
control path, never in a render:

| allocation | where | why it is still there |
| --- | --- | --- |
| the file codec context (`calloc`) | `src/codec/codec.c` — `noctilio_track_load()` only | Opening a PATH needs a heap-allocated decoder context. `noctilio_track_load_source()` and `noctilio_decode_open_source()` do not use this branch: the context (including its fixed byte-staging buffer) sits in the caller's `noctilio_codec_instance_t`, fed by the caller's read callback — no path, no stdio, no heap. Scope: WAV S16 PCM only, forward-only (no seek). MP3 is deliberately NOT routed through that API; it stays on the separate caller-owned `noctilio_mp3_*` path (`src/codec/mp3_embedded.c:17`, `docs/MP3_EMBEDDED.md`). |
| the vocoder context (`calloc`) and its per-channel planes | `src/dsp/pitch.c:237`, `:259-277` — reached by **two** callers: `noctilio_track_set_pitch()` (`src/core/track.c:251`, create at `:278`) and `noctilio_bus_set_pitch()` (`src/core/bus.c:350`, create at `:371`) | Created lazily on the control path by design. A heap-free host runs the arena with pitch at 0 on both paths (the render path then bypasses the vocoder entirely); routing it through the arena is a separate change with its own size question. |
| FFT plan twiddles | `src/dsp/fft.c:37`, `:165` | Allocated by `noctilio_fft_plan_create()` / `noctilio_rfft_plan_create()`, which the vocoder owns. Same story as the vocoder: control path, not the render path. |
| the spectral tile engine's planes | `src/spectro/spectro.c:259-288`, `src/spectro/spectro_refine.c:138-145` | A separate subsystem with its own init and its own `sram_budget_bytes` knob; not part of the playback engine's init scratch. |

These are precisely the objects §8b allowlists, which is the point: the gate
names them rather than leaving them unwatched, and it fails if any *other*
object starts allocating.

What is true, and measured: none of these is reached from
`noctilio_init_with_arena`, a bare render, or `noctilio_shutdown` — that is what
8a measures and 8b constrains. What is not true, and was overstated in an
earlier draft of this document: that "no malloc is reachable when the arena
variant is used". A host that calls `noctilio_track_load()` (the path loader)
or sets pitch on a non-zero semitone count still reaches the allocator. A
heap-free host loads WAV tracks through `noctilio_track_load_source()` with a
caller-owned instance and byte callback, uses `noctilio_mp3_*` for MP3, and
leaves pitch at 0.

## 10. The web build

**State: not wired, by contract.** `src/core/arena.c` is a new `src/*.c` file,
and both wasm source lists are the repository's own gate against exactly that —
`scripts/build-noctilio-wasm.mjs` mirrors `add_library(noctilio ...)` and refuses
a `src/` file the list forgot:

```
$ node scripts/build-noctilio-wasm.mjs
build-noctilio-wasm: ERROR: source drift: files in src/ absent from the wasm build list:
  src/core/arena.c
Update ENGINE_SOURCES in scripts/build-noctilio-wasm.mjs (and CMakeLists.txt).
```

and `tests/wasm/parity.test.mjs` compiles its own copy of that list for the host
reference harness (`parity.test.mjs:178-180`), so it fails at link with
`Undefined symbols` for `noc_scratch_*`.

The one-line registration (`"src/core/arena.c",` after `"src/core/engine.c",` in
**both** lists) is deliberately **not** part of this change: the contract
excluded the wasm web ABI, its parity test and that build path. It is therefore
a required follow-up, not a defect in the arena: the host library and the whole
CTest suite are unaffected, and the web ABI itself needs no change — `nw_init`
still calls `noctilio_init`, the module keeps its own heap, and parity was
verified byte-identical while the registration was in place:

```
parity: 8192 samples (4096 stereo frames) match exactly
  pass 1  fail 0
```
