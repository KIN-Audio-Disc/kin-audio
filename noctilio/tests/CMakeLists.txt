# Noctilio test suite — CTest + assert (matches KIN host-test pattern)
#
# Each test is a standalone executable with a main() that returns 0 on pass,
# non-zero on fail. CTest runs them; ASan/UBSan catch memory issues.

# Tests assert by contract. A Release build defines NDEBUG, which compiles
# every assert() in this suite away — leaving the test binaries with no
# checks at all (and their setup variables unused, so -Werror fails the
# build). A test that cannot fail is not a test, so keep asserts live in
# every configuration.
if(NOT MSVC)
    add_compile_options(-UNDEBUG)
else()
    add_compile_options(/UNDEBUG)
endif()

# ── The ONE authoritative RAM budget ─────────────────────────────────────
# tests/noc_budget.cmake holds the single definition (256 KiB) and the
# measured split. The C tests get it as a generated header so no test file
# can restate the number; test_size_budget.cmake includes the same file.
include("${CMAKE_CURRENT_SOURCE_DIR}/noc_budget.cmake")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/noc_budget.h.in"
               "${CMAKE_CURRENT_BINARY_DIR}/noc_budget.h" @ONLY)

# Helper function: register a test
function(noc_test name label)
    add_executable(${name} ${name}.c)
    target_link_libraries(${name} PRIVATE noctilio m)
    target_include_directories(${name} PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_CURRENT_BINARY_DIR} # generated noc_budget.h
    )
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES LABELS "${label}")
endfunction()

# ── DSP primitive tests (one consolidated binary) ───────────────────────
noc_test(test_dsp_primitives "dsp")
noc_test(test_gain_staging "dsp")
noc_test(test_biquad     "dsp")
noc_test(test_window     "dsp")
noc_test(test_fft        "dsp")
noc_test(test_resample   "dsp")
noc_test(test_pitch_integrity     "dsp")

# Stage 1b: deterministic beat/BPM/phase estimation (generated fixtures,
# chunk-invariance, silence, ±2% drift, syncopation, golden event hash).
noc_test(test_beat "dsp")

# ── SIMD differential parity test ──────────────────────────────────────
#
# The build links exactly ONE SIMD backend into libnoctilio. To compare the
# active backend against the scalar reference we need the scalar
# implementation available AT THE SAME TIME, which a normal build never has.
# This object library therefore compiles src/platform/scalar/dsp_backend.c —
# the exact source the scalar backend ships from — with every one of its
# seven entry-point symbols renamed via -D defines, so the copies can coexist
# with whichever backend libnoctilio contains.
#
# When NOCTILIO_SIMD=scalar the test compares the scalar backend to itself
# (trivially passes); with neon/sse/mve compiled in it becomes the real
# differential check that catches interleaved-layout bugs.
add_library(noc_ref_scalar OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/platform/scalar/dsp_backend.c
)
target_compile_definitions(noc_ref_scalar PRIVATE
    NOCTILIO_SIMD_scalar=1
    noctilio__gain_stereo_f32_simd=ref_noctilio__gain_stereo_f32_simd
    noctilio__gain_ramp_stereo_f32_simd=ref_noctilio__gain_ramp_stereo_f32_simd
    noctilio__pan_stereo_f32_simd=ref_noctilio__pan_stereo_f32_simd
    noctilio__balance_stereo_f32_simd=ref_noctilio__balance_stereo_f32_simd
    noctilio__mix_stereo_f32_simd=ref_noctilio__mix_stereo_f32_simd
    noctilio__s16_to_f32_simd=ref_noctilio__s16_to_f32_simd
    noctilio__f32_to_s16_simd=ref_noctilio__f32_to_s16_simd
)
target_include_directories(noc_ref_scalar PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
)
add_executable(test_simd_parity test_simd_parity.c)
target_link_libraries(test_simd_parity PRIVATE noctilio m noc_ref_scalar)
target_include_directories(test_simd_parity PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
)
add_test(NAME test_simd_parity COMMAND test_simd_parity)
set_tests_properties(test_simd_parity PROPERTIES LABELS "dsp")

