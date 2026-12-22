cmake_minimum_required(VERSION 3.24)

# Version: read from the header, never restated here. docs/VERSIONING.md.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/include/noctilio/noctilio_version.h" NOCTILIO_VERSION_H)
foreach(_part MAJOR MINOR PATCH)
  string(REGEX MATCH "#define NOCTILIO_VERSION_${_part} +([0-9]+)" _m "${NOCTILIO_VERSION_H}")
  set(NOCTILIO_VERSION_${_part} "${CMAKE_MATCH_1}")
endforeach()
project(noctilio VERSION ${NOCTILIO_VERSION_MAJOR}.${NOCTILIO_VERSION_MINOR}.${NOCTILIO_VERSION_PATCH} LANGUAGES C)

# ── Options ──────────────────────────────────────────────────────────────
option(NOCTILIO_BUILD_TESTS   "Build CTest suite"              ON)
option(NOCTILIO_BUILD_TOOLS   "Build helper tools (wav play)"  OFF)
option(NOCTILIO_ENABLE_ASAN   "AddressSanitizer + UBSan"       OFF)
option(NOCTILIO_ENABLE_COV    "gcov coverage"                  OFF)

# Consumer-wiring lane (ADR 0004/0007 WP D). OFF by default: the normal
# host/device build keeps the vendored minimp3 fallback and needs neither a
# Rust toolchain nor a kin-lib checkout. When ON, the `kincapi-shim` preset
# compiles shim/mp3_kincapi.c against kin-lib's libkincapi.a and runs the
# SAME fixture/golden test as the fallback through that shim. It is an
# opt-in proof, not a pin: no third_party/ gitlink or PINS record is added.
option(NOCTILIO_KINCAPI_SHIM  "Prove the lib-mp3 consumer shim"  OFF)

# ── SIMD backend selection (compile-time) ────────────────────────────────
# Valid: scalar, sse, neon, mve
# Host builds default to scalar; firmware builds pass -DNOCTILIO_SIMD=mve
set(NOCTILIO_SIMD "scalar" CACHE STRING "SIMD backend: scalar|sse|neon|mve")
set_property(CACHE NOCTILIO_SIMD PROPERTY STRINGS scalar sse neon mve)

if(NOT NOCTILIO_SIMD MATCHES "^(scalar|sse|neon|mve)$")
    message(FATAL_ERROR "NOCTILIO_SIMD must be scalar, sse, neon, or mve (got: ${NOCTILIO_SIMD})")
endif()

# ── Compiler flags ───────────────────────────────────────────────────────
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# ── SIMD compile flags ───────────────────────────────────────────────────
# Never assume a flag is supported. -mfpu / -mfloat-abi are GCC and 32-bit-ARM
# only and are rejected outright by Apple clang on arm64; -msse4.1 means nothing
# on an ARM target. Probe each flag and add only what the active compiler
# actually accepts, so every backend builds on the host it is meant for.
include(CheckCCompilerFlag)

if(NOCTILIO_SIMD STREQUAL "sse")
    # SSE4.1 requires an x86 target. On Apple Silicon that means an explicit
    # x86_64 slice (Rosetta is needed to *run* the tests, but compiling and the
    # ARM cross-check still prove the backend builds). CMake's AppleClang
    # support auto-adds -arch arm64 for the native default, so REPLACE the
    # architecture via CMAKE_OSX_ARCHITECTURES rather than appending -arch
    # x86_64 — two -arch flags would make clang build a fat arm64+x86_64
    # object, and the SSE headers are rejected on the arm64 slice.
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        set(CMAKE_OSX_ARCHITECTURES "x86_64" CACHE STRING
            "Build architectures for OSX" FORCE)
        # check_*_flag try-compiles do NOT inherit add_compile_options(), so
        # the -msse4.1 probe below must get the same x86_64 target or clang
        # rejects the flag as unsupported for the default arm64 target.
        set(CMAKE_REQUIRED_FLAGS "-arch x86_64")
    endif()
    check_c_compiler_flag("-msse4.1" NOCTILIO_CC_HAS_SSE41)
    if(NOT NOCTILIO_CC_HAS_SSE41)
        message(FATAL_ERROR "NOCTILIO_SIMD=sse but the compiler rejects -msse4.1")
    endif()
    add_compile_options(-msse4.1)

