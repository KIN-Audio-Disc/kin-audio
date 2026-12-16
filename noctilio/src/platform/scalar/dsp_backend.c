/**
 * @file dsp_backend.c
 * @brief Noctilio scalar (portable reference) SIMD backend.
 *
 * Pure C, no intrinsics. Runs on any platform. This is the reference
 * implementation — correct, readable, not optimised.
 *
 * The seven algorithms live once in ../dsp_kernels.c, expressed against the
 * shim vocabulary; this translation unit selects the scalar shim. It must
 * keep providing the seven exported symbols: tests/CMakeLists.txt compiles
 * this exact file separately as noc_ref_scalar to check parity of the
 * vector backends against it.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "../shim_scalar.h"
#include "../dsp_kernels.c"