# ── Core tests ──────────────────────────────────────────────────────────
noc_test(test_mixer      "core")
noc_test(test_bus        "core")
noc_test(test_process    "core")
noc_test(test_tape       "core")
noc_test(test_track_pitch "core")

# P1.1: the two crossfade curves nothing selected (EQUAL_POWER,
# EXPONENTIAL). LINEAR keeps its audio coverage in test_process.c.
noc_test(test_crossfade_curves "core")

# Stage 1a: sticky completion events (track EOF, crossfade done, drain).
noc_test(test_events "core")

# Stage 2a: host-driven ping-pong (off/1000 ms fades, two alternations,
# config refusals, repeated-tick one-shot behaviour). All WAV fixtures are
# generated in the test; no binary files are committed.
noc_test(test_pingpong "core")

# P1.5: re-initialisation — shutdown/init cycles, and init-on-inited.
noc_test(test_reinit     "core")

# Albatross: the golden transport transition table, ported from KIN Connect.
noc_test(test_transport  "core")

# P1.3: end-to-end render coverage at 192 kHz (+ spectro at 96/192 kHz).
noc_test(test_render_192k "core")

# ── Allocation gate (worklist P1.6) ──────────────────────────────────────
# The counting allocator is compiled into this one binary only: it defines
# malloc/calloc/realloc/free (non-ASan builds) or installs the sanitizer's
# own malloc/free hooks (ASan builds — an interposed malloc would be shadowed
# by the sanitizer and the gate would pass vacuously). Exits 77 (SKIP) where
# neither mechanism exists rather than passing without measuring.
add_executable(test_no_alloc test_no_alloc.c noc_alloc_hook.c)
target_link_libraries(test_no_alloc PRIVATE noctilio m)
target_include_directories(test_no_alloc PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR})
add_test(NAME test_no_alloc COMMAND test_no_alloc)
set_tests_properties(test_no_alloc PROPERTIES
    LABELS "core"
    SKIP_RETURN_CODE 77
    SKIP_REGULAR_EXPRESSION "NOCTILIO_ALLOC_GATE_SKIPPED")

# ── Codec tests ─────────────────────────────────────────────────────────
noc_test(test_codec      "codec")

# Caller-owned byte-source decode: in-memory WAV -> static instance ->
# noctilio_track_load_source() -> noctilio_init/render/shutdown on the host.
noc_test(test_track_source "codec")

# ── Spectral tile engine tests ───────────────────────────────────────────
noc_test(test_spectro            "spectro")
noc_test(test_spectro_footprint   "spectro")
noc_test(test_spectro_refine     "spectro")
noc_test(test_spectro_cache      "spectro")
noc_test(test_spectro_peaks      "spectro")
noc_test(test_rfft               "dsp")
noc_test(test_bus_meter          "core")

# The cache test drives a producer thread and consumer threads concurrently
# (seqlock test), so it needs a threading library.
find_package(Threads REQUIRED)
target_link_libraries(test_spectro_cache PRIVATE Threads::Threads)

# ── MVE compile gate (G2) ───────────────────────────────────────────────
# MVE code can never execute on the host (no QEMU), but it must always
# compile under the real ARM toolchain. The check runs at test time so a
# missing compiler degrades to SKIP instead of breaking the suite.
find_program(NOCTILIO_ARM_CC arm-none-eabi-gcc)
add_test(NAME test_mve_compile
    COMMAND ${CMAKE_COMMAND}
        "-DARM_CC=${NOCTILIO_ARM_CC}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/.."
        "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/mve_gate"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/test_mve_compile.cmake)
set_tests_properties(test_mve_compile PROPERTIES
    LABELS "mve"
    SKIP_REGULAR_EXPRESSION "MVE_GATE_SKIPPED")

