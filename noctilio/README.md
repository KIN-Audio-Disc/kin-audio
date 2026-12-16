# noctilio

Noctilio is the music engine behind KIN's Apollo510D Lite player. It reads
songs, plays them, mixes two songs together, and draws a movable, zoomable
picture of the sound. It is a C library, so one copy runs on a Mac or Linux
machine, on the portable device, and in a browser.

You do **not** need to know how digital audio works to use the first part of
this file. The [words you'll see](#words-youll-see) section at the end explains
the jargon used in the code and in the other documents.

## Contents

- [What it does, in everyday terms](#what-it-does-in-everyday-terms)
- [Your first buffer](#your-first-buffer)
- [Where do I go from here?](#where-do-i-go-from-here)
- [Why it is built this way](#why-it-is-built-this-way)
- [Where it runs](#where-it-runs)
- [How the repository is arranged](#how-the-repository-is-arranged)
- [Words you'll see](#words-youll-see)

## What it does, in everyday terms

- **Play a song.** Load a WAV file, or hand the engine audio bytes you already
  have in memory. Ask it for a chunk of audio whenever your sound card (or
  speaker) needs more.
- **Mix two songs.** Start one playing, then bring the other in over a
  crossfade you choose. There is also an automatic back-and-forth mode with
  a fade of 0–10 seconds, and an optional tempo-matched switch.
- **Change the sound.** Adjust speed and pitch separately, set volume and
  balance per song, and shape the master output with EQ and a limiter.
- **Show the sound.** Produce a *spectrogram*: a picture of which notes and
  frequencies are loud at each moment. You can zoom into it and the detail
  stays real, because the engine re-computes the fine detail on demand.
- **Report what happened.** Poll a small set of flags to learn that a song
  ended or that a crossfade finished. No callbacks run on the audio thread.

The parts that create sound are all written here. The only borrowed code is
one small, public-domain MP3 decoder used inside the device decoder.

## Your first buffer

The shape of every program is the same: set up once, load a song, then ask for
one buffer of audio repeatedly. Nothing else is required.

```c
#include "noctilio/noctilio.h"

int main(void)
{
    /* 48,000 samples per second, 128 stereo frames per call, two songs. */
    noctilio_config_t cfg = { .sample_rate = 48000, .buffer_frames = 128, .max_tracks = 2 };
    noctilio_stereo_f32_t out[128];

    if (noctilio_init(&cfg) != NOCTILIO_OK)
        return 1;
    if (noctilio_track_load(0, "song.wav") != NOCTILIO_OK) {
        noctilio_shutdown();
        return 2;
    }
    noctilio_track_play(0);

    for (int i = 0; i < 100; ++i) {
        if (noctilio_process(out, 128) != NOCTILIO_OK)
            break;
        /* Give `out` to your audio device here. Each entry is a
           left/right pair of floating-point samples. */
    }

    noctilio_shutdown();
    return 0;
}
```

`noctilio_process()` fills the buffer with silence first and then mixes the
audio into it, so anything you do not write stays silent. To load from bytes
you own instead of a path, use `noctilio_track_load_source()`. MP3 on the
device uses the separate `noctilio_mp3_*` decoder.

Build and run the test suite from the `kin-engines` root:

```sh
cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug
```

## Where do I go from here?

Start with what you want to do, not with a list of modules:

| I want to… | Read |
|---|---|
| Know which document is a guide and which is a design decision | [docs/README.md](docs/README.md) |
| Run where memory allocation is forbidden | [docs/ARENA.md](docs/ARENA.md) |
| Decode MP3 on the device | [docs/MP3_EMBEDDED.md](docs/MP3_EMBEDDED.md) |
| Have a play / pause / position state machine | [docs/ALBATROSS.md](docs/ALBATROSS.md) |
| Make a transition land on the beat | [docs/BEAT_TRACKING.md](docs/BEAT_TRACKING.md) |
| Alternate two songs automatically with a fade | [docs/PINGPONG.md](docs/PINGPONG.md) |
| Draw spectrogram tiles with consistent colours | [docs/NOCTILIO_SPECTRO_GOLDEN.md](docs/NOCTILIO_SPECTRO_GOLDEN.md) |
| Understand or change a design decision | [docs/NOCTILIO_ARCHITECTURE.md](docs/NOCTILIO_ARCHITECTURE.md) |
| See the exact signature and contract of a call | The public headers in `include/noctilio/` |

You can include everything with `#include "noctilio/noctilio.h"`. For the
spectrogram, also include `"noctilio/noctilio_tiles.h"`.

## Why it is built this way

Two constraints shape the whole library:

- **The device has about 256 KiB of free memory.** The engine therefore
  avoids allocating while audio is being rendered, keeps its own scratch
  space bounded, and asks the host for extra audio when the spectrogram
  needs detail outside its small window.
- **A given input must produce the same output on every supported CPU.**
  All sound processing is written in-house, and the several maths backends
  (plain C, SSE, NEON, MVE) are checked against the same reference output.

Internally, samples are 32-bit floating-point numbers. They are converted to
16-bit integers only at the boundaries where a file or an audio device needs
them. A browser build is produced by `scripts/build-noctilio-wasm.mjs`; it is
self-contained and needs nothing from the browser except the audio bytes
passed in.

## Where it runs

| Target | How the engine gets there |
|---|---|
| macOS / Linux | CMake presets. This is where the shared-output and CPU-backend tests run first. |
| Apollo510D Lite (Cortex-M55) | Compile-time NEON/MVE backends, an optional no-allocation mode, and the embedded MP3 decoder. |
| Browser | The WebAssembly build above; the host supplies PCM across a small, fixed function list. |

The Swift sample app in `apps/CassettePlayer/` shows both sides at once: the
zoomable sound picture and waveform, and the audio you actually hear. Its
`.build/` folder is not committed; rebuild it with `build-c-engine.sh`.

## How the repository is arranged

| Folder | What is in it |
|---|---|
| `include/noctilio/` | The public API. Every call is documented in its header. |
| `src/core/` | Start-up, songs, mixing, crossfades, the master bus, transport. |
| `src/dsp/` | The in-house filters, resampling, transforms, pitch and gain code. |
| `src/codec/` | WAV reading and writing. |
| `src/spectro/` | The spectrogram tiles and their bounded cache. |
| `src/platform/` | The plain-C, SSE, NEON and MVE maths backends. |
| `wasm/` | The browser runtime and its small function list. |
| `tests/` | Host tests plus the browser-ABI checks. |
| `docs/` | Guides, decision records and a historical audit — see `docs/README.md`. |

## Words you'll see

| Term | Meaning here |
|---|---|
| **frame** | One moment of stereo sound: a left sample and a right sample. |
| **sample rate** | How many moments per second (48,000 is the default). |
| **F32 / S16** | 32-bit floating-point samples inside the engine; 16-bit integers only when talking to files or devices. |
| **DSP** | Digital signal processing — the maths that changes sound. |
| **track / deck** | One loaded song. Two tracks can play at once. |
| **crossfade** | Fading one song out while fading another in. |
| **bus** | The shared output that all tracks feed into before reaching the ear. |
| **EQ** | Equaliser: turning frequency bands up or down. |
| **limiter** | A safety net that stops the output getting too loud. |
| **heap / arena** | The heap is general-purpose runtime memory; an *arena* here is a block the caller supplies so the render path can avoid allocation. |
| **SIMD (SSE, NEON, MVE)** | CPU features that do several maths operations at once; chosen at compile time. |
| **tile** | One small rectangular piece of the spectrogram picture. |
| **ABI** | The fixed list of functions a browser host may call. |
| **golden frames** | Reference audio output saved on disk; tests compare against it to prove all CPU backends agree. |

Proprietary — KIN Apollo510D Lite. All rights reserved.
