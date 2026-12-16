# CassettePlayer

The desktop **showcase for the Noctilio audio DSP engine** — a cassette-style
deck with a zoomable Metal spectrogram, a live waveform lane, two decks with
a real crossfade, and an engine inspector that puts every Noctilio feature on
screen with live values.

Everything on screen is driven by the **real C engine** (`noctilio/`, linked
statically as a Release `-O3` archive). There are no stub providers, no
mirrored implementations, and no "simulated" DSP: the spectrogram tiles come
from the engine's STFT pyramid, and the audio you hear comes from the
engine's own render path (mix → deck gain → bus EQ → limiter → master bus).

Apple frameworks only (AppKit, AVFoundation, Metal, MetalKit, CoreGraphics).
It builds with plain `swift build` — no `.xcodeproj`, no third-party
packages, no `.metallib` build step (the Metal shader is compiled from a
source string at runtime).

---

## Build & verify

```sh
cd apps/CassettePlayer
./build-c-engine.sh          # REQUIRED once: builds the real Noctilio C
                             # engine as a Release archive into
                             # .build/noctilio/libnoctilio.a (-O3; the script
                             # prints the flags it applied).
swift build                  # debug
swift run CassettePlayer --selftest        # headless checks; must exit 0
swift run CassettePlayer path/to/tape.wav   # load a file
swift run CassettePlayer                   # built-in demo tone
```

Or run the whole gate in one command:

```sh
./verify-cassette.sh        # build → --selftest → launch probe → screenshot
```

`swift build` fails loudly with `ld: library 'noctilio' not found` when the
engine archive is missing — the app never builds against a stale or absent
engine silently.

Optimisation is not optional: the archive is built Release (`-O3 -DNDEBUG`).
`build-c-engine.sh` prints the exact `C_FLAGS` from the CMake build so the
optimisation is confirmed, not assumed.

### What `--selftest` checks

Headless (no audio device, no window): the engine initialises and consumes a
known 1 s / 440 Hz tone; the adapter's tile geometry equals the live C API
(`noctilio_spectro_level_info` / `_tiles_x` / `_tiles_y`); a fetched tile has
the expected dimensions; the known tone lands in the expected bin near full
scale and `pickLevel` delegates to `noctilio_spectro_pick_level`; the waveform
adapter pages the C peaks and reports `NOT_FOUND` as *unknown*, never as
silence; and the **playback engine** starts, loads a deck, renders audible
audio, reports its bus meters (a dual-mono signal reads correlation ≈ +1.0),
round-trips its bus gain, applies an EQ preset and a limiter setting, and
runs a crossfade.

### Launch probe

```sh
timeout 8 ./.build/debug/CassettePlayer; echo rc=$?
# expect: rc=124 (still running when the timeout killed it) and
# "__APP_READY__ window shown" on stdout
```

---

## The deck

Edison-style: **the data gets the panel**, everything else is a thin strip.

| region | width / height |
|---|---|
| control strip (top, flush) | 34 pt |
| engine inspector (right column) | 268 pt |
| zoom/scroll bar (bottom, flush) | 18 pt |
| waveform lane | 25% of the height, capped at 176 pt |
| spectrogram | the majority |

Vertical order inside the canvas: **waveform lane → spectrogram → zoom bar**.
The spectrogram carries its own **frequency-axis gutter** (left) and **time
ruler** (bottom) inside its own container, so the axes are pixel-aligned with
the Metal canvas by construction.

### The shared timeline model

`TimelineModel` is the single source of truth for the time axis:

- the visible range (`startFrame` + `visibleFrames` — zoom/scroll),
- the playhead (absolute frames),
- the loop region (or none),
- the active tool mode.

The **waveform lane, the spectrogram, the playhead and the zoom/scroll bar
all read and mutate that one object**; frame ⇄ view-point mapping helpers
live on the model so every consumer converts with the same arithmetic. A
gesture anywhere mutates the model; `onDidChange` repaints the waveform lane
and the zoom bar; the spectrogram redraws from the model. The spectrogram's
*frequency* axis is deliberately not in the model — it has no counterpart in
the other two views.

---

## What the Noctilio engine does here

The app is the engine's front door. Every row below is a live control or a
live readout, not a picture of one.

### Spectral tile engine (`noctilio_spectro_*`)

