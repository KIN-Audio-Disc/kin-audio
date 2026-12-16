# Embedded MP3 decoder — `noctilio_mp3_*`

> **In plain terms.** The device has no filesystem and no heap, so this
> decoder takes a callback that supplies compressed bytes and writes PCM into
> memory the caller owns. It is deliberately separate from the WAV codec in
> the file loader. Below is the exact contract, what it costs, and what it
> does not try to do.

The device path for MP3: **no stdio, no heap, no path**. The caller owns the
decoder instance and supplies the compressed bytes; noctilio returns
interleaved S16 stereo frames plus the stream's sample rate and channel count,
which is exactly what a caller needs to clock an I2S ring.

- API: `include/noctilio/noctilio_mp3.h`
- Wrapper: `src/codec/mp3_embedded.c`
- Decoder: `third_party/minimp3/` (vendored, CC0 — see `third_party/README.md`)
- Test + golden: `tests/test_mp3_embedded.c`, `tests/fixtures/tone-1s.mp3`

## Why it is not part of `noctilio_decode_open()`

`src/codec/codec.c` is built around a `FILE *` and a path. The embedded decoder
must never see either, so it is a separate translation unit with a separate
API, and the two never call each other. A path-based MP3 open still returns
`NOCTILIO_ERR_NOT_IMPLEMENTED`, deliberately, and the comment there says why.

A side effect worth keeping: the web build never compiles this file. It is in
`WEB_EXCLUDED` in `scripts/build-noctilio-wasm.mjs` (together with
`src/codec/codec.c`), and that script's drift gate fails the build if a source
under `src/` is in neither the engine list nor the exclusion list — so the
exclusion cannot silently rot. Nothing on the web side references
`noctilio_mp3_*`, so there is no stub to substitute: the decoder is simply
not part of the module.

Evidence, from an actual build rather than from an old artifact: with this
tree, `node scripts/build-noctilio-wasm.mjs` exits 0 and writes a module that
is byte-identical to the one built before this work — 74,579 B, sha256
`75096b71dbafeffc60bc3fa840c4d08bbf2ab083b7b0fba81c29d422e37429a5` — and
`build/wasm/toolchain.json` lists `excluded: ["src/codec/codec.c",
"src/codec/mp3_embedded.c"]` with no `mp3_embedded` entry among its sources.
The size did not move by a byte, which is what "the web module gained no
decoder" looks like when it is measured.

## Usage

```c
#include "noctilio/noctilio.h"

/* The whole memory contract: one static object. No malloc, ever. */
static noctilio_mp3_instance_t g_mp3;
static noctilio_stereo_s16_t   g_ring[1152];   /* one MPEG frame */

static uint32_t my_source(void *user, uint8_t *dst, uint32_t capacity) {
    /* flash region, SD driver, UART, ring buffer — the decoder does not
     * care, and it will never open anything itself. */
    return my_read_some(user, dst, capacity);   /* 0 == end of stream */
}

void start(void) {
    noctilio_mp3_info_t info;

    if (noctilio_mp3_open(&g_mp3, my_source, my_ctx, &info) != NOCTILIO_MP3_OK)
        return;                                  /* named status, not garbage */

    i2s_configure(info.sample_rate, /*stereo*/ 2, /*s16*/ 16);

    for (;;) {
        uint32_t n = 0;
        noctilio_mp3_status_t st = noctilio_mp3_read(&g_mp3, g_ring, 1152u, &n);
        if (n > 0u)
            i2s_write(g_ring, n);                /* always interleaved S16 L/R */
        if (st != NOCTILIO_MP3_OK)
            break;                               /* TRUNCATED / STREAM / IO */
        if (n == 0u)
            break;                               /* clean end of stream */
    }
    noctilio_mp3_close(&g_mp3);                  /* zeroes; frees nothing */
}
```

Notes that matter on a device:

- **`noctilio_mp3_open()` decodes the first frame.** That is how `info` is
  populated before the caller commits to a clock rate. The frame is held and
  returned by the first `noctilio_mp3_read()`.
- **The read callback may return a short count.** It is "I have this much
  right now", not an error. Only `0` means end of stream. Returning more than
  the capacity asked for is reported as `NOCTILIO_MP3_ERR_IO`.
- **Output is always stereo.** A mono stream is upmixed (`L = R`); the source
  channel count stays visible in `noctilio_mp3_info_t.channels`.
- **The caller's buffer size does not change the PCM.** Any `max_frames > 0`
  produces the same stream; a frame that does not fit is carried to the next
  call. The test asserts this with chunk sizes 1152 and 1000.

## Statuses — every stop is named

| status | meaning |
|---|---|
| `NOCTILIO_MP3_OK` | frames produced, or (with `*decoded == 0`) clean end of stream |
| `NOCTILIO_MP3_ERR_PARAM` | NULL argument, or `max_frames == 0` |
| `NOCTILIO_MP3_ERR_INSTANCE` | instance never opened, or already closed |
| `NOCTILIO_MP3_ERR_IO` | the read callback overran the buffer it was given |
| `NOCTILIO_MP3_ERR_STREAM` | no MPEG frame was ever decodable (not MP3, or empty) |
| `NOCTILIO_MP3_ERR_TRUNCATED` | the stream ended in the middle of a frame |

A truncated or corrupt stream **stops**. Frames already decoded and returned
are real audio; nothing is padded with silence and nothing is continued with
resynchronised garbage. The distinction between the last two is made by
looking at the tail the decoder could not turn into a frame: if it begins with
a well-formed MPEG header, the stream ended inside a frame (`TRUNCATED`);
otherwise it is trailing junk such as an ID3v1 tag and the end is clean.

