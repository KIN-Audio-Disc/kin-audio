# Noctilio — QEMU runtime parity gate for the MVE backend (worklist P1.7).
#
# The MVE backend had a compile gate and nothing else: it had never executed.
# This script builds tests/mve_qemu_main.c as a freestanding Cortex-M55
# image (no newlib: its own vector table, reset handler, memcpy/memset and
# semihosting output) against the real src/platform/mve/dsp_backend.c AND
# symbol-renamed copies of the scalar reference, then runs it under
# qemu-system-arm -M mps3-an547 and greps the transcript for the verdict.
#
# Skips cleanly — never fakes — when arm-none-eabi-gcc or qemu-system-arm is
# absent (MVE_QEMU_SKIPPED, matched by SKIP_REGULAR_EXPRESSION in
# tests/CMakeLists.txt).
#
# Why grep the transcript and not the exit code: measured on qemu 10.2, the
# semihosting SYS_EXIT status is NOT propagated (a run that asked for 0, 1
# and 42 all returned 1). A missing/empty transcript is therefore a FAILURE,
# not a pass — a QEMU that dies silently must not look green.
#
# Inputs (from tests/CMakeLists.txt):
#   ARM_CC      arm-none-eabi-gcc (empty = search, then skip)
#   QEMU        qemu-system-arm (empty = search PATH and $QEMU_SYSTEM_ARM)
#   SOURCE_DIR  noctilio root
#   WORK_DIR    scratch directory for objects and the ELF
#   TIMEOUT_S   wall-clock cap for the QEMU run (default 60)

if(NOT DEFINED SOURCE_DIR OR NOT DEFINED WORK_DIR)
    message(FATAL_ERROR "MVE QEMU gate: SOURCE_DIR and WORK_DIR must be defined")
endif()
if(NOT DEFINED TIMEOUT_S)
    set(TIMEOUT_S 60)
endif()

if(NOT ARM_CC OR ARM_CC STREQUAL "" OR ARM_CC STREQUAL "ARM_CC-NOTFOUND")
    find_program(ARM_CC arm-none-eabi-gcc)
endif()
if(NOT QEMU OR QEMU STREQUAL "" OR QEMU STREQUAL "QEMU-NOTFOUND")
    if(DEFINED ENV{QEMU_SYSTEM_ARM} AND NOT "$ENV{QEMU_SYSTEM_ARM}" STREQUAL "")
        set(QEMU "$ENV{QEMU_SYSTEM_ARM}")
    endif()
endif()
if(NOT QEMU OR QEMU STREQUAL "" OR QEMU STREQUAL "QEMU-NOTFOUND")
    find_program(QEMU qemu-system-arm)
endif()

if(NOT ARM_CC OR NOT EXISTS "${ARM_CC}")
    message(STATUS "MVE_QEMU_SKIPPED: arm-none-eabi-gcc not found; the MVE "
                   "runtime gate is unmeasurable here")
    return()
endif()
if(NOT QEMU OR NOT EXISTS "${QEMU}")
    message(STATUS "MVE_QEMU_SKIPPED: qemu-system-arm not found; the MVE "
                   "runtime gate is unmeasurable here (compile gate still runs)")
    return()
endif()

set(_tests "${SOURCE_DIR}/tests")
set(_src "${SOURCE_DIR}/src")

file(MAKE_DIRECTORY "${WORK_DIR}")

set(_cflags -mthumb -mcpu=cortex-m55 -mfloat-abi=hard -std=c11 -O1
            -ffreestanding -fno-common
            "-I${SOURCE_DIR}/include" "-I${_src}")

# ── Objects ───────────────────────────────────────────────────────────────
# 1. The MVE backend, the source the device ships.
execute_process(
    COMMAND "${ARM_CC}" ${_cflags} -DNOCTILIO_SIMD_mve=1
            -c "${_src}/platform/mve/dsp_backend.c"
            -o "${WORK_DIR}/mve_backend.o"
    RESULT_VARIABLE _rc ERROR_VARIABLE _err)
if(_rc)
    message(FATAL_ERROR "MVE QEMU gate: MVE backend did not compile\n${_err}")
endif()

