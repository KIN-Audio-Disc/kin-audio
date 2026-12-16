# Golden spectro tile — `spectro_tile_L2_x0.bin`

Committed binary pinning the tile pipeline against history (Phase 0 Armor,
G4). `test_spectro_golden` reproduces this blob exactly and fails otherwise.

## What the blob is

- **Bytes:** 81,920 = 5 frequency tiles × 16,384 (`NOCTILIO_TILE_VALUES`).
  Frequency tile `y` occupies bytes
  `[y*16384, (y+1)*16384)`, rows are bins (`values[bin*128 + frame]`).
- **Tile:** pyramid level 2, time tile `x=0`, all frequency tiles `y=0..4`.
- **Engine config** (`test_spectro_golden.c`):
  `sample_rate=48000, base_fft_size=256, base_hop=1024, num_levels=3`
  (so level 2 is fft **1024** / hop **256**), `window=HANN`,
  `db_floor=-100, db_ceil=0`, `max_tiles=256`, `max_history_s=0`.
- **Signal** (40,000 frames, single `noctilio_spectro_push`):
  per frame `i`, LCG `state = state*1664525 + 1013904223` from seed
  `0xC0FFEE42`, `noise = ((state>>8)&0xFFFF)/65535 - 0.5`,
  `s = 0.4*noise + 0.25*cos(2π*880*i/48000)`, identical on L and R.

## Regenerating (only when the pipeline INTENTIONALLY changes)

From the test's binary directory (or anywhere — the path is baked in):

```
NOCTILIO_REGEN_GOLDEN=1 ctest -R test_spectro_golden
```

or rebuild the test with `-DNOCTILIO_REGEN_GOLDEN=1`. Either rewrites this
blob and passes. Regenerating to silence a mismatch you did not intend is
not a fix — report it.
