/**
 * @file dsp_backend.c
 * @brief Noctilio NEON SIMD backend (ARM64 host / Cortex-M with FPU).
 *
 * Thin file: selects the NEON shim, then the shared kernels in
 * ../dsp_kernels.c (see that file for the interleaved-layout geometry the
 * vector loop depends on). Processes 4 frames per iteration.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifdef NOCTILIO_SIMD_neon

#include "../shim_neon.h"
#include "../dsp_kernels.c"

#endif /* NOCTILIO_SIMD_neon */