- A **multi-level STFT pyramid**: level 0 is the coarsest, each level doubles
  the FFT and halves the hop. The app runs 6 tiers (FFT 256 → 8192).
- Tiles are **128 × 128 u8 values**, linear in dB (0 = −100 dB floor,
  255 = 0 dB ceiling), written straight into the GPU texture — no
  conversion, no transpose.
- The renderer asks `noctilio_spectro_pick_level` on every zoom change which
  tier matches the pixel grid, and demand-pages that tier and the one below
  it, drawing coarse-first so the view refines progressively with real data.
- **Native zoom past the finest tier.** The pyramid is a fixed ladder
  (hop 4096 → 128 frames per column); past its finest tier the picture
  would be a stretched copy of coarser data. The app then calls the
  engine's **refine** path (`noctilio_spectro_refine`), which re-analyses
  the visible range at the resolution the display needs (hop 64 with a
  4096-point FFT, hop 32 with 2048, hop 16 with 1024 — the same fft/hop
  ratio the pyramid uses). The re-analysis runs off the main thread; the
  previous picture stays on screen until the new one lands.
- Tiles the engine has not produced yet render as **blank (unknown)** —
  never as silence.
- The waveform lane uses the engine's **peak tiles** to decide which regions
  are known (a column the engine has not measured is blank, never zero) and
  the **raw samples** for the exact per-column shape, bounded by the
  engine's measured tile range — the C API reports one min/max/RMS per
  16 384-frame tile, which is far coarser than a pixel column, so the tile
  value alone would draw the lane as a row of blocks. The engine's tiles
  are also the reason the lane and the spectrogram are aligned by
  construction.
- The inspector reports the engine's own statistics: tiles produced and
  evicted, cache used / capacity, the **realtime load** (compute-seconds per
  audio-second) and the per-tier pyramid geometry.

### Playback engine (`noctilio_init` / `noctilio_process`)

The audio you hear is rendered by the engine, not by AVFoundation:

- **Deck A and Deck B** — two independent tracks (`noctilio_track_load`).
- **Crossfade** A → B with the engine's own curves (linear, equal-power,
  exponential) and a live progress readout.
- **Tape speed** per deck (`noctilio_track_set_rate`, 0.25× – 4.0×) — a real
  resample on the render path: speed and pitch move together, like a tape.
- **Independent pitch** per deck (`noctilio_track_set_pitch`, ±12 semitones)
  through the engine's **streaming phase-vocoder** — pitch changes without
  changing duration.
- Deck volume and balance.

### Master bus

- **Gain** (−60 … +6 dB) and **stereo balance**.
- **Tape speed** (0.25× – 4.0×) and **pitch** (±24 semitones), with a
  **linked / unlinked** switch: linked (the default) is real tape behaviour —
  speed and pitch move together; unlinked runs the master through its own
  vocoder for an independent pitch shift.
- **6-band biquad EQ** with live per-band frequency / gain / Q, plus the
  engine's presets: **FLAT**, **WARM**, **BRIGHT**, **V-CURVE**.
- **Brick-wall limiter** — threshold and release.

### Live metering

`noctilio_bus_correlation` (−1 … +1) and `noctilio_bus_levels` (RMS dBFS and
sample peak per channel), read on the main thread while playing. When the
engine reports "no data yet" the meters show **—**, never 0.

---

## The spectrogram

- **Values, not bitmap.** The GPU texture is `r8Unorm` and holds raw u8 dB
  values; the colour ramp is a 256-entry LUT applied **in the fragment
  shader after sampling**. Because the ramp is applied last, zooming can
  never resample already-coloured pixels — no zoom/unzoom artifacts.
- **Logarithmic frequency axis by default.** A linear 0 … 22 kHz axis buries
  a 440 Hz tone in the bottom 2% of the panel; the log axis (20 Hz floor)
  puts it around the middle, where it belongs. **View → Linear Frequency
  Axis** switches back.
- **Fit Frequency to Signal** (⌘F) frames the axis around the band that
  actually carries energy, measured from the engine's own tiles — it runs
  automatically the first time a tape finishes loading.
- The renderer asks the engine which tier matches the pixel grid on every
  zoom change, demand-pages it, and notes when the request needs more detail
  than the pyramid holds.