elseif(NOCTILIO_SIMD STREQUAL "neon")
    # AArch64: NEON is architecturally mandatory, no flag required (and Apple
    # clang rejects -mfpu on arm64). 32-bit ARM needs the explicit GCC flags.
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^armv7|^arm$")
        check_c_compiler_flag("-mfpu=neon" NOCTILIO_CC_HAS_NEON_FPU)
        check_c_compiler_flag("-mfloat-abi=hard" NOCTILIO_CC_HAS_HARD_FLOAT)
        if(NOT NOCTILIO_CC_HAS_NEON_FPU OR NOT NOCTILIO_CC_HAS_HARD_FLOAT)
            message(FATAL_ERROR "NOCTILIO_SIMD=neon on 32-bit ARM needs -mfpu=neon -mfloat-abi=hard")
        endif()
        add_compile_options(-mfpu=neon -mfloat-abi=hard)
    endif()

elseif(NOCTILIO_SIMD STREQUAL "mve")
    # MVE/Helium is enabled by -mcpu=cortex-m55 (set in
    # cmake/toolchains/arm-none-eabi-gcc.cmake), which turns on the
    # architectural MVE extension for Cortex-M55. -mfpu=auto is not used
    # anywhere in this build; nothing to add here.
endif()

# The -arch x86_64 probe override above must not leak: CMAKE_REQUIRED_FLAGS
# is consumed by every later check_* / try_compile probe in this configure
# (including find_package probes in subdirectories), so restore it here.
set(CMAKE_REQUIRED_FLAGS "")

add_compile_options(-Wall -Wextra -Wpedantic -Werror -Wno-unused-parameter)
add_compile_options(-fno-omit-frame-pointer)

# ── Deterministic FP: never fuse a multiply-add ──────────────────────────
#
# tests/test_mp3_embedded.c and tests/test_arena.c pin the engine's output as
# FNV-1a 64 constants. A constant is only a golden if the bytes are the same
# on every host, and a fused multiply-add makes them a property of the ISA and
# the compiler instead of a property of the source:
#
#   * clang on aarch64 fuses a single-expression `a * b + c` into an FMA even
#     at -O0 (its -ffp-contract default is `on`): one rounding, not two;
#   * x86-64 has no FMA at all unless -mfma is given, so the same source
#     rounds twice; gcc does not fuse at -O0 or -O2 either;
#   * -ffp-contract=fast fuses across statements, a third answer.
#
# Measured at one commit, before this flag (macOS, this tree):
#   scalar and NEON (arm64 clang)  decoded the fixture to 0xf9779507a4c3bcf2
#   SSE (x86-64 clang) and gcc-15  decoded it to        0x5c13e0ea27427c1d
# and the render golden split the same way. That is why the Linux CI legs
# failed while macOS passed: the CI legs are x86-64 gcc (no FMA) and arm64 gcc
# (no fusion), the passing desk is arm64 clang.
#
# -ffp-contract=off makes every multiply, add and divide round on its own,
# which IEEE 754 specifies exactly, so the source determines the bits. It is
# not a tolerance and it is not a per-platform constant: it is the same
# arithmetic on every host. tests/test_fp_determinism.c fails if this flag is
# ever removed or a compiler ignores it.
#
# Deliberately not covered here: the wasm build passes its own flags
# (scripts/build-noctilio-wasm.mjs) — wasm32 has no FMA, so it cannot fuse and
# already rounds per operation; and the standalone MVE gate scripts compile
# with their own flags, where the MVE backend's fused mix is a documented,
# bounded divergence (tests/test_simd_parity.c:216), not a pinned golden.
if(NOT MSVC)
    add_compile_options(-ffp-contract=off)
endif()