# 2. The scalar reference, compiled from the SAME source the scalar backend
#    ships with all seven entry points renamed, so both can coexist.
set(_ref_defs
    -DNOCTILIO_SIMD_scalar=1
    -Dnoctilio__gain_stereo_f32_simd=ref_noctilio__gain_stereo_f32_simd
    -Dnoctilio__gain_ramp_stereo_f32_simd=ref_noctilio__gain_ramp_stereo_f32_simd
    -Dnoctilio__pan_stereo_f32_simd=ref_noctilio__pan_stereo_f32_simd
    -Dnoctilio__balance_stereo_f32_simd=ref_noctilio__balance_stereo_f32_simd
    -Dnoctilio__mix_stereo_f32_simd=ref_noctilio__mix_stereo_f32_simd
    -Dnoctilio__s16_to_f32_simd=ref_noctilio__s16_to_f32_simd
    -Dnoctilio__f32_to_s16_simd=ref_noctilio__f32_to_s16_simd)
execute_process(
    COMMAND "${ARM_CC}" ${_cflags} ${_ref_defs}
            -c "${_src}/platform/scalar/dsp_backend.c"
            -o "${WORK_DIR}/scalar_ref.o"
    RESULT_VARIABLE _rc ERROR_VARIABLE _err)
if(_rc)
    message(FATAL_ERROR "MVE QEMU gate: scalar reference did not compile\n${_err}")
endif()

# 3. The public dispatch layer (thin passthroughs; the test calls the public
#    API exactly as the host parity test does).
execute_process(
    COMMAND "${ARM_CC}" ${_cflags} -c "${_src}/dsp/gain.c"
            -o "${WORK_DIR}/gain.o"
    RESULT_VARIABLE _rc ERROR_VARIABLE _err)
if(_rc)
    message(FATAL_ERROR "MVE QEMU gate: src/dsp/gain.c did not compile\n${_err}")
endif()

# 4. The freestanding runner.
execute_process(
    COMMAND "${ARM_CC}" ${_cflags} -c "${_tests}/mve_qemu_main.c"
            -o "${WORK_DIR}/mve_qemu_main.o"
    RESULT_VARIABLE _rc ERROR_VARIABLE _err)
if(_rc)
    message(FATAL_ERROR "MVE QEMU gate: mve_qemu_main.c did not compile\n${_err}")
endif()

execute_process(
    COMMAND "${ARM_CC}" -mthumb -mcpu=cortex-m55 -mfloat-abi=hard
            -nostdlib -nostartfiles
            -T "${_tests}/mve_qemu.ld"
            -o "${WORK_DIR}/mve_qemu.elf"
            "${WORK_DIR}/mve_qemu_main.o" "${WORK_DIR}/gain.o"
            "${WORK_DIR}/mve_backend.o" "${WORK_DIR}/scalar_ref.o"
    RESULT_VARIABLE _rc ERROR_VARIABLE _err)
if(_rc)
    message(FATAL_ERROR "MVE QEMU gate: link failed\n${_err}")
endif()

# ── Run under QEMU ────────────────────────────────────────────────────────
execute_process(
    COMMAND "${QEMU}" -M mps3-an547 -cpu cortex-m55 -nographic
            -semihosting-config enable=on,target=native
            -kernel "${WORK_DIR}/mve_qemu.elf"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err
    TIMEOUT ${TIMEOUT_S})

# QEMU's semihosting console writes to STDERR (target=native), so the verdict
# and the transcript are read from both streams — an empty stdout is normal
# and must not be mistaken for "no verdict".
string(REPLACE "\r" "" _out "${_out}")
string(REPLACE "\r" "" _err "${_err}")
set(_all "${_out}\n${_err}")
message(STATUS "")
message(STATUS "== MVE runtime parity (qemu-system-arm -M mps3-an547) ==")
message(STATUS "  qemu   : ${QEMU}")
message(STATUS "  runner : ${WORK_DIR}/mve_qemu.elf")
string(REPLACE "\n" ";" _lines "${_all}")
foreach(_line ${_lines})
    if(NOT _line STREQUAL "")
        message(STATUS "  ${_line}")
    endif()
endforeach()

if(_all MATCHES "MVE_QEMU_PASS")
    message(STATUS "MVE_QEMU_OK: the MVE backend executed and matched the "
                   "scalar reference under the stated per-kernel policy")
    return()
endif()

# No verdict: the image never got that far (timeout, fault, bad load). Fail.
message(FATAL_ERROR
    "MVE QEMU gate FAILED: no MVE_QEMU_PASS in the transcript (qemu rc=${_rc}, "
    "timeout ${TIMEOUT_S}s).\n--- qemu stdout ---\n${_out}\n--- qemu stderr ---\n${_err}")
