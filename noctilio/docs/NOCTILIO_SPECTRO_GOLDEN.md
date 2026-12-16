# Spectro golden + engine-owned colour (cross-target contract)

The corpus is `tests/fixtures/spectro-golden/`; its README is the authority
for the exact S16 signal, config, window, dB, band and colour arithmetic.
`test_spectro_cross_golden` runs the shipped pipeline on scalar, SSE and NEON
host backends and compares both u8 tiles and engine-derived RGBA byte-for-byte.

## What changed in the engine

- `noctilio_spectro_tile_rgba()` maps u8 tile values to RGBA8 with the
  engine's ramps; `noctilio_spectro_rgba_lut()` exposes the 256-entry LUT for
  renderers that still need a texture. Both are in `noctilio_tiles.h` and
  implemented in `src/spectro/spectro.c` (no new source file, so the wasm
  source list and link-all gate are untouched). I/O stays u8; F32 remains
  internal only.
- `noctilio_spectro_validate_config()` and
  `noctilio_spectro_validate_band_map()` return stable named refusals
  (`rate`, `nyquist`, `window`, `bands`, `dt`, …). `init`/`footprint` keep
  their historic `NOCTILIO_ERR_PARAM` return but now apply the same gate, so
  an out-of-domain rate or an over-long dt is no longer accepted silently.

## Consumer work (not done in this lane)

- Web/KIN Connect: add `nw_spectro_*` wrappers in
  `kin-connect/engine/abi/noctilio_tiles_abi.c` and `wasm/noctilio_web_abi.c`
  for `validate_config`, `validate_band_map` and `tile_rgba`; replace the
  JS-side dB/colour LUT with the exported RGBA bytes. Do not duplicate the
  floor/ceil or bin geometry in TypeScript.
- Swift/CassettePlayer: delete `Colormap.makeRGBALUT` and its two static
  LUTs in `SpectrogramRenderer.swift`; call `noctilio_spectro_rgba_lut` (or
  `tile_rgba`) through the existing C shim and upload those bytes to the LUT
  texture. `NoctilioTileProvider.swift` must call the validators before
  configuring an arbitrary rate/band map instead of assuming 48 kHz.

Both consumers are outside this lane and were not edited.
