/*
 * minimp3.c — the ONE definition site of the vendored minimp3 decoder.
 *
 * Upstream (https://github.com/lieff/minimp3, commit
 * ea99364f61c14656440e8d77e9c233ccf3124633) is a single-file, header-only
 * decoder: minimp3.h declares the API and, when MINIMP3_IMPLEMENTATION is
 * defined before it, also contains the implementation. This file is the
 * translation unit upstream's README documents for exactly that:
 *
 *     #define MINIMP3_IMPLEMENTATION
 *     #include "minimp3.h"
 *
 * It is COMPILED BY INCLUSION from src/codec/mp3_embedded.c, which is the
 * only place in noctilio that pulls the implementation in:
 *
 *     #include "../../third_party/minimp3/minimp3.c"
 *
 * Do NOT add this file to add_library(noctilio ...) in CMakeLists.txt. The
 * implementation would then be defined twice (once here, once through the
 * wrapper) and the link would fail with duplicate mp3dec_* symbols. The
 * same pattern as src/platform/dsp_kernels.c, which is included by each
 * SIMD backend and never compiled on its own.
 *
 * MINIMP3_NO_SIMD: minimp3 ships SSE2 (x86) and NEON (aarch64) fast paths.
 * They are disabled here on purpose, not by accident:
 *   - the Cortex-M55 device build never had them (minimp3 gates NEON on
 *     __aarch64__, and armv8.1-m is not aarch64), so the device decodes
 *     with the scalar path regardless;
 *   - tests/test_mp3_embedded.c pins the decoded PCM with a committed
 *     golden hash. Pinning output to the host's ISA would make that
 *     golden a property of the build machine instead of a property of the
 *     decoder. Scalar everywhere: host output == device output == golden.
 * Everything else is upstream, unmodified.
 */

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "minimp3.h"
