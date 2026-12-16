/**
 * @file dsp_backend.c
 * @brief Noctilio SSE4.1 SIMD backend (x86_64 host).
 *
 * Thin file: selects the SSE shim, then the shared kernels in
 * ../dsp_kernels.c (see that file for the interleaved-layout geometry the
 * vector loop depends on). Processes 4 frames per iteration.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifdef NOCTILIO_SIMD_sse

#include "../shim_sse.h"
#include "../dsp_kernels.c"

#endif /* NOCTILIO_SIMD_sse */