if(NOCTILIO_ENABLE_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
    add_link_options(-fsanitize=address,undefined)
endif()

if(NOCTILIO_ENABLE_COV)
    add_compile_options(--coverage -fprofile-arcs -ftest-coverage)
    add_link_options(--coverage)
endif()

# ── Library ──────────────────────────────────────────────────────────────
add_library(noctilio STATIC
    # Core
    src/core/engine.c
    src/core/arena.c
    src/core/track.c
    src/core/crossfade.c
    src/core/mixer.c
    src/core/bus.c
    # Stage 2a: host-driven two-track ping-pong with optional crossfade.
    src/core/pingpong.c
    # Albatross transport: pure playback state, separate from the audio path.
    src/core/transport.c

    # DSP
    src/dsp/fft.c
    src/dsp/filter.c
    src/dsp/resample.c
    src/dsp/pitch.c
    src/dsp/window.c
    src/dsp/gain.c
    # Stage 1b: causal multi-band flux + comb/PLL beat tracker (caller-owned
    # instance, no allocation in init/push/poll).
    src/dsp/beat.c

    # Platform SIMD backend (selected at compile time)
    src/platform/${NOCTILIO_SIMD}/dsp_backend.c

    # Spectral tile engine
    src/spectro/spectro.c
    src/spectro/spectro_cache.c
    src/spectro/spectro_column.c
    src/spectro/spectro_refine.c

    # Variable-Q analysis core (prototype; beside the tile engine, not replacing it)
    src/vq/vq_plan.c
    src/vq/vq_core.c
    src/vq/vq_meter.c

    # Codec: file WAV (stdio, host) + embedded MP3 (caller instance and
    # read callback, no stdio, no heap). They are independent TUs on
    # purpose — see src/codec/mp3_embedded.c's header comment.
    src/codec/codec.c
    src/codec/mp3_embedded.c
)

target_include_directories(noctilio
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Public define so consumers can query the backend
target_compile_definitions(noctilio PUBLIC
    NOCTILIO_SIMD_${NOCTILIO_SIMD}=1
)

# libm is a real link dependency of the archive (sinf/cosf/powf across dsp/ and
# spectro/) and a STATIC library cannot carry it in its own link step: it must
# travel with the exported target or every Linux consumer has to know to add
# -lm itself. UNIX is false for the Generic bare-metal toolchain, so the ARM
# build is untouched.
if(UNIX)
    target_link_libraries(noctilio PUBLIC m)
endif()

# ── Link-all gate (worklist 0.4) ─────────────────────────────────────────
# libnoctilio is STATIC, so the linker never checks that its object set is
# self-consistent: an unresolved symbol stays unresolved until a *consumer*
# links. That is exactly how 3c0daec shipped — src/spectro/spectro_column.c
# was on disk but absent from add_library(), and every test binary failed with
# `undefined: _noctilio_spectro_push`, one commit before the fix (3ad8a91).
#
# Two halves, both cheap:
#   1. `noc_link_all` — the SAME source list as a SHARED library with
#      undefined symbols as errors, so an incomplete list fails during
#      `cmake --build` instead of at the far end of the pipeline.
#   2. `cmake/link_all_check.cmake` — a glob of src/**/*.c compared against
#      this target's own SOURCES property, run at configure time AND as the
#      `test_link_all_sources` CTest entry. A file added to the tree but
#      forgotten by the build is a named error, not a link failure later.
get_target_property(NOCTILIO_LIB_SOURCES noctilio SOURCES)

# The glob check is pure file inspection: run it for EVERY build, including the
# bare-metal cross build, because that is where a forgotten source file would
# be discovered latest (no host tests to fail).
if(NOCTILIO_BUILD_TESTS)
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/link_all_check.cmake)
  noc_link_all_check(${CMAKE_CURRENT_SOURCE_DIR}/src ${NOCTILIO_LIB_SOURCES})
endif()

# The link half needs a host linker that checks shared-object symbols.
if(NOT CMAKE_CROSSCOMPILING)
  add_library(noc_link_all SHARED ${NOCTILIO_LIB_SOURCES})
  target_include_directories(noc_link_all
      PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_definitions(noc_link_all PRIVATE NOCTILIO_SIMD_${NOCTILIO_SIMD}=1)
  if(APPLE)
    # ld64 already treats an undefined symbol in a dylib as an error (the
    # `-undefined error` spelling of that default is deprecated and warns);
    # -fatal_warnings makes any remaining link warning fatal too.
    target_link_options(noc_link_all PRIVATE -Wl,-fatal_warnings)
  else()
    # GNU ld silently allows undefined symbols in a shared object: say no.
    target_link_options(noc_link_all PRIVATE -Wl,--no-undefined)
  endif()
  # Never installed: this artefact exists only to fail the build.
  set_target_properties(noc_link_all PROPERTIES
      OUTPUT_NAME noc_link_all
      EXCLUDE_FROM_ALL OFF)
  if(UNIX)
    # Same libm dependency as the archive; needed by --no-undefined on GNU ld.
    target_link_libraries(noc_link_all PRIVATE m)
  endif()
endif()

# ── Tests ────────────────────────────────────────────────────────────────
# Host-only: a bare-metal (NOCTILIO_SIMD=mve) build cannot link or run host
# test executables, so the CTest suite is skipped when cross-compiling.
if(NOCTILIO_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    enable_testing()
    add_subdirectory(tests)

    # ── Embedded MP3 decoder (device path) ──────────────────────────────
    # Registered here rather than through tests/noc_test() because it needs
    # two things the helper does not provide: the committed MP3 fixture's
    # directory baked in as a compile definition (like test_spectro_golden's
    # NOCTILIO_GOLDEN_DIR), and -UNDEBUG so its asserts stay live in a
    # Release build (tests/CMakeLists.txt scopes that flag to its own
    # directory).
    add_executable(test_mp3_embedded tests/test_mp3_embedded.c)
    target_link_libraries(test_mp3_embedded PRIVATE noctilio m)
    target_include_directories(test_mp3_embedded PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(test_mp3_embedded PRIVATE
        NOCTILIO_MP3_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    if(NOT MSVC)
        target_compile_options(test_mp3_embedded PRIVATE -UNDEBUG)
    else()
        target_compile_options(test_mp3_embedded PRIVATE /UNDEBUG)
    endif()
    add_test(NAME test_mp3_embedded COMMAND test_mp3_embedded)
    set_tests_properties(test_mp3_embedded PROPERTIES LABELS "codec")

    # ── lib-mp3 consumer shim (opt-in kincapi-shim lane) ───────────────
    # The shim lives in shim/, NOT src/: it defines the same noctilio_mp3_*
    # symbols as the embedded object and is an ALTERNATIVE to it, never a
    # second object in libnoctilio.a. This target links the shim INSTEAD of
    # libnoctilio, so the existing golden test below runs unchanged against
    # lib-mp3 through libkincapi.a. The default lane above is untouched.
    if(NOCTILIO_KINCAPI_SHIM)
        set(NOCTILIO_KIN_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../kin-lib"
            CACHE PATH "kin-lib source root providing the libkincapi.a facade")
        set(NOCTILIO_KINCAPI_ARCHIVE
            "${NOCTILIO_KIN_LIB_DIR}/build/cargo/release/libkincapi.a"
            CACHE FILEPATH "lib-capi facade archive built by kin-lib")
        if(NOT EXISTS "${NOCTILIO_KIN_LIB_DIR}/Cargo.toml")
            message(FATAL_ERROR
                "kincapi-shim: no kin-lib workspace at NOCTILIO_KIN_LIB_DIR='"
                "${NOCTILIO_KIN_LIB_DIR}'. The shim lane is opt-in and fails "
                "closed when its source dependency is absent.")
        endif()
        find_program(NOCTILIO_CARGO NAMES cargo REQUIRED)
        find_program(NOCTILIO_SHIM_NM NAMES llvm-nm nm REQUIRED)

        # kin-lib owns its own build directory (.cargo/config.toml); never
        # reach into its source tree to write a second target directory.
        add_custom_command(OUTPUT "${NOCTILIO_KINCAPI_ARCHIVE}"
            COMMAND "${NOCTILIO_CARGO}" build --locked --release -p lib-capi
            WORKING_DIRECTORY "${NOCTILIO_KIN_LIB_DIR}"
            COMMENT "kin-lib: build the one libkincapi.a facade archive"
            VERBATIM)
        add_custom_target(kinlib_capi_facade DEPENDS "${NOCTILIO_KINCAPI_ARCHIVE}")

        add_library(noctilio_mp3_kincapi STATIC shim/mp3_kincapi.c)
        target_include_directories(noctilio_mp3_kincapi PUBLIC
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
            "$<BUILD_INTERFACE:${NOCTILIO_KIN_LIB_DIR}/crates/lib-mp3/include>")
        add_dependencies(noctilio_mp3_kincapi kinlib_capi_facade)

        add_executable(test_mp3_kincapi tests/test_mp3_embedded.c)
        target_link_libraries(test_mp3_kincapi PRIVATE
            noctilio_mp3_kincapi "${NOCTILIO_KINCAPI_ARCHIVE}")
        if(UNIX)
            target_link_libraries(test_mp3_kincapi PRIVATE m)
        endif()
        target_compile_definitions(test_mp3_kincapi PRIVATE
            NOCTILIO_MP3_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
        if(NOT MSVC)
            target_compile_options(test_mp3_kincapi PRIVATE -UNDEBUG)
        else()
            target_compile_options(test_mp3_kincapi PRIVATE /UNDEBUG)
        endif()
        add_test(NAME test_mp3_kincapi COMMAND test_mp3_kincapi)
        set_tests_properties(test_mp3_kincapi PROPERTIES LABELS "codec;kinlib")

        # Runtime proof above + symbol proof here: no mp3dec_* and no heap
        # crept into the shim. Both halves fail loudly, never skip.
        add_test(NAME test_mp3_kincapi_symbols
            COMMAND ${CMAKE_COMMAND}
                "-DSHIM_ARCHIVE=$<TARGET_FILE:noctilio_mp3_kincapi>"
                "-DNM=${NOCTILIO_SHIM_NM}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/kincapi_symbols.cmake")
        set_tests_properties(test_mp3_kincapi_symbols PROPERTIES LABELS "kinlib")
    endif()

    # ── Static-arena variant ────────────────────────────────────────────
    # Registered here rather than through tests/noc_test() for the same two
    # reasons as test_mp3_embedded above: it compiles tests/noc_alloc_hook.c
    # alongside the test (the counting allocator can only be linked into ONE
    # binary per target, and that binary has to be this one), and that extra
    # source is not something the noc_test() helper takes. It gates four
    # things: the size query vs the compile-time macro, the three arena
    # refusals, byte-identical output against a hash captured before the
    # arena existed, and zero allocations across the arena lifecycle.
    add_executable(test_arena tests/test_arena.c tests/noc_alloc_hook.c)
    target_link_libraries(test_arena PRIVATE noctilio m)
    target_include_directories(test_arena PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(NOT MSVC)
        target_compile_options(test_arena PRIVATE -UNDEBUG)
    else()
        target_compile_options(test_arena PRIVATE /UNDEBUG)
    endif()
    add_test(NAME test_arena COMMAND test_arena)
    # Fail closed: the binary still runs every other assertion and exits 77
    # where no allocator hook exists, but CTest no longer translates that into
    # a skip. A skipped purity half is not a proof, so it is a red gate.
    set_tests_properties(test_arena PROPERTIES LABELS "core")

    # ── FP determinism gate ─────────────────────────────────────────────
    # The goldens above and in test_mp3_embedded are constants, which is only
    # legitimate if the same source rounds the same way everywhere. The one
    # measured way it did NOT was multiply-add fusion, and that failure is
    # invisible on the platform that happens to fuse identically to the
    # committed pin. This test asserts the property directly instead of
    # hoping a golden notices: a fused `a * b + c` is a named failure, on any
    # host, with no fixture and no golden of its own. See the
    # -ffp-contract=off block above for the measurements behind it.
    add_executable(test_fp_determinism tests/test_fp_determinism.c)
    target_link_libraries(test_fp_determinism PRIVATE noctilio m)
    target_include_directories(test_fp_determinism PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(NOT MSVC)
        target_compile_options(test_fp_determinism PRIVATE -UNDEBUG)
    else()
        target_compile_options(test_fp_determinism PRIVATE /UNDEBUG)
    endif()
    add_test(NAME test_fp_determinism COMMAND test_fp_determinism)
    set_tests_properties(test_fp_determinism PROPERTIES LABELS "dsp")

    # ── Variable-Q host benchmark (helper binary + smoke test) ─────────
    # Built for every host test lane so it cannot rot. `--smoke` runs one
    # tiny config and prints a HOST-ONLY wall clock; there is deliberately
    # NO timing threshold in CTest — a host stopwatch is not a device gate.
    # The full tool (no arguments) is run by hand and its numbers are
    # recorded in docs/VQ_BENCH.md.
    add_executable(vq_bench tools/vq_bench.c)
    target_link_libraries(vq_bench PRIVATE noctilio m)
    target_include_directories(vq_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME vq_bench_smoke COMMAND vq_bench --smoke)
    set_tests_properties(vq_bench_smoke PROPERTIES LABELS "vq")

    # ── Arena purity gate (symbol level) ────────────────────────────────
    # test_arena proves the arena LIFECYCLE (init_with_arena, render,
    # shutdown) allocates zero times at RUNTIME, with a counting allocator.
    # This gate constrains the same thing at SYMBOL level, over EVERY object
    # in the archive, including the ones a runtime test cannot isolate.
    #
    # It is an ALLOWLIST, not a core-only scan. Five subsystems may reference
    # the allocator, each for a stated reason (control-path contexts and the
    # separate spectrogram engine); everything else — the lifecycle objects,
    # the mix path and the whole dsp primitives layer — must reference none.
    # So a calloc creeping into track.c, bus.c, dsp/gain.c or dsp/resample.c
    # is a named failure here, and src/dsp and src/codec are inside the gate's
    # view rather than outside it. What this gate does NOT claim: that the
    # allowlisted paths are heap-free. They are not; docs/ARENA.md §9 lists
    # them and why.
    #
    # Same shape as kestrel's `library-purity` (a generated script run as a
    # CTest entry from the top-level CMakeLists) because the rule is the same
    # family rule: the claim gets a gate, not a review promise. Generated into
    # the build dir, so no source file is added for it.
    find_program(NOCTILIO_HOST_NM NAMES llvm-nm nm)
    if(NOCTILIO_HOST_NM AND NOT MSVC)
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/arena_purity.cmake" [==[
# arena_purity.cmake (generated at configure time by noctilio/CMakeLists.txt).
#
# Scans EVERY member of the archive for undefined allocator symbols.
#
#   allowlist (may reference malloc/calloc/realloc/free):
#     arena.c.o         the heap branch noc_scratch_malloc() — malloc/free ONLY
#     fft.c.o           FFT plan twiddles (control path)
#     pitch.c.o         vocoder context + per-channel planes (control path)
#     codec.c.o         file codec context (control path; no filesystem on device)
#     spectro.c.o       spectrogram planes (separate subsystem, own budget knob)
#     spectro_refine.c.o spectrogram refine planes (same subsystem)
#     vq_core.c.o       variable-Q prototype: FFT plans + buffers at init ONLY;
#                       push/finish/getters/copy allocate nothing (control path)
#
#   everything else: NO allocator reference at all. That includes the five
#   objects the arena lifecycle is made of (engine, track, mixer, bus,
#   crossfade) and every dsp primitive.
if(NOT EXISTS "${ARCHIVE}")
  message(FATAL_ERROR "arena-purity: archive not found: ${ARCHIVE}")
endif()
execute_process(COMMAND "${NM}" -u "${ARCHIVE}"
                OUTPUT_VARIABLE _out
                RESULT_VARIABLE _rc
                ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "arena-purity: ${NM} -u failed (${_rc}): ${_err}")
endif()

string(REPLACE "\r\n" "\n" _out "${_out}")
string(REPLACE "\n" ";" _lines "${_out}")

# The objects that own the engine lifecycle: the arena carve lives here, and
# so does every function the render path calls into. They may not allocate.
set(_core engine.c.o track.c.o mixer.c.o bus.c.o crossfade.c.o)
# Allowlisted allocators (see the header comment above).
set(_allow arena.c.o fft.c.o pitch.c.o codec.c.o spectro.c.o spectro_refine.c.o vq_core.c.o)
set(_seen_members "")
set(_violations "")
set(_arena_syms "")
set(_alloc_refs 0)
set(_cur "")

foreach(_line IN LISTS _lines)
  # nm dialects differ: llvm-nm/GNU print "                 U _malloc",
  # Apple's nm -u over an archive prints the bare symbol. Strip, then accept
  # both, so the gate is not silently blind on one of them.
  string(STRIP "${_line}" _t)
  if(_t MATCHES "^([A-Za-z0-9_.+-]+)\\.o:$")
    set(_cur "${CMAKE_MATCH_1}.o")
    list(APPEND _seen_members "${_cur}")
  elseif(_t MATCHES "^(U[ \\t]+)?_?(malloc|calloc|realloc|free)$")
    set(_sym "${CMAKE_MATCH_2}")
    math(EXPR _alloc_refs "${_alloc_refs} + 1")
    list(FIND _allow "${_cur}" _is_allowed)
    if(_is_allowed EQUAL -1)
      list(APPEND _violations "${_cur}: ${_sym}")
    elseif(_cur STREQUAL "arena.c.o")
      list(APPEND _arena_syms "${_sym}")
      if(NOT (_sym STREQUAL "malloc" OR _sym STREQUAL "free"))
        list(APPEND _violations "${_cur}: ${_sym} (the heap branch takes malloc/free only)")
      endif()
    endif()
  endif()
endforeach()

# Anti-vacuity 1: every core object and every allowlisted object must have been
# seen, or the parser matched nothing and a clean result would mean nothing.
foreach(_m IN LISTS _core _allow)
  list(FIND _seen_members "${_m}" _i)
  if(_i EQUAL -1)
    message(FATAL_ERROR "arena-purity: ${_m} absent from the archive — the scan saw no such object (nm output format changed, or the file left the build)")
  endif()
endforeach()

# Anti-vacuity 2: the archive must contain allocator references somewhere (the
# allowlisted subsystems all allocate) — otherwise the scan is blind and a
# clean core is a false green.
if(_alloc_refs EQUAL 0)
  message(FATAL_ERROR "arena-purity: no allocator reference found anywhere in the archive — the scan is not seeing symbols, so a clean core proves nothing")
endif()

# Positive: the heap branch must still be the one place malloc/free live.
foreach(_need malloc free)
  list(FIND _arena_syms "${_need}" _i)
  if(_i EQUAL -1)
    message(FATAL_ERROR "arena-purity: arena.c.o references no ${_need} — the heap branch this gate is written against has moved; update the gate deliberately")
  endif()
endforeach()

if(_violations)
  string(REPLACE ";" "\n  " _pretty "${_violations}")
  message(FATAL_ERROR "arena-purity: allocator referenced outside the allowlist:\n  ${_pretty}\nAllowlisted: arena.c (malloc/free, heap branch only), fft.c, pitch.c, codec.c, spectro.c, spectro_refine.c, vq_core.c (init only). Everything else — including engine.c, track.c, mixer.c, bus.c, crossfade.c and every dsp primitive — must be allocation-free. Carry the scratch in the arena instead.")
endif()

message(STATUS "arena-purity: ${_alloc_refs} allocator reference(s) in the archive, all inside the allowlist (arena heap branch, fft plans, vocoder, file codec, spectro planes, variable-Q init); the core lifecycle + dsp primitives reference none")
]==])
        add_test(NAME test_arena_purity
            COMMAND ${CMAKE_COMMAND}
                "-DARCHIVE=$<TARGET_FILE:noctilio>"
                "-DNM=${NOCTILIO_HOST_NM}"
                -P "${CMAKE_CURRENT_BINARY_DIR}/arena_purity.cmake")
        set_tests_properties(test_arena_purity PROPERTIES LABELS "build")
    endif()
endif()

# ── Tools ────────────────────────────────────────────────────────────────
if(NOCTILIO_BUILD_TOOLS)
    add_executable(spectro_bench tools/spectro_bench.c)
    target_link_libraries(spectro_bench PRIVATE noctilio m)
    target_include_directories(spectro_bench PRIVATE ${CMAKE_SOURCE_DIR}/include)
    # Gate the pyramid-cost prediction AND real-time headroom in CTest (host
    # only: the bench binary cannot execute when cross-compiled). RUN_SERIAL is
    # not optional: the bench is wall-clock sensitive and this test has already
    # failed once inside a fully parallel suite run while passing in isolation
    # (docs/NOCTILIO_AUDIT.md, "Known losses"). It costs ~107 s in a Debug+ASan
    # build, so it owns the lane rather than sharing it.
    if(NOCTILIO_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
        add_test(NAME spectro_bench_gate COMMAND spectro_bench --gate)
        set_tests_properties(spectro_bench_gate PROPERTIES
            LABELS "spectro"
            RUN_SERIAL ON)
    endif()
endif()

# ── Web ABI / wasm (Stage A) ─────────────────────────────────────────────
# noctilio.wasm is built by node scripts/build-noctilio-wasm.mjs (pinned
# wasi-sdk clang, wasm32 reactor, exports the nw_* surface declared in
# wasm/noctilio_web_abi.h over the unchanged C DSP). This target only wires
# that script into the build graph: it adds no library source, no test and
# no preset of its own. Parity is gated by
# `node --test tests/wasm/parity.test.mjs`, not by CTest, so the host suite
# stays at 31 tests.
find_program(NOCTILIO_NODE node)
if(NOCTILIO_NODE)
    add_custom_target(noctilio-wasm
        COMMAND ${NOCTILIO_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/build-noctilio-wasm.mjs
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Building pinned noctilio.wasm (Stage A web ABI)"
        VERBATIM)
else()
    # No silent skip: building the wasm target without node fails loudly
    # and names the missing tool.
    add_custom_target(noctilio-wasm
        COMMAND ${CMAKE_COMMAND} -E echo "noctilio-wasm: missing tool: node (required to run scripts/build-noctilio-wasm.mjs)"
        COMMAND ${CMAKE_COMMAND} -E false)
endif()

# ── Install / CMake package ──────────────────────────────────────────────
# find_package(noctilio) + noctilio::noctilio. Only the static archive and the
# public headers under include/noctilio/ ship: tests/, tools/, noc_link_all (a
# build-time link gate) and the op-table/toolchain cmake files never do.
# docs/PACKAGING.md.
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS noctilio
    EXPORT noctilioTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# Directory, not a file list: the public surface is the whole include/noctilio/
# tree, and the headers include each other with that prefix
# ("noctilio/noctilio_types.h"), so the layout must be preserved verbatim.
install(DIRECTORY include/noctilio DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# The export file *is* the package config (libm travels with the target).
install(EXPORT noctilioTargets
    FILE noctilioConfig.cmake
    NAMESPACE noctilio::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/noctilio
)

# Version comes from include/noctilio/noctilio_version.h via project(VERSION)
# above; no literal is restated here. docs/VERSIONING.md.
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/noctilioConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(FILES "${CMAKE_CURRENT_BINARY_DIR}/noctilioConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/noctilio
)