Two consequences of how minimp3 confirms a frame, both measured, not guessed:

- The wrapper never hands the decoder less than
  `MAX_FREE_FORMAT_FRAME_SIZE + 4` bytes unless the source is at EOF, because
  minimp3 confirms a frame by finding the *next* header after it. A greedy
  decoder that ignores this throws away whole buffers of valid audio — with a
  4 KiB staging buffer and no lookahead, the 1 s fixture decoded as **30 of
  its 41 frames**.
- A stream that consists of exactly one frame is reported as `TRUNCATED`: that
  frame never had a following header to be confirmed against, so the decoder
  does not deliver it, and the wrapper says so rather than claiming success.
  Streams of two frames or more are unaffected.

## Cost

Measured, not estimated (numbers and the commands behind them:
`third_party/README.md`).

| what | bytes |
|---|---|
| caller-supplied instance (`NOCTILIO_MP3_INSTANCE_BYTES`) | 16,384 |
| peak stack inside one `noctilio_mp3_read()` call | 17,744 |
| flash (`.text` on the cortex-m55 `-Os` MVE profile) | 18,316 |
| static RAM (`data + bss` on the same profile) | **0** |

The flash figure is `arm-none-eabi-size` on the one object this work adds
(`codec_mp3_embedded.c.o`: text 18,316, data 0, bss 0 — the decoder and the
wrapper together; every minimp3 table is `const` and lands in `.rodata`,
which that tool charges to `text`).

The instance is 16 KiB because it holds the decoder state (6,668 B), the
compressed-byte staging (4,096 B) and one frame of PCM (4,608 B). The 17,744 B
stack frame is `mp3dec_scratch_t` inside `mp3dec_decode_frame` — minimp3
allocates it on the stack, and it cannot be relocated without patching the
vendored source. **A task that calls `noctilio_mp3_read()` needs ~18 KiB of
stack headroom above its own frame.** This is the honest cost of an 18 KB
MP3 decoder and the reason it is stated here rather than discovered in the
field.

`test_size_budget` (the combined RAM gate) is unaffected: static RAM stays at
59,028 B and peak RAM at 244,684 B of the 262,144 B budget (17,460 B
headroom), because the decoder contributes no `data` and no `bss` at all.

## Determinism and the golden PCM hash

`tests/test_mp3_embedded.c` decodes the committed fixture and pins the PCM:

```
decoded: frames=47232 rate=44100 channels=2 pcm_fnv1a64=0xf9779507a4c3bcf2
```

- The hash is FNV-1a 64 over every decoded `int16` **in output order**
  (`L,R,L,R,...`), so it does not depend on host endianness.
- minimp3 is built with `MINIMP3_NO_SIMD` (`third_party/minimp3/minimp3.c`):
  the device (cortex-m55) never had minimp3's SSE/NEON paths, and pinning a
  hash to the host's ISA would make the golden a property of the build
  machine. Scalar everywhere: host output == device output == golden.
- Decoding twice is byte-identical, and the output is independent of the
  caller's chunk size — both are asserted, not assumed.

Regenerating (only when the decoder or the fixture changes on purpose —
regenerating to silence a mismatch you did not intend is how a regression gets
committed):

```
NOCTILIO_MP3_REGEN_GOLDEN=1 ctest -R test_mp3_embedded -V
```

then paste the printed hash into `NOCTILIO_MP3_GOLDEN_FNV1A64` and commit it
together with whatever moved it.

## The fixture

`tests/fixtures/tone-1s.mp3` — 17,135 bytes, 41 MPEG frames (one Xing/Info
frame + 40 audio frames), 44.1 kHz stereo, LAME 3.100 CBR 128 kbps.

Regenerate it deterministically (Python 3 stdlib + LAME, no network):

```
python3 - <<'PY'
import math, struct, wave
SR, FRAMES, AMP = 44100, 44100, 0.5
w = wave.open("tone-1s.wav", "wb")
w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR)
data = bytearray()
for i in range(FRAMES):
    t = i / SR
    l = max(-32768, min(32767, int(round(AMP * 32767 * math.sin(2 * math.pi * 440.0 * t)))))
    r = max(-32768, min(32767, int(round(AMP * 32767 * math.sin(2 * math.pi * 660.0 * t)))))
    data += struct.pack("<hh", l, r)
w.writeframes(bytes(data)); w.close()
PY
lame --quiet -b 128 -m s -q 2 --cbr --noreplaygain --silent tone-1s.wav tone-1s.mp3
```

A different LAME version may produce different bytes (and therefore different
PCM): if the fixture is ever re-encoded, the golden hash moves with it, in the
same commit.

## What this does not do

- **No file, no path, no stdio in the device path.** The host WAV path in
  `src/codec/codec.c` keeps its `FILE *` code — that is the host/harness
  codec, not this one. `noctilio_mp3_open()` takes a callback and a `void *`,
  nothing else.
- **No encoder.** MP3 encode is not implemented anywhere in noctilio.
- **No seek.** The API is forward-only; seeking is a caller-side concern
  (re-open with a callback positioned where you want to start).
- **No ID3 parsing.** Tags ahead of the first frame are skipped by the
  decoder's resync; metadata is not exposed.
- **Not in the wasm build.** The web build has no use for a device decoder and
  must not grow one it cannot drive (see above).
