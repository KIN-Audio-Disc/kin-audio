# Cross-target spectro golden corpus

One committed vector, consumed by `test_spectro_cross_golden`. Every byte is
produced by the shipped engine; no consumer restates the rules below.

## SHA-256

| file | bytes | sha256 |
|---|---|---|
| `config.txt` | 551 | `0327937a91de37a4012d36d39a972be0943f076449b1e68f259cae4f7ea548b2` |
| `input.s16le` | 160000 | `5441dd18eb2e3fe479fc09581c6286b95551a32cb17a6e868b877be03bca0c93` |
| `tiles.u8.bin` | 81920 | `bd0d81fdee348156ea7b67ab0ec755b6d40f40dfa72e5abcf5a9f7ee777caed5` |
| `rgba.u8.bin` | 327680 | `ba4155aff493eb4e5224299b8fd47e7755fa406161593a6a6b09450705515490` |

## Input — interleaved S16 stereo, 40,000 frames

Little-endian `int16 L, int16 R` per frame; L == R. `input.s16le` is
regenerated from this exact rule and re-verified byte-for-byte on every test
run:

```
state = 0xC0FFEE42u
for i in 0..39999:
    state = state*1664525u + 1013904223u          (uint32 wrap)
    nz = ((state >> 8) & 0xFFFF) / 65535.0 - 0.5   (double)
    s  = 0.4*nz + 0.25*cos(2*pi*880*i/48000)      (double, pi = 3.14159265358979323846)
    q  = s*32768.0
    s16 = floor(q+0.5) if q >= 0 else ceil(q-0.5) ; clamp to [-32768, 32767]
```

The test converts this S16 buffer with `noctilio_s16_to_f32` (scale
1/32768). Internal processing stays F32; nothing here changes the wire.

## Config, window, dB and bands

`config.txt` is parsed by the test: rate 48000, base fft 256, base hop 1024,
3 levels, `NOCTILIO_WINDOW_HANN`, floor −100 dB, ceiling 0 dB, 256 tile slots.
The vector pins pyramid level 2, time tile `x=0`: fft 1024, hop 256, mono
mix `(L+R)/2`.

- Window: symmetric Hann `w[i] = 0.5*(1-cos(2*pi*i/(N-1)))`, `i=0..N-1`,
  raw taps (`src/dsp/window.c`), N=1024.
- 0 dB reference: `ref_mag = 0.5 * sum(w)` (`noc_stft_ref_mag`).
- Column: half-size real FFT of the windowed pair-packed block, split to
  `bins = N/2+1 = 513`; `mag = hypot(re, im)`.
- Encode: `db = 20*log10(mag/ref_mag)`,
  `x = (db - floor)*255/(ceil - floor)`, clamp to 0..255, u8 = `floor(x+0.5)`;
  non-finite/non-positive mag → 0 (`noc_encode_mag`).
- Geometry: bin `b` covers `b*rate/N` Hz (bin 512 = 24 kHz = Nyquist, bin
  spacing 46.875 Hz); dt = hop/rate = 256/48000 = 5.333… ms. Tiles are
  128 frequency rows × 128 time columns, `values[bin*128 + frame]`. 513 bins
  → `tiles_y=5`; rows 57..127 of `y=4` are zero. Tile metadata:
  `t0_frame=0`, `hop=256`, `bins_used=128/128/128/128/57`.

`tiles.u8.bin` = 5 × 16,384 bytes, `y*16384 .. (y+1)*16384`.

## Colour (engine-owned; no JS/Metal LUT)

`rgba.u8.bin` = 4 bytes per tile byte, R,G,B,A in engine order, produced by
`noctilio_spectro_tile_rgba(values, ..., NOCTILIO_SPECTRO_RAMP_VIRIDIS)`.
LUT index is the u8 value `v` (0→floor colour, 255→ceiling colour), i.e.
the dB range above is applied once, by the engine.

Viridis stops `(t, r, g, b)`: 0.00 (0.086, 0.086, 0.145), 0.18
(0.106, 0.231, 0.412), 0.42 (0.153, 0.478, 0.502), 0.66 (0.416, 0.722,
0.415), 0.86 (0.857, 0.843, 0.302), 1.00 (0.988, 0.962, 0.878). Inferno is
also exported: 0.00 (0.001, 0.000, 0.014), 0.14 (0.106, 0.043, 0.216), 0.32
(0.310, 0.070, 0.325), 0.50 (0.510, 0.140, 0.290), 0.68 (0.722, 0.212,
0.180), 0.85 (0.886, 0.353, 0.106), 1.00 (0.988, 0.996, 0.647).

For entry `i`: `t = i/255` (F32); find bracketing stops; `f = clamp((t-lo.t) /
max(1e-6, hi.t-lo.t), 0, 1)`; channel = `round((lo + (hi-lo)*f) * 255)`
in F32 with ties away from zero; A = 255. These are the exact former Swift
`Colormap` ramps (verified byte-for-byte against Swift 6.2.4).

## Regeneration

`NOCTILIO_REGEN_SPECTRO_GOLDEN=1 ctest -R test_spectro_cross_golden`
rewrites all three binary vectors, then update the hashes above. Do this
only for an INTENTIONAL change to the tile pipeline or colour mapping; a
mismatch found without such a change is a regression, not a regen.
