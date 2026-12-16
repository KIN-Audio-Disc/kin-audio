# check_purity.cmake — gate `library-purity`.
#
# Proves the two sentences pica/README.md opens with:
#
#   README.md: "Freestanding, integer-only, allocation-free: no float, no heap,
#   no RNG, no clock."   AGENTS.md §2: "integer math, no heap, no RNG in core
#   paths (fixed 60 Hz tick, byte-identical frames)."
#
# Nothing in the suite gated that. `-ffreestanding -fno-builtin
# -Werror=float-conversion` (CMakeLists.txt) makes an implicit float conversion
# a build error, but it cannot see `float x = 1.0f`, and it says nothing at all
# about an allocation, an RNG or a clock read — those are *link* facts, not
# compile facts, and the library archive declares no external dependency today.
# So this gate is a link inspection, run by CTest against the archive the build
# just produced:
#
#   1. Symbol closure. Every undefined symbol in libpica.a must be defined
#      by libpica.a itself (the engine's own cross-TU calls plus the
#      mem*/ shims support.c supplies). Anything else is a new external
#      dependency — malloc, rand, clock_gettime, pow, printf, whatever.
#      Sanitizer / stack-protector instrumentation (`-fsanitize=address,undefined`
#      in the host-debug preset) is the one allowed class, and it is allowed by
#      prefix so an unrelated symbol can never ride along.
#   2. A named deny-list, so the failure message quotes the claim instead of
#      only a mangled symbol (heap, RNG, clock, libm, stdio).
#   3. Source scan: no `float` / `double` keyword in src/*.c or include/*.h
#      outside comments, which is the part the compiler flag cannot see.
#
# Inputs (set by pica/CMakeLists.txt):
#   NM      — the nm CMake uses for this toolchain (${CMAKE_NM})
#   ARCHIVE — $<TARGET_FILE:pica>
#   SRC_DIR, INC_DIR — the engine sources and headers
#
# A gate that cannot run must fail: if nm is missing or unparsable the claim is
# unproven, and silently passing would be the "claim without evidence" this
# suite exists to stop.

set(failures 0)

# ---- 1/2. link-level purity ------------------------------------------------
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

# Heap / RNG / clock / libm / stdio, by bare symbol name (leading underscores
# stripped). The closure check below would also catch these; naming them makes
# the failure say which claim broke.
set(banned
  malloc calloc realloc reallocarray free reallocf
  rand srand random srandom arc4random rand_r drand48
  time clock gettimeofday clock_gettime times
  pow powf exp expf log logf log2 log10 sin sinf cos cosf tan tanf
  sqrt sqrtf cbrt hypot floor floorf ceil ceilf round roundf fmod fmodf
  printf fprintf sprintf snprintf vprintf puts putchar fwrite fopen
)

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
      "library-purity: README.md/AGENTS.md §2 forbid heap/RNG/clock/libm/stdio "
      "use in the library, but libpica.a references '${bare}'")
    math(EXPR failures "${failures}+1")
    continue()
  endif()
  # Instrumentation the build itself adds is the one allowed external class.
  if(bare MATCHES "^(asan|ubsan|sanitizer|stack_chk|cxa_|gcc_personality|dyld)")
    continue()
  endif()
  list(FIND defined_syms "${sym}" defined_idx)
  if(defined_idx EQUAL -1)
    message(SEND_ERROR
      "library-purity: README.md says the engine is freestanding and "
      "allocation-free, but '${sym}' is undefined and not defined by "
      "libpica.a (a new external dependency)")
    math(EXPR failures "${failures}+1")
  endif()
endforeach()

# ---- 3. source-level: no float/double outside comments ---------------------
file(GLOB purity_sources "${SRC_DIR}/*.c" "${INC_DIR}/*.h"
     "${INC_DIR}/*/*.h")
if(purity_sources STREQUAL "")
  message(SEND_ERROR "library-purity: no sources found under ${SRC_DIR}")
  return()
endif()
foreach(src IN LISTS purity_sources)
  file(STRINGS "${src}" src_lines)
  set(lineno 0)
  foreach(line IN LISTS src_lines)
    math(EXPR lineno "${lineno}+1")
    # Drop a single-line block comment and any trailing // comment, then skip
    # the line if it is a block-comment continuation (" * ...").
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
               "symbol, no external dependency, no float in src/ or include/")
