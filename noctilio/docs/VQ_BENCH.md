---
kind: report
status: evidence
---

# VQ_BENCH — variable-Q core host measurements and budget arithmetic

The task's `kind: evidence` marker is spelled `kind: report` here: the
workspace's docs-kind register (`KIN-AGENTS/docs-kinds.json`) allows only
`contract | narrative | reference | report`, and `kin-engines/*/docs/*.md`
is path-ruled as `contract`. This file is **evidence**, not a contract: its
numbers are observations of one host, not a promise about a device.

## How the numbers were taken

```
cd noctilio && cmake --preset host-debug && cmake --build --preset host-debug
./build/host-debug/vq_bench
```

Host: Apple clang 17, arm64, `host-debug` = Debug + ASan/UBSan, `-O0`,
`-ffp-contract=off`. Wall clock is `CLOCK_MONOTONIC` in
`tools/vq_bench.c`. **No figure below is a Cortex-M55 cycle count, a
device RAM measurement, or a real-time guarantee.** The repeatable,
target-independent outputs are the plan, the exact footprint bytes and the
FNV-1a hash of the u8 image.

| Config | Plan (`levels; fft[]`) | Bands x columns | Footprint (B requested) | Push wall | Throughput | Finish wall | Image hash |
| --- | --- | --- | --- | ---: | ---: | ---: | --- |
| A desktop 22.05 kHz | 8; 2048,1024,512,256,128,64,32,32 | 512 x 512 | 339,620 | 1472.34 ms / 263,040 fr | 178,654 fr/s (8.10x realtime) | 0.99 ms | `09325e0d158b4204` |
| B narrow 48 kHz | 8; 4096,2048,1024,512,256,128,64,32 | 256 x 32 | 157,540 | 221.22 ms / 36,096 fr | 163,166 fr/s (3.40x realtime) | 0.00 ms | `a9a6f80ecd5e5605` |

Config A hops are 512,256,128,64,32,16,8,8; B hops are 1024,512,256,128,64,32,16,8.
Both use `min_hz=40`, `max_hz=10000`, `q=2`, unbudgeted. The hashes are
stable across repeated runs; the wall times are not and must never be
pinned as thresholds (a later run measured A at 973.50 ms / 270,202 fr/s).
The CTest entry `vq_bench_smoke` runs a small config with **no timing
assertion**.

## Bounded device profile (240x240 panel)

`noc_vq_device_config(sample_rate, bands, columns)` (`include/noctilio/noctilio_vq.h`)
clamps the request to `sr <= 22050`, `bands <= 128`, `columns <= 128` and
sets `min_hz=40`, `max_hz=Nyquist`, `q=1`,
`sram_budget_bytes = 60*1024 = 61,440 B`. Host-measured example, called as
`noc_vq_device_config(48000, 240, 240)`:

```
plan      : levels=8 fft=[1024,512,256,128,64,32,32,32]
            hop=[256,128,64,32,16,8,8,8]
footprint : 55,652 B = context 832 + band_map 644 + values 16,384
                        + per_level 37,792
headroom  : 61,440 - 55,652 = 5,788 B under its own budget
push      : 33,536 frames, wall 134.42 ms, 249,489 fr/s (11.31x realtime)
finish    : 0.00 ms; 16,384 output bytes; hash 60e779f54d4148fe
```

Why 128x128 rather than the full panel grid: at `q=1`, 22.05 kHz and
40 Hz..Nyquist, a 240x240 image needs **97,428 B** (values alone 57,600 B)
and a 160x160 image needs **65,028 B** (only 508 B of 64 KiB headroom).
The 128x128 profile leaves ~5.8 KiB for allocator rounding and keeps the
whole context under the 64 KiB ceiling; the consumer scales it to the
240x240 panel. A deliberately unclamped 240x240 request with the same
budget is refused as `sram` (`tests/test_vq.c`). All timings above are
HOST-ONLY; no device cycle count is claimed.

## Worst allowed config: exact footprint arithmetic

`sr=192000, bands=1024, columns=4096, min_hz=20, max_hz=96000, q=4`
(footprint query only — the tool deliberately does **not** analyse it):

```
levels = 8
fft[]  = 8192,8192,8192,8192,4096,2048,1024,512
hop[]  = 2048,2048,2048,2048,1024,512,256,128

context      =               832 B
band_map     = 1024*5 + 4 = 5,124 B   (level + two bins + edge per band)
values       = 1024*4096   = 4,194,304 B   (band-major u8)
per_level    = 728,416 B    (window + ring + packed work + spectrum + mags)
total        = 4,928,676 B  (~4.70 MiB host heap requested at init)
```

`per_level` checksum over `sum(fft)=40448`, `sum(bins)=20232`:
`8*sum(fft)=323584` + `4*(sum(fft)+8*8)=162048` + `4*(sum(fft)+2*8)=161856`
+ `4*sum(bins)=80928` = **728,416**. A budget of 4,928,675 B (one byte
short) is refused with `NOCTILIO_ERR_PARAM` / `NOCTILIO_VQ_REFUSAL_SRAM`
("sram"), before any allocation; the exact value 4,928,676 B is accepted.
`budget = 0` keeps the pre-budget happy path unchanged.

## OPEN — device proof still owed

- No Cortex-M55 cycle count or measured device heap: the numbers above are
  host-only. The MVE gate proves the three VQ TUs **compile** under
  `-mcpu=cortex-m55`; it does not time them.
- Eight levels each ingest every pushed sample. `finish` zero-pads to
  `(columns-1)*hop0+fft0` frames — up to ~8.39 M frames in the worst config
  — with no measured device cost.
- The worst-case 4.70 MiB exceeds the noctilio device RAM budget
  (256 KiB, `tests/noc_budget.cmake`). No VQ config is admitted to the
  firmware footprint gate; `sram_budget_bytes` refuses such a config only
  for a caller that sets it.
- No wasm build/run of the updated source list was executed here.