# ── MVE RUNTIME parity under QEMU (worklist P1.7) ───────────────────────
# The compile gate above proves MVE compiles; this one makes it EXECUTE.
# It builds a freestanding cortex-m55 image (no newlib) of the MVE backend
# plus symbol-renamed copies of the scalar reference and runs it on
# qemu-system-arm -M mps3-an547. Skips cleanly when either tool is missing.
#
# It asserts EXACT output: every kernel must match the scalar reference
# bit-for-bit, including the interleaved-stereo layout of the S16<->F32
# conversions. That assertion is the reason this gate exists — the MVE
# conversions used VMOVLB/VMOVLT, whose semantics differ from NEON's VMOVL
# (they take the bottom/top half of each ELEMENT pair, not of the vector),
# so the values were right and the layout was deinterleaved by a fixed
# offset applied to the gate itself, not the kernel. Now that the kernel uses
# VLDRH.S32/VSTRH.S32, both directions are exact across a vector body and a
# tail. A regression in either sequence fails the gate.
find_program(NOCTILIO_QEMU qemu-system-arm)
add_test(NAME test_mve_qemu
    COMMAND ${CMAKE_COMMAND}
        "-DARM_CC=${NOCTILIO_ARM_CC}"
        "-DQEMU=${NOCTILIO_QEMU}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/.."
        "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/mve_qemu_gate"
        "-DTIMEOUT_S=60"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/test_mve_qemu.cmake)
set_tests_properties(test_mve_qemu PROPERTIES
    LABELS "mve"
    TIMEOUT 180
    SKIP_REGULAR_EXPRESSION "MVE_QEMU_SKIPPED")

