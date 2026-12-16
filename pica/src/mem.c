/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * mem.c — the three memory primitives a freestanding archive may be asked for.
 *
 * WHY THIS FILE EXISTS. `tests/check_purity.cmake` asserts that libpica.a has
 * no undefined symbol that the library does not itself define, because README.md
 * says pica is freestanding and allocation-free: shipping into the wasm module
 * and the device image means the archive may not lean on a host C library.
 *
 * It passed on macOS and failed on Linux, which is the interesting part. No
 * source file in pica calls memcpy — a grep finds nothing — but a compiler is
 * ENTITLED to synthesise a call to memcpy/memset/memmove for a struct copy, a
 * large local initialiser, or a by-value return, and clang on x86-64 does so
 * where clang on aarch64 inlines the same construct. So the dependency was
 * created by the compiler, not by the source, and it appeared on exactly one
 * platform: the one CI runs.
 *
 * THE FIX IS NOT TO CHASE THE CALL SITE. Every C compiler in a freestanding
 * environment assumes these three names are available (they are the standard's
 * freestanding exceptions, §7.24.1), so a freestanding library that wants a
 * closed symbol set must provide them. Defining them here makes libpica.a
 * self-contained on every target rather than accidentally complete on one.
 *
 * WHAT THEY ARE NOT. Not optimised, not vectorised, and not selected by the
 * build — the compiler emits the calls it emits and these are what answers them.
 * The compilers that matter lower their synthesised calls to byte loops or
 * vector code of their own at -O2, so this code is normally the cold path; where
 * it is not, correctness is still the contract and size is not. They must stay
 * correct for `n == 0` with null pointers, because the standard says so and
 * because a synthesised call may legally be emitted for an empty copy.
 *
 * Signedness: the byte type is unsigned char. memcpy/memmove/memset copy bytes,
 * and using a signed type here would be a quiet aliasing hazard for any caller
 * that reads the result through an unsigned view.
 */

typedef __SIZE_TYPE__ pica_size_t;

void *memcpy(void *restrict dst, const void *restrict src, pica_size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  for (pica_size_t i = 0; i < n; i++) d[i] = s[i];
  return dst;
}

void *memmove(void *dst, const void *src, pica_size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  /* Overlap is legal for memmove and illegal for memcpy, so this one has to
   * choose a direction. Copying forward is right unless dst begins inside the
   * source range; copying backward is right when it does. */
  if (d == s || n == 0) return dst;
  if (d < s) {
    for (pica_size_t i = 0; i < n; i++) d[i] = s[i];
  } else {
    for (pica_size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
  }
  return dst;
}

void *memset(void *dst, int value, pica_size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char b = (unsigned char)value;
  for (pica_size_t i = 0; i < n; i++) d[i] = b;
  return dst;
}
