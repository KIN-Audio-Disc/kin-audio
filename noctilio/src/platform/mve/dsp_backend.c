/**
 * @file dsp_backend.c
 * @brief Noctilio Helium/MVE SIMD backend (ARM Cortex-M55).
 *
 * Thin file: selects the MVE shim, then the shared kernels in
 * ../dsp_kernels.c (see that file for the interleaved-layout geometry the
 * vector loop depends on). Processes 4 frames per iteration. Designed for
 * the Apollo510L Cortex-M55 with Helium FPU.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifdef NOCTILIO_SIMD_mve

#include "../shim_mve.h"
#include "../dsp_kernels.c"

#endif /* NOCTILIO_SIMD_mve */
