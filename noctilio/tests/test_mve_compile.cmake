# MVE compile gate (Phase 0 Armor, G2).
#
# MVE code can never RUN on the host (no QEMU on this machine), but it must
# always COMPILE under the real ARM toolchain: -mthumb -mcpu=cortex-m55
# -mfloat-abi=hard alone enables the architectural MVE extension
# (verified: emits `vmul.f32 q0`). This script is driven by
# `add_test(... COMMAND ${CMAKE_COMMAND} -P test_mve_compile.cmake)` so the
# check runs at test time:
#   - arm-none-eabi-gcc absent  -> print MVE_GATE_SKIPPED, exit 0 (CTEST
#     marks the test Skipped via SKIP_REGULAR_EXPRESSION, suite stays green
#     on machines without the toolchain).
#   - compiler present         -> compile a probe TU that includes
#     <arm_mve.h> and calls an MVE intrinsic, AND compile the real
#     src/platform/mve/dsp_backend.c. Any non-zero exit is FATAL and fails
#     the test, so breaking the MVE backend's compilability breaks the gate.
#
# Required -D args: SOURCE_DIR (noctilio root), BINARY_DIR (scratch dir).
# Optional -D arg:  ARM_CC (full path to arm-none-eabi-gcc; empty = search
#                   PATH and $ARM_GCC_PATH, then skip if still not found).

if(NOT DEFINED SOURCE_DIR OR NOT DEFINED BINARY_DIR)
  message(FATAL_ERROR "MVE gate: SOURCE_DIR and BINARY_DIR must be defined")
endif()

if(NOT ARM_CC OR ARM_CC STREQUAL "" OR ARM_CC STREQUAL "ARM_CC-NOTFOUND")
  if(DEFINED ENV{ARM_GCC_PATH} AND NOT "$ENV{ARM_GCC_PATH}" STREQUAL "")
    set(_prefixed "$ENV{ARM_GCC_PATH}arm-none-eabi-gcc")
    if(EXISTS "${_prefixed}")
      set(ARM_CC "${_prefixed}")
    endif()
  endif()
endif()

if(NOT ARM_CC OR ARM_CC STREQUAL "" OR ARM_CC STREQUAL "ARM_CC-NOTFOUND")
  find_program(ARM_CC arm-none-eabi-gcc)
endif()

if(NOT ARM_CC OR ARM_CC STREQUAL "ARM_CC-NOTFOUND")
  message("MVE_GATE_SKIPPED: arm-none-eabi-gcc not found; MVE compile gate skipped")
  return()
endif()

set(MVE_FLAGS -mthumb -mcpu=cortex-m55 -mfloat-abi=hard -std=c11 -O2 -c)
file(MAKE_DIRECTORY "${BINARY_DIR}")

# (a) Minimal probe: proves the flags actually arm MVE (header + intrinsic).
file(WRITE "${BINARY_DIR}/mve_probe.c"
  "#include <arm_mve.h>\n"
  "float32x4_t mve_gate_probe(float32x4_t a, float32x4_t b) {\n"
  "  return vmulq_f32(a, b);\n"
  "}\n")
execute_process(
  COMMAND "${ARM_CC}" ${MVE_FLAGS}
          "${BINARY_DIR}/mve_probe.c" -o "${BINARY_DIR}/mve_probe.o"
  RESULT_VARIABLE _probe_rc
  OUTPUT_VARIABLE _probe_out
  ERROR_VARIABLE _probe_err)
if(NOT _probe_rc EQUAL 0)
  message(FATAL_ERROR
    "MVE gate FAILED: probe TU did not compile under ${ARM_CC}:\n${_probe_err}")
endif()

# (b) The real backend: proves src/platform/mve/dsp_backend.c still builds.
execute_process(
  COMMAND "${ARM_CC}" ${MVE_FLAGS}
          -I "${SOURCE_DIR}/include" -I "${SOURCE_DIR}/src"
          "${SOURCE_DIR}/src/platform/mve/dsp_backend.c"
          -o "${BINARY_DIR}/dsp_backend_mve.o"
  RESULT_VARIABLE _be_rc
  OUTPUT_VARIABLE _be_out
  ERROR_VARIABLE _be_err)
if(NOT _be_rc EQUAL 0)
  message(FATAL_ERROR
    "MVE gate FAILED: src/platform/mve/dsp_backend.c did not compile:\n${_be_err}")
endif()

# (c) The variable-Q core is part of the same firmware library and must
# build under the same Cortex-M55 flags. Compiling all three TUs (not one
# merged probe) also catches a private header that only happens to work on
# the host include path.
set(_vq_sources vq_plan.c vq_core.c vq_meter.c)
foreach(_vq_src IN LISTS _vq_sources)
  execute_process(
    COMMAND "${ARM_CC}" ${MVE_FLAGS}
            -I "${SOURCE_DIR}/include" -I "${SOURCE_DIR}/src"
            "${SOURCE_DIR}/src/vq/${_vq_src}"
            -o "${BINARY_DIR}/${_vq_src}.o"
    RESULT_VARIABLE _vq_rc
    OUTPUT_VARIABLE _vq_out
    ERROR_VARIABLE _vq_err)
  if(NOT _vq_rc EQUAL 0)
    message(FATAL_ERROR
      "MVE gate FAILED: src/vq/${_vq_src} did not compile:\n${_vq_err}")
  endif()
endforeach()

message("MVE gate passed: probe + dsp_backend.c + 3 variable-Q TUs compile under ${ARM_CC}")
