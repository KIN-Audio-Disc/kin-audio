/**
 * @file noc_alloc_hook.h
 * @brief Counting allocator for the "no heap on the render path" gate.
 *
 * src/noctilio_internal.h claims "No heap here and none on the render path".
 * Until now that claim was verified by grepping. This turns it into a gate:
 * noc_alloc_hook.c counts every malloc/calloc/realloc/free the process makes
 * and test_no_alloc.c asserts the count is zero across a render.
 *
 * Two mechanisms, chosen at compile time (noc_alloc_hook.c reports which one
 * is live, and the test prints it):
 *   - ASan builds: __sanitizer_install_malloc_and_free_hooks() — the
 *     sanitizer already intercepts the allocator, so interposing malloc
 *     ourselves would be shadowed by it (a silent false green).
 *   - non-ASan builds: strong malloc/calloc/realloc/free definitions in the
 *     test binary, forwarding to the real allocator (malloc zones on Apple,
 *     __libc_* on glibc). The library is linked STATICALLY, so its calls
 *     resolve to these definitions at link time.
 *
 * The counter is a plain global: the test is single-threaded by design.
 */

#ifndef NOCTILIO_TEST_NOC_ALLOC_HOOK_H
#define NOCTILIO_TEST_NOC_ALLOC_HOOK_H

#include <stddef.h>

/* Which mechanism is compiled in, for the transcript. */
const char *noc_alloc_hook_mechanism(void);

/* 1 = the mechanism is available on this platform/libc; 0 = the test must
 * SKIP loudly rather than pass vacuously. */
int noc_alloc_hook_available(void);

/* Install the hook (idempotent). */
void noc_alloc_hook_install(void);

/* Counting gate: allocations are only counted while enabled, so the test
 * can ignore the harness's own noise. */
void noc_alloc_hook_enable(int on);
int noc_alloc_hook_enabled(void);

/* Reset the counters (and the live-block/byte accounting). */
void noc_alloc_hook_reset(void);

/* Counts accumulated while enabled. */
size_t noc_alloc_hook_allocs(void); /* malloc + calloc + realloc calls */
size_t noc_alloc_hook_frees(void);
size_t noc_alloc_hook_live(void);       /* allocs - frees */
size_t noc_alloc_hook_bytes_live(void); /* net bytes still held */

#endif /* NOCTILIO_TEST_NOC_ALLOC_HOOK_H */
