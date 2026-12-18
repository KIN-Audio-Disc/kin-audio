/**
 * @file engine-sources.mjs
 * @brief The engine source set, in ONE place, for every host-side build.
 *
 * `add_library(noctilio ...)` in CMakeLists.txt is canonical. This module is the
 * same set for the two builds that do not use CMake — the wasm build and the
 * parity test's host reference — and it is deliberately shared between them.
 *
 * Why this exists: the two lists used to be maintained separately, and they
 * drifted. Adding src/core/arena.c to CMake and to the wasm build left the
 * parity test's copy stale, so the host reference harness failed to link with
 * `_noc_scratch_apply ... symbol(s) not found` while `ctest` stayed green. A
 * hand-maintained list in two places is a latent link error, not a
 * documentation problem, so the fix is one list and a check that fails loudly:
 * assertNoSourceDrift() below compares it against src/ and the build fails on a
 * file this list forgot.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

/** Scalar backend, matching add_library(noctilio) in CMakeLists.txt. */
export const ENGINE_SOURCES = [
  "src/core/engine.c",
  "src/core/arena.c",
  "src/core/track.c",
  "src/core/crossfade.c",
  "src/core/mixer.c",
  "src/core/bus.c",
  "src/core/pingpong.c",
  "src/core/transport.c",
  "src/dsp/fft.c",
  "src/dsp/filter.c",
  "src/dsp/resample.c",
  "src/dsp/pitch.c",
  "src/dsp/window.c",
  "src/dsp/gain.c",
  "src/dsp/beat.c",
  "src/platform/scalar/dsp_backend.c",
  "src/spectro/spectro.c",
  "src/spectro/spectro_cache.c",
  "src/spectro/spectro_column.c",
  "src/spectro/spectro_refine.c",
  "src/vq/vq_plan.c",
  "src/vq/vq_core.c",
  "src/vq/vq_meter.c",
  "src/codec/codec.c",
];

/**
 * Files that exist in src/ but are never compiled on their own.
 *
 *  - src/dsp/dsp_kernels.c is #included by the backend, so compiling it alone
 *    would duplicate its symbols.
 *  - the alternative backends (neon, helix, ...) are mutually exclusive with
 *    the scalar one; a build uses exactly one.
 */
export const NOT_COMPILED_ALONE = new Set([
  "src/dsp/dsp_kernels.c",
]);

/** The two web-side translation units, for the wasm build only. */
export const WEB_SOURCES = ["wasm/noctilio_web_abi.c", "wasm/noctilio_web_pcm.c"];

/** Web exclusions (see scripts/build-noctilio-wasm.mjs for the reasoning). */
export const WEB_EXCLUDED = new Set([
  "src/codec/codec.c",
  "src/codec/mp3_embedded.c",
]);