### Why a frame is cheap

- The **logarithmic frequency mapping happens in the fragment shader**:
  the vertex stage carries the world coordinate, the fragment stage turns it
  into a bin. A band is therefore **one draw call**. (Doing the mapping on
  the CPU meant cutting every band into 2 %-tall slices — one draw call
  each, hundreds per frame.)
- The **playhead runs at 60 Hz**: the timeline notifies on every change, the
  lane's envelope is cached per (visible range, width, completed tile), so
  a moving playhead does not re-walk the file.
- A **drag seeks the engine at most every 40 ms**; the playhead itself
  follows the pointer instantly, so dragging feels immediate without
  resetting the deck on every mouse event.

## The waveform lane

A standard **min/max peak envelope** with an **RMS core** and a zero line.
The engine's peak tiles decide which regions are KNOWN (a column whose tile
the engine has not produced is left **blank**, never drawn as silence) and
the raw samples give each column its exact shape — the C API measures one
min/max/RMS per 16 384-frame tile, which is far coarser than a pixel
column, so the tile value alone would draw the lane as a row of blocks. The
engine's measured tile range bounds every column, so a column can never
claim an amplitude the engine did not measure.

---

## Navigation

| menu | items |
|---|---|
| CassettePlayer | About (the engine's feature list + the real version) · Hide · Hide Others · Show All · Quit |
| File | Open… (⌘O) · Close Window (⌘W) |
| Edit | the standard edit commands — the inspector has editable fields |
| Playback | Play/Pause (⌘Space) · Stop (⌘.) · Loop (⌘L) · Return to Start (⌘⇧←) |
| View | Reset Zoom (⌘0) · Zoom In/Out (⌘+ / ⌘−) · Fit Frequency to Signal (⌘F) · Log/Linear axis · Show Engine Inspector (⌘I) · Scrub/Loop/Pan tools (⌘1/⌘2/⌘3) |
| Engine | EQ presets (Flat/Warm/Bright/V-Curve) · Crossfade Deck A → B (X) · Reset Bus Speed & Pitch |
| Window | Minimize (⌘M) · Zoom · Bring All to Front |
| Help | the keyboard & gesture map |

## Tool modes and gesture precedence

The three tools are EDIT modes for the time axis. The active one is always
shown on the canvas — a `SCRUB` / `LOOP` / `PAN` chip in the top-left corner
of the waveform lane and of the spectrogram — so the mode is never a guess.

| Tool | What a plain drag does |
|---|---|
| **SCRUB** | click or drag → seek. The playhead follows the pointer for the whole drag and **stays where it was released** (it does not spring back). |
| **LOOP** | drag out a region. The band, its two edges and the timecodes are drawn **while** you drag; a click without a drag clears the region. |
| **PAN** | drag → pan the TIME window. The frequency axis does not move (that is a separate axis, and it moves only on ⌥-drag). |

1. **Modifier drags temporarily override the active tool, for the duration of
   that drag only**: ⌘-drag = loop region, ⌥-drag / right-drag = pan (time
   **and** frequency). The canvas chip shows the override (`⌘ LOOP`,
   `⌥ PAN`). When the drag ends the toolbar's active tool resumes.
2. **Without modifiers, the selected tool decides** what a plain drag does —
   identically in the waveform lane and in the spectrogram.
3. **Scroll wheel / pinch always zoom** (viewport gestures, not editing):
   plain scroll = time zoom at the cursor (continuous), ⌥-scroll = frequency
   zoom, ⌘-scroll / pinch = both axes.
4. **Double-click always toggles play/pause**; ⌘-double-click resets the view.
5. **The hover readout**: the strip shows the position under the pointer to
   the millisecond (`◂ 0:03.136`) while the pointer is over a lane.

### Two kinds of zoom

| Kind | How | What it does |
|---|---|---|
| **Continuous** | scroll wheel / pinch | smooth, anchored at the pointer, any factor |
| **Stepped** | `+` / `−` in the strip, ⌘+ / ⌘− in the View menu | lands **exactly on a rung of the engine's spectrogram ladder** (hop 4096 → 128 frames per column). Each step is a real change in the picture, not a 7 % nudge. The strip shows the current rung. |

Past the pyramid's finest rung the engine's **native-zoom path**
(`noctilio_spectro_refine`) re-analyses the visible range at the resolution
the display needs, so the zoom is a continuum instead of a few steps — the
picture gains real detail all the way down.

| Interaction | Action |
|---|---|
| drag (Scrub tool) | **scrub** (seek) |
| drag (Loop tool) | drag out a **loop region** (drawn live; click clears it) |
| drag (Pan tool) | **pan** the time window |
| ⌘-drag | drag out a **loop region** |
| ⌥-drag / right-drag | **pan** (time + frequency) |
| scroll wheel | **time zoom** at cursor (continuous) |
| ⌥-scroll | **frequency zoom** at cursor |
| ⌘-scroll / pinch | uniform zoom |
| double-click / ⌘-double-click | play–pause / reset view |
| speed slider | varispeed **0.5×–2.0×** — pitch follows speed, like a tape |
| zoom bar | scroll / zoom / jump |

---

## Layout

```
Sources/CNoctilio/
  module.modulemap           Clang module over the engine's OWN headers (read-only)
Sources/CassettePlayer/
  main.swift                  entry point (--selftest / file arg / GUI)
  DeckTheme.swift             THE shared visual contract: appearance, colours,
                              fonts, metrics — no view hard-codes a colour
  TileProvider.swift          the frozen provider protocol + mirrored constants
  NoctilioTileProvider.swift  THE REAL spectral engine — C adapter (only provider)
  NoctilioPlaybackEngine.swift THE REAL playback engine — C adapter: decks,
                              crossfade, bus, EQ, limiter, meters
  WAVLoader.swift             RIFF/PCM validation + AVAudioFile decode + fixture writer
  TapeTransport.swift         the deck: renders through the Noctilio engine
  TimelineModel.swift         THE shared timeline: visible range, playhead, loop,
                              active tool, frame⇄view mapping, clamping
  WaveformEnvelope.swift      thin adapter over noctilio_spectro_peaks (+ raw PCM deep zoom)
  WaveformView.swift          min/max peak-envelope lane (reads/mutates TimelineModel)
  SpectrogramRenderer.swift   Metal: r8Unorm value atlases, shader-LUT colormap,
                              pickLevel, log/linear frequency scale, auto-fit
  SpectrogramView.swift       the canvas container: MTKView + frequency axis +
                              time ruler + dB legend, and the gestures
  FrequencyScale.swift        linear ⇄ logarithmic frequency mapping
  SpectrumAxisView.swift      the axis gutter, the time ruler and the dB legend
  ControlStripView.swift      34 pt control strip: transport, tools, speed, time,
                              tape label, provider badge, ENGINE button
  SpeedKnobView.swift         SpeedControlView — single-height speed slider + label
  ZoomScrollBar.swift         whole-file navigator (scroll / edge-zoom / click-centre)
  EngineInspectorView.swift   the showcase panel: engine, decks, track, bus, EQ,
                              limiter, meters, spectral stats
  CassetteViewController.swift assembles the deck; wires views to TimelineModel
  AppDelegate.swift           menu bar + window + About/Help panels
  SelfTest.swift              headless verification (--selftest)
build-c-engine.sh             builds the Release engine archive (run before swift build)
verify-cassette.sh            the host gate: build → selftest → launch → screenshot
```

---

## Honest limits (the engine's, stated plainly)

- **The engine's codec is 16-bit PCM WAV only.** MP3/FLAC/OPUS are refused
  with `NOCTILIO_ERR_NOT_IMPLEMENTED` — the app does not pretend otherwise.
  When a tape is not 16-bit PCM, the app converts it to a temporary 16-bit
  PCM WAV so the engine can play it, and the inspector says so.
- **The engine does not resample.** A track's samples are placed into the
  output buffer 1:1, so the engine runs at the **source file's** sample
  rate. The app starts the engine at the file's rate for exactly this
  reason.
- **The tile cache is bounded.** Files longer than the cache degrade
  gracefully: evicted tiles report `NOT_FOUND` and the renderer leaves those
  regions clear — "not yet computed", never silence-as-data.
- **Pitch adds latency.** With a non-zero pitch the engine's position cursor
  is the *pre-latency* source position; the heard audio trails it by the
  vocoder latency. That is the engine's documented contract, and the app
  follows it rather than papering over it.
