# third_party — vendored dependencies

Everything under this directory is a third-party source tree copied in
verbatim (plus, at most, a documented build-configuration TU). Nothing here
is part of noctilio's public surface: no header from this tree is installed
and no type from it appears in `include/noctilio/`.

| directory  | upstream                                   | licence      | pinned by |
|------------|--------------------------------------------|--------------|-----------|
| `minimp3/` | https://github.com/lieff/minimp3           | CC0 1.0      | `minimp3.h` sha256 |

## `minimp3/` — MP3 decoder

### Provenance

- **Upstream:** https://github.com/lieff/minimp3
- **Commit:** `ea99364f61c14656440e8d77e9c233ccf3124633`
  ("Don't enable ARMv6 features for ARMv6-m", last change to `minimp3.h`
  on `master` when this copy was taken).
- **Files:** `minimp3.h` (the whole decoder), `LICENSE` (upstream's, copied
  unmodified), `minimp3.c` (the local definition TU described below).
- **`minimp3.h` sha256:**
  `57e437c5c1f0e8b243885d3929c8973b5e6c778451e0100ab4251d19915cb3ad`
  (76,831 bytes). Verify with:

  ```
  shasum -a 256 noctilio/third_party/minimp3/minimp3.h
  ```

  Re-vendoring means updating this line, `third_party/minimp3/minimp3.h`,
  and re-pinning `tests/test_mp3_embedded.c`'s golden hash — in one commit,
  deliberately, because the decoded PCM is expected to move.

`minimp3.h` is byte-identical to upstream. The only local addition is
`minimp3.c`, which upstream does not ship: upstream's README documents the
header-only usage (`#define MINIMP3_IMPLEMENTATION` + `#include "minimp3.h"`)
and `minimp3.c` is that, with the SIMD switch described below.

### Why this dependency is acceptable here

1. **Licence: CC0 1.0 Universal** (`third_party/minimp3/LICENSE`, the full
   upstream text). A public-domain dedication, not a permissive licence with
   conditions: no attribution obligation, no notice file to ship, no
   copyleft reach into noctilio, no patent or trademark grant to reconcile
   with KIN's proprietary licence. Nothing in this tree constrains how
   `libnoctilio` is distributed.
2. **One file, no build system, no transitive dependencies.** `minimp3.h`
   needs `<stdint.h>` and, in its implementation half, `<stdlib.h>` and
   `<string.h>` for `memcpy`/`memset`. No libm, no config header, no code
   generation, no submodule.
3. **No allocation during decode.** `grep -n "malloc\|calloc\|realloc\|free("`
   over `minimp3.h` matches nothing: the decoder state lives entirely in the
   caller's `mp3dec_t` (6,668 B on both the host ABI and the 32-bit ARM ABI)
   and in one stack scratch buffer (see the cost note below). That is the
   property that lets `noctilio_mp3_*` be a no-heap API.
4. **No I/O.** The decoder never opens, reads or writes anything: it is
   handed a byte range by its caller. There is no `stdio.h`, no `FILE`, no
   `fopen`, no file-descriptor concept anywhere in `minimp3.h`. Byte
   transport is the caller's job — in noctilio that is
   `noctilio_mp3_read_fn`.
5. **Portable C11, already clean under this repo's warning set.** The
   vendored header compiles warning-free with
   `-std=c11 -Wall -Wextra -Wpedantic -Werror -Wno-unused-parameter` under
   Apple clang (host) and `arm-none-eabi-gcc -Os -mthumb -mcpu=cortex-m55
   -mfloat-abi=hard` (device), so it needs no per-file warning exemption in
   `CMakeLists.txt`.

### Local build configuration (the only deviation)

`minimp3.c` defines `MINIMP3_NO_SIMD` in addition to
`MINIMP3_IMPLEMENTATION`:

- the Cortex-M55 device build never had minimp3's SIMD paths — upstream
  gates NEON on `__aarch64__` and armv8.1-m is not aarch64 — so the device
  decodes with the scalar path either way;
- `tests/test_mp3_embedded.c` pins the decoded PCM with a committed golden
  hash. With the host's SSE2/NEON path enabled that hash would be a property
  of the build machine; with the scalar path it is a property of the
  decoder, and host output equals device output.

### Cost, measured (not estimated)

| what | bytes | measured with |
|------|-------|---------------|
| caller-supplied instance (decoder + staging + PCM scratch) | 16,384 | `NOCTILIO_MP3_INSTANCE_BYTES`, asserted in `src/codec/mp3_embedded.c` |
| — of which `mp3dec_t` | 6,668 | `sizeof(mp3dec_t)` |
| peak stack inside one `mp3dec_decode_frame` call | 17,744 | `-fstack-usage`, host clang -O2 **and** arm-none-eabi-gcc -Os cortex-m55 (identical) |

The 17,744 B frame is `mp3dec_scratch_t` (16,256 B) plus locals, allocated
by minimp3 itself on entry to `mp3dec_decode_frame`. It is not relocatable
without patching the vendored source, so it is a **stack budget the caller
must provision**: a task that calls `noctilio_mp3_read` needs ~18 KiB of
stack headroom above its own frame. This is the honest cost of minimp3 and
the reason `docs/MP3_EMBEDDED.md` states it next to the API.

### Why not compiled as its own CMake source

`cmake/link_all_check.cmake` compares `add_library(noctilio ...)`'s source
list against a glob of `src/**/*.c`; a source outside `src/` cannot be
expressed in that list (it is reported as "lists source file(s) that do not
exist"). So the implementation is compiled by inclusion from
`src/codec/mp3_embedded.c` — exactly one definition site, one object in
`libnoctilio.a`, and the archive stays self-contained for install consumers.
`minimp3.c` must therefore never be added to a CMake target: two definition
sites are a duplicate-symbol link error.
