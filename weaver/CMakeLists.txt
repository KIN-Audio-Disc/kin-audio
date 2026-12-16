# weaver — the firmware playback queue.
#
# A fixed-capacity (64), no-heap, integer-only queue of (release_id, track_no)
# entries with repeat modes, a deterministic seed-driven shuffle, a versioned
# save/load image over a caller buffer, and pica-backed loaders that fill it
# from a release or a playlist. Frozen wire: docs/FORMAT.md.
#
# One CMake root => one compile_commands.json. The native build needs only
# cmake + clang, plus the sibling pica source tree for the catalog reader.
cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED CMAKE_C_COMPILER)
  find_program(WEAVER_CLANG clang)
  if(WEAVER_CLANG)
    set(CMAKE_C_COMPILER "${WEAVER_CLANG}" CACHE FILEPATH "C compiler" FORCE)
  endif()
endif()

project(weaver VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Freestanding, no float (guarded by -Werror=float-conversion), warnings are
# errors — same posture as the sibling engines.
add_compile_options(-Wall -Wextra -Werror -ffreestanding -fno-builtin -Werror=float-conversion)

option(WEAVER_SANITIZE "Enable ASan + UBSan on host builds" OFF)
if(WEAVER_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                      -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
endif()

# Switchable so a cross configure never links a host-only binary; default ON.
# The convention (and why) lives in ONE place: docs/TEST_SUITES.md.
option(WEAVER_BUILD_TESTS "Build CTest suite" ON)

# ---- pica: the catalog reader weaver loads through ----
#
# pica is a SIBLING engine in kin-engines and its own CMake root, so it is
# compiled here from source rather than added as a subdirectory (which would
# register pica's tests in weaver's ctest run). weaver calls exactly one
# symbol of it — pica_record_at — and never edits it: the header is included
# by its relative path (include/weaver/weaver.h -> "pica/pica.h") and the
# sources are listed from ../pica/src, so a pin of this repository pins both.
set(WEAVER_PICA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pica"
    CACHE PATH "kin-engines pica source tree (the catalog reader)")
if(NOT EXISTS "${WEAVER_PICA_DIR}/include/pica/pica.h")
  message(FATAL_ERROR
    "weaver needs pica at ${WEAVER_PICA_DIR} (kin-engines/pica); "
    "configure with -DWEAVER_PICA_DIR=<path to kin-engines/pica>")
endif()
file(GLOB WEAVER_PICA_SOURCES CONFIGURE_DEPENDS "${WEAVER_PICA_DIR}/src/*.c")
add_library(weaver-pica STATIC ${WEAVER_PICA_SOURCES})
target_include_directories(weaver-pica PUBLIC "${WEAVER_PICA_DIR}/include")

add_library(weaver STATIC
  src/queue.c
  src/cursor.c
  src/persist.c
  src/load_pica.c
)
target_include_directories(weaver PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(weaver PUBLIC weaver-pica)

if(WEAVER_BUILD_TESTS)
  enable_testing()

  # One executable per claim: the queue's mutation set, the cursor's four
  # modes, the image's contract, and the pica loaders.
  foreach(suite queue cursor persist load_pica)
    add_executable(weaver-test-${suite} tests/test_${suite}.c)
    target_link_libraries(weaver-test-${suite} PRIVATE weaver)
    add_test(NAME test_${suite} COMMAND weaver-test-${suite})
  endforeach()

  # "Integer-only, allocation-free, clock-free, no RNG" (README.md, kin-engines
  # AGENTS.md §2) is a LINK fact, so this gate inspects the archive the build
  # just produced: every undefined symbol must be defined by libweaver.a itself,
  # by pica (prefix pica_, which has its own library-purity gate), or be
  # sanitizer instrumentation; a named deny-list quotes the claim for heap /
  # RNG / clock / libm / stdio; and a source scan rejects float/double outside
  # comments. The contract's file list is closed, so the script is written to the
  # binary dir at configure time (build/ is never committed) rather than checked
  # in — the kestrel pattern.
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/check_purity.cmake" [===[
  # check_purity.cmake (generated at configure time by weaver/CMakeLists.txt).
  # Inputs: NM, ARCHIVE, SRCDIR, INCDIR. A gate that cannot run must fail: if nm
  # is missing or its output unparsable, the claim is unproven, not passed.
  set(failures 0)

  execute_process(
    COMMAND "${NM}" -P -u "${ARCHIVE}"
    OUTPUT_VARIABLE undef_out
    ERROR_VARIABLE undef_err
    RESULT_VARIABLE undef_rc)
  execute_process(
    COMMAND "${NM}" -P --defined-only "${ARCHIVE}"
    OUTPUT_VARIABLE def_out
    ERROR_VARIABLE def_err
    RESULT_VARIABLE def_rc)

  if(NOT undef_rc EQUAL 0 OR NOT def_rc EQUAL 0)
    message(SEND_ERROR
      "library-purity: cannot inspect ${ARCHIVE} with ${NM} "
      "(rc=${undef_rc}/${def_rc}: ${undef_err}${def_err}); the claim is unproven")
    return()
  endif()

  set(defined_syms "")
  string(REPLACE "\n" ";" def_lines "${def_out}")
  foreach(line IN LISTS def_lines)
    if(line MATCHES "^([^ \t]+)[ \t]+([A-Za-z])([ \t]|$)")
      if(NOT CMAKE_MATCH_2 STREQUAL "U")
        list(APPEND defined_syms "${CMAKE_MATCH_1}")
      endif()
    endif()
  endforeach()

  if(defined_syms STREQUAL "")
    message(SEND_ERROR
      "library-purity: no defined symbols parsed from ${ARCHIVE}; nm output "
      "format not understood, so the claim is unproven")
    return()
  endif()

  # Heap / RNG / clock / libm / stdio, by bare symbol name. The closure check
  # below would also catch these; naming them makes the failure say which claim
  # broke.
  set(banned
    malloc calloc realloc reallocarray free reallocf
    rand srand random srandom arc4random rand_r drand48 lrand48
    time clock gettimeofday clock_gettime times
    pow powf exp expf log logf log2 log10 sin sinf cos cosf tan tanf
    sqrt sqrtf cbrt hypot floor floorf ceil ceilf round roundf fmod fmodf
    printf fprintf sprintf snprintf vprintf puts putchar fwrite fopen
  )

  # C library string routines. Not a heap/RNG/clock call, but the same kind of
  # fact: a freestanding build has no libc to resolve it, and the usual cause is
  # an optimiser-synthesised struct copy at -O3 (exactly how this gate first
  # fired on src/persist.c). Kept separate so the message names the right fix.
  set(banned_mem memcpy memmove memset memcmp memchr strlen strcmp)

  set(undef_names "")
  string(REPLACE "\n" ";" undef_lines "${undef_out}")
  foreach(line IN LISTS undef_lines)
    if(line MATCHES "^([^ \t]+)[ \t]+U([ \t]|$)")
      list(APPEND undef_names "${CMAKE_MATCH_1}")
    endif()
  endforeach()

  foreach(sym IN LISTS undef_names)
    string(REGEX REPLACE "^_+" "" bare "${sym}")
    list(FIND banned "${bare}" banned_idx)
    if(NOT banned_idx EQUAL -1)
      message(SEND_ERROR
        "library-purity: README.md/AGENTS.md §2 forbid heap/RNG/clock/libm/"
        "stdio use in the library, but libweaver.a references '${bare}'")
      math(EXPR failures "${failures}+1")
      continue()
    endif()
    list(FIND banned_mem "${bare}" banned_mem_idx)
    if(NOT banned_mem_idx EQUAL -1)
      message(SEND_ERROR
        "library-purity: README.md says the engine takes no external dependency, "
        "but libweaver.a calls '${bare}' — a C library routine the freestanding "
        "build does not link (usually an optimiser-synthesised struct copy at "
        "-O3: write the copy field by field instead)")
      math(EXPR failures "${failures}+1")
      continue()
    endif()
    # Sanitizer / stack-protector instrumentation the build itself adds.
    if(bare MATCHES "^(asan|ubsan|sanitizer|stack_chk|cxa_|gcc_personality|dyld)")
      continue()
    endif()
    # pica's reader, linked as its own archive (weaver-pica) and gated by
    # pica/tests/check_purity.cmake. weaver calls pica_record_at and nothing
    # else; the prefix is the boundary, not a blanket exemption.
    if(bare MATCHES "^pica_")
      continue()
    endif()
    list(FIND defined_syms "${sym}" defined_idx)
    if(defined_idx EQUAL -1)
      message(SEND_ERROR
        "library-purity: README.md says the engine is freestanding and "
        "allocation-free, but '${sym}' is undefined and not defined by "
        "libweaver.a (a new external dependency)")
      math(EXPR failures "${failures}+1")
    endif()
  endforeach()

  # Source scan: the compiler flag sees an implicit float conversion, it cannot
  # see `float x = 1.0f`. Comments are stripped first.
  file(GLOB_RECURSE purity_sources "${SRCDIR}/*.c" "${INCDIR}/*/*.h")
  if(purity_sources STREQUAL "")
    message(SEND_ERROR "library-purity: no sources under ${SRCDIR}")
    return()
  endif()
  foreach(src IN LISTS purity_sources)
    file(STRINGS "${src}" src_lines)
    set(lineno 0)
    foreach(line IN LISTS src_lines)
      math(EXPR lineno "${lineno}+1")
      string(REGEX REPLACE "/\\*.*\\*/" "" line "${line}")
      string(REGEX REPLACE "//.*$" "" line "${line}")
      if(line MATCHES "^[ \t]*\\*")
        continue()
      endif()
      if(line MATCHES "(^|[^A-Za-z0-9_])(float|double)([^A-Za-z0-9_]|$)")
        message(SEND_ERROR
          "library-purity: README.md says the engine is integer-only, but "
          "${src}:${lineno} uses a floating-point type: ${line}")
        math(EXPR failures "${failures}+1")
      endif()
    endforeach()
  endforeach()

  if(failures GREATER 0)
    message(SEND_ERROR "library-purity: ${failures} purity violation(s)")
    return()
  endif()
  message(STATUS "library-purity: freestanding — no heap/RNG/clock/libm/stdio "
                 "symbol, no external dependency beyond pica's reader, no "
                 "float in src/ or include/")
  ]===])
  add_test(NAME library-purity
    COMMAND ${CMAKE_COMMAND}
      -DNM=${CMAKE_NM}
      -DARCHIVE=$<TARGET_FILE:weaver>
      -DSRCDIR=${CMAKE_CURRENT_SOURCE_DIR}/src
      -DINCDIR=${CMAKE_CURRENT_SOURCE_DIR}/include
      -P ${CMAKE_CURRENT_BINARY_DIR}/check_purity.cmake)
endif()
