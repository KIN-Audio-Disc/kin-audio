/**
 * @file noc_alloc_hook.c
 * @brief Counting allocator implementation — see noc_alloc_hook.h.
 *
 * Compiled only into test_no_alloc (the one binary that owns these symbols),
 * so no other test binary's allocator is affected.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noc_alloc_hook.h"

#include <stdlib.h>
#include <string.h>

/* The library is linked STATICALLY, so its malloc/calloc/realloc/free calls
 * resolve to the definitions below at LINK time — that works in ASan builds
 * too, and it is the only mechanism that works here: ASan on Darwin does not
 * install __sanitizer_install_malloc_and_free_hooks (it returns 0), and an
 * interposed malloc would be shadowed by the sanitizer anyway. The test
 * therefore PROVES the hook is live (init must show a non-zero count) before
 * it asserts a zero count across a render. */
#if defined(__APPLE__)
#define NOC_ALLOC_HOOK_ZONE 1
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#define NOC_ALLOC_HOOK_LIBC 1
#endif

/* ── Counters ─────────────────────────────────────────────────────────── */

static int g_enabled = 0;
static size_t g_allocs = 0;
static size_t g_frees = 0;
static size_t g_bytes_live = 0;

static void count_alloc(size_t n) {
  if (g_enabled) {
    g_allocs++;
    g_bytes_live += n;
  }
}

static void count_free(void) {
  if (g_enabled)
    g_frees++;
}

void noc_alloc_hook_enable(int on) { g_enabled = on; }
int noc_alloc_hook_enabled(void) { return g_enabled; }

void noc_alloc_hook_reset(void) {
  g_allocs = 0;
  g_frees = 0;
  g_bytes_live = 0;
}

size_t noc_alloc_hook_allocs(void) { return g_allocs; }
size_t noc_alloc_hook_frees(void) { return g_frees; }
size_t noc_alloc_hook_live(void) {
  return g_allocs > g_frees ? g_allocs - g_frees : 0;
}
size_t noc_alloc_hook_bytes_live(void) { return g_bytes_live; }

/* ── Mechanism A: the sanitizer's own hooks ───────────────────────────── */

/* ── Mechanism A: strong symbol override (Apple: malloc zones) ────────── */

#if defined(NOC_ALLOC_HOOK_ZONE)

int noc_alloc_hook_available(void) { return 1; }

const char *noc_alloc_hook_mechanism(void) {
  return "strong malloc/calloc/realloc/free override forwarding to "
         "malloc_zone_* on the default zone";
}

void noc_alloc_hook_install(void) {}

void *malloc(size_t n) {
  count_alloc(n);
  return malloc_zone_malloc(malloc_default_zone(), n);
}
void *calloc(size_t nmemb, size_t size) {
  count_alloc(nmemb * size);
  return malloc_zone_calloc(malloc_default_zone(), nmemb, size);
}
void *realloc(void *p, size_t n) {
  count_alloc(n);
  return malloc_zone_realloc(malloc_default_zone(), p, n);
}
void free(void *p) {
  count_free();
  malloc_zone_free(malloc_default_zone(), p);
}

/* ── Mechanism B': strong symbol override (glibc: __libc_*) ───────────── */

#elif defined(NOC_ALLOC_HOOK_LIBC)

extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);
extern void __libc_free(void *);

int noc_alloc_hook_available(void) { return 1; }

const char *noc_alloc_hook_mechanism(void) {
  return "strong malloc/calloc/realloc/free override forwarding to "
         "__libc_malloc/__libc_calloc/__libc_realloc/__libc_free";
}

void noc_alloc_hook_install(void) {}

void *malloc(size_t n) {
  count_alloc(n);
  return __libc_malloc(n);
}
void *calloc(size_t nmemb, size_t size) {
  count_alloc(nmemb * size);
  return __libc_calloc(nmemb, size);
}
void *realloc(void *p, size_t n) {
  count_alloc(n);
  return __libc_realloc(p, n);
}
void free(void *p) {
  count_free();
  __libc_free(p);
}

/* ── No mechanism: the test must skip, never pass vacuously ───────────── */

#else

int noc_alloc_hook_available(void) { return 0; }

const char *noc_alloc_hook_mechanism(void) {
  return "NONE — no allocator hook for this platform/libc";
}

void noc_alloc_hook_install(void) {}

#endif