# ── Golden spectro tile (G4) ────────────────────────────────────────────
# Pins the tile pipeline against history: strict memcmp of a committed blob.
# Rewrite the blob with NOCTILIO_REGEN_GOLDEN=1 in the environment (or
# -DNOCTILIO_REGEN_GOLDEN=1 at compile time); see tests/golden/README.md.
add_executable(test_spectro_golden test_spectro_golden.c)
target_link_libraries(test_spectro_golden PRIVATE noctilio m)
target_include_directories(test_spectro_golden PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_spectro_golden PRIVATE
    NOCTILIO_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden")
add_test(NAME test_spectro_golden COMMAND test_spectro_golden)
set_tests_properties(test_spectro_golden PROPERTIES LABELS "spectro")

# ── Cross-target spectro golden (u8 tiles + engine-derived RGBA) ──────
# The corpus is committed under tests/fixtures/spectro-golden/. This test
# feeds its S16 input through the shipped F32 pipeline and compares BOTH
# tile bytes and RGBA bytes, so a consumer cannot restate the dB band map
# or the colour ramp. NOCTILIO_REGEN_SPECTRO_GOLDEN=1 rewrites the corpus
# only for an intentional pipeline/colour change.
add_executable(test_spectro_cross_golden test_spectro_cross_golden.c)
target_link_libraries(test_spectro_cross_golden PRIVATE noctilio m)
target_include_directories(test_spectro_cross_golden PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_spectro_cross_golden PRIVATE
    NOCTILIO_SPECTRO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/spectro-golden")
add_test(NAME test_spectro_cross_golden COMMAND test_spectro_cross_golden)
set_tests_properties(test_spectro_cross_golden PROPERTIES LABELS "spectro")

noc_test(test_spectro_config_validation "spectro")

# ── Variable-Q prototype core (separate from the spectro ABI) ──────────
# Plan getters, deterministic u8 image, short-stream safety, band mapping
# monotonicity, the shared meter against an independent reference, and the
# failure-code contract. Nothing here touches the spectro goldens.
noc_test(test_vq "vq")

# ── Refine-vs-pyramid differential (G3) ─────────────────────────────────
# The ADR headline invariant: a refined tile and a pyramid tile at the same
# fft_size/hop must hold byte-identical u8 values.
add_executable(test_spectro_differential test_spectro_differential.c)
target_link_libraries(test_spectro_differential PRIVATE noctilio m)
target_include_directories(test_spectro_differential PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src)
add_test(NAME test_spectro_differential COMMAND test_spectro_differential)
set_tests_properties(test_spectro_differential PROPERTIES LABELS "spectro")

# ── Link-all gate (worklist 0.4) ───────────────────────────────────────
# Two halves. The noc_link_all SHARED target (top-level CMakeLists.txt) is
# built by every `cmake --build` and fails when the source list cannot link;
# this entry runs the cheap half in CTest — a glob of src/**/*.c compared
# against the very list this build was configured with, so a source file that
# lands in the tree without a build entry is a named failure here instead of
# an `undefined symbol` in a consumer three commits later (3c0daec).
set(_noc_link_all_list "${CMAKE_CURRENT_BINARY_DIR}/link_all_sources.txt")
file(WRITE "${_noc_link_all_list}" "")
foreach(_src ${NOCTILIO_LIB_SOURCES})
    # get_target_property() hands back paths as written (relative to this
    # project). The list file is read from a test working directory, so
    # store ABSOLUTE paths and never depend on the reader's cwd.
    get_filename_component(_abs "${_src}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    file(APPEND "${_noc_link_all_list}" "${_abs}\n")
endforeach()
unset(_src)
unset(_abs)

add_test(NAME test_link_all_sources
    COMMAND ${CMAKE_COMMAND}
        "-DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/../src"
        "-DLIB_SOURCES=${_noc_link_all_list}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/test_link_all.cmake)
set_tests_properties(test_link_all_sources PROPERTIES LABELS "build")

# ── Engine layout gate (ARMOR) ────────────────────────────────────────
# Pins the HOST sizeof/offsetof of g_noc, especially the two pitch spill
# rings. Its machine-readable output is also the derived source for the
# counted-spill input in test_size_budget.cmake — no 57,344 literal there.
noc_test(test_engine_layout "footprint")

# ── Static-footprint budget gate (worklist 0.5) ────────────────────────
# THE combined RAM gate: static RAM (data + bss of the device objects,
# cross-compiled cortex-m55 -Os MVE) PLUS the DEV preset's configured
# buffers (reported by noc_footprint_query, the same preset
# test_spectro_footprint.c asserts) must fit tests/noc_budget.cmake's
# 256 KiB. Each half is asserted alone too. Skips cleanly when the ARM
# toolchain or size tool is absent.
#
# noc_footprint_query is a helper binary, not a test: it is the bridge that
# lets the gate see the buffer half without hand-copying the number.
add_executable(noc_footprint_query noc_footprint_query.c)
target_link_libraries(noc_footprint_query PRIVATE noctilio m)
target_include_directories(noc_footprint_query PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR})

find_program(NOCTILIO_ARM_SIZE arm-none-eabi-size)
find_program(NOCTILIO_ARM_NM arm-none-eabi-nm)
find_program(NOCTILIO_HOST_SIZE NAMES llvm-size size)
add_test(NAME test_size_budget
    COMMAND ${CMAKE_COMMAND}
        "-DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/../src"
        "-DSRC_LIST=${_noc_link_all_list}"
        "-DARM_CC=${NOCTILIO_ARM_CC}"
        "-DARM_SIZE=${NOCTILIO_ARM_SIZE}"
        "-DARM_NM=${NOCTILIO_ARM_NM}"
        "-DHOST_SIZE=${NOCTILIO_HOST_SIZE}"
        "-DHOST_LIB=${CMAKE_BINARY_DIR}/libnoctilio.a"
        "-DQUERY_BIN=$<TARGET_FILE:noc_footprint_query>"
        "-DLAYOUT_BIN=$<TARGET_FILE:test_engine_layout>"
        "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/size_gate"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/test_size_budget.cmake)
set_tests_properties(test_size_budget PROPERTIES
    LABELS "footprint"
    SKIP_REGULAR_EXPRESSION "SIZE_GATE_SKIPPED")
