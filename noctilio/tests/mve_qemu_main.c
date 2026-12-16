/**
 * @file mve_qemu_main.c
 * @brief Bare-metal MVE parity runner for QEMU (worklist P1.7).
 *
 * The MVE backend had a COMPILE gate and no runtime coverage: it had never
 * executed a single instruction. This is a freestanding Cortex-M55 program
 * (no newlib: its own vector table, reset handler, memcpy/memset and
 * semihosting output) that runs the SAME parity vectors as
 * test_simd_parity.c — MVE backend vs symbol-renamed copies of the scalar
 * reference — and reports through ARM semihosting.
 *
 * The verdict is printed, not returned: QEMU's exit status for SYS_EXIT is
 * not reliably propagated (measured on qemu 10.2: always 1), so
 * test_mve_qemu.cmake greps the transcript for MVE_QEMU_PASS /
 * MVE_QEMU_FAIL. Exactly one of them is printed.
 *
 * Tolerance policy: identical to the host test's per-kernel policy —
 *   EXACT       gain, gain_ramp, pan, balance, s16_to_f32, f32_to_s16
 *   bounded     mix (MVE vfmaq_f32 fuses one multiply-add, 1e-6)
 *
 * The two S16<->F32 conversions are asserted EXACT (bit-equal to the scalar
 * reference), not reported: they were a shipped, device-blocking defect —
 * MVE's VMOVLB/VMOVLT and VQMOVNB/VQMOVNT take the bottom/top half of each
 * ELEMENT PAIR, not the bottom/top half of the VECTOR as NEON's VMOVL does,
 * so the old shim DEINTERLEAVED the stereo layout (a fixed 8-lane input
 * 100 200 300 400 500 600 700 800 came out as 100 300 500 700 | 200 400 600
 * 800, i.e. all lefts then all rights). src/platform/shim_mve.h now moves
 * 16<->32-bit lanes with the MVE strided halfword access (VLDRH.S32 /
 * VSTRH.S32) instead, which is element-order preserving by construction.
 *
 * layout_check() below pins that on a hand-written INTERLEAVED stereo vector
 * whose left and right values are all different, in BOTH directions, so a
 * deinterleave can never look like a pass again — random vectors did not
 * make it obvious that the channels had been split.
 *
 * The measured worst deviation per kernel is printed as an integer scaled by
 * 1e9 (no float formatting in a freestanding program), so a regression is a
 * number that grew rather than just a pass/fail.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include "noctilio/noctilio.h"

#include <stdint.h>

/* ── Freestanding runtime ─────────────────────────────────────────────── */

typedef __SIZE_TYPE__ noc_size_t;

void *memcpy(void *dst, const void *src, noc_size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  while (n--)
    *d++ = *s++;
  return dst;
}
void *memset(void *dst, int c, noc_size_t n) {
  unsigned char *d = (unsigned char *)dst;
  while (n--)
    *d++ = (unsigned char)c;
  return dst;
}
void *memmove(void *dst, const void *src, noc_size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  if (d < s) {
    while (n--)
      *d++ = *s++;
  } else {
    d += n;
    s += n;
    while (n--)
      *--d = *--s;
  }
  return dst;
}
/* The EABI runtime entry points GCC emits for bulk copies/clears. */
void *__aeabi_memcpy(void *d, const void *s, noc_size_t n) { return memcpy(d, s, n); }
void *__aeabi_memcpy4(void *d, const void *s, noc_size_t n) { return memcpy(d, s, n); }
void *__aeabi_memcpy8(void *d, const void *s, noc_size_t n) { return memcpy(d, s, n); }
void *__aeabi_memmove(void *d, const void *s, noc_size_t n) { return memmove(d, s, n); }
void *__aeabi_memset(void *d, noc_size_t n, int c) { return memset(d, c, n); }
void *__aeabi_memclr(void *d, noc_size_t n) { return memset(d, 0, n); }
void *__aeabi_memclr4(void *d, noc_size_t n) { return memset(d, 0, n); }
void *__aeabi_memclr8(void *d, noc_size_t n) { return memset(d, 0, n); }

/* sinf/cosf: the pan law computes its channel gains with them, and this
 * image links no libm. BOTH paths under comparison call these same two
 * functions (exactly as the host test lets both call the host libm), so the
 * parity comparison is unaffected by their accuracy — but they are a plain
 * double-precision Taylor series anyway, accurate to ~1e-16 on the
 * [-pi/4, pi/4] range the pan law uses. */
static double noc_sin_d(double x) {
  const double pi = 3.14159265358979323846;
  const double twopi = 6.28318530717958647692;
  double x2, t, s;
  while (x > pi)
    x -= twopi;
  while (x < -pi)
    x += twopi;
  x2 = x * x;
  t = x;
  s = x;
  t *= -x2 / (2.0 * 3.0);
  s += t;
  t *= -x2 / (4.0 * 5.0);
  s += t;
  t *= -x2 / (6.0 * 7.0);
  s += t;
  t *= -x2 / (8.0 * 9.0);
  s += t;
  t *= -x2 / (10.0 * 11.0);
  s += t;
  t *= -x2 / (12.0 * 13.0);
  s += t;
  return s;
}
float sinf(float x) { return (float)noc_sin_d((double)x); }
float cosf(float x) { return (float)noc_sin_d((double)x + 1.57079632679489661923); }

/* ── Semihosting ──────────────────────────────────────────────────────── */

static int sh_call(int op, void *arg) {
  register int r0 __asm__("r0") = op;
  register void *r1 __asm__("r1") = arg;
  __asm__ volatile("bkpt 0xAB" : "+r"(r0) : "r"(r1) : "memory");
  return r0;
}

static void sh_puts(const char *s) { sh_call(0x04 /* SYS_WRITE0 */, (void *)s); }

static void sh_putu(unsigned v) {
  char buf[12];
  int i = 0;
  if (v == 0) {
    sh_puts("0");
    return;
  }
  while (v && i < 11) {
    buf[i++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  while (i-- > 0) {
    char c[2];
    c[0] = buf[i];
    c[1] = 0;
    sh_puts(c);
  }
}

static void sh_putkv(const char *k, unsigned v) {
  sh_puts(k);
  sh_puts("=");
  sh_putu(v);
  sh_puts(" ");
}

/* Signed variant, for the layout transcript (samples are negative half the
 * time). */
static void sh_puti(int v) {
  if (v < 0) {
    sh_puts("-");
    sh_putu((unsigned)(-v));
  } else {
    sh_putu((unsigned)v);
  }
}

static int str_eq(const char *a, const char *b) {
  while (*a && *a == *b) {
    a++;
    b++;
  }
  return *a == *b;
}

static void sh_exit(int code) {
  int block[2] = {0x20026 /* ADP_Stopped_ApplicationExit */, code};
  sh_call(0x18 /* SYS_EXIT */, block);
  for (;;) {
  }
}

/* ── Vector table + reset ─────────────────────────────────────────────── */

extern unsigned _estack;

void Reset_Handler(void);
void Default_Handler(void);
void noc_boot(void);
int noc_mve_parity_run(void);

__attribute__((section(".vectors"), used)) void (*const noc_vectors[16])(void) = {
    (void (*)(void))&_estack, Reset_Handler,
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    Default_Handler, Default_Handler};

/* A fault means the parity run never completed: say so on the way out — a
 * silent hang would be indistinguishable from a missing QEMU. */
void Default_Handler(void) {
  sh_puts("MVE_QEMU_FAIL faulted (HardFault/other exception)\n");
  sh_exit(2);
}

__attribute__((naked)) void Reset_Handler(void) {
  __asm__ volatile("ldr sp, =_estack\n\tbl noc_boot\n\tb .\n");
}

void noc_boot(void) {
  /* M-profile starts with the FPU/MVE coprocessors DISABLED (CPACR CP10/CP11
   * clear): the first FP or Helium instruction would take a NOCP UsageFault.
   * A real Cortex-M55 startup does this too — without it the parity run dies
   * in the first vmulq.f32. */
  *(volatile uint32_t *)0xE000ED88u |= (0xFu << 20);
  __asm__ volatile("dsb\n\tisb\n");
  sh_exit(noc_mve_parity_run());
}

/* ── Scalar reference entry points (renamed copies, see the cmake script) ─ */

extern void ref_noctilio__gain_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                               uint32_t frames, float gain);
extern void ref_noctilio__gain_ramp_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                                    uint32_t frames,
                                                    float gain_start,
                                                    float gain_end);
extern void ref_noctilio__pan_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                              uint32_t frames, float pan);
extern void ref_noctilio__balance_stereo_f32_simd(noctilio_stereo_f32_t *buf,
                                                  uint32_t frames, float balance);
extern void ref_noctilio__mix_stereo_f32_simd(noctilio_stereo_f32_t *dst,
                                              const noctilio_stereo_f32_t *a,
                                              float gain_a,
                                              const noctilio_stereo_f32_t *b,
                                              float gain_b, uint32_t frames);
extern void ref_noctilio__s16_to_f32_simd(noctilio_stereo_f32_t *dst,
                                          const noctilio_stereo_s16_t *src,
                                          uint32_t frames);
extern void ref_noctilio__f32_to_s16_simd(noctilio_stereo_s16_t *dst,
                                          const noctilio_stereo_f32_t *src,
                                          uint32_t frames);

/* ── Same vectors, same LCG, same tolerances as the host test ─────────── */

#define N_VEC 128u
#define N_TAIL 67u
#define MAX_N 128u

static uint32_t g_rng = 0x9E3779B9u;

static uint32_t rng_next(void) {
  g_rng = g_rng * 1664525u + 1013904223u;
  return g_rng;
}

static float frand(float lo, float hi) {
  const float u = (float)(rng_next() >> 8) / 16777216.0f;
  return lo + (hi - lo) * u;
}

static void fill_f32(noctilio_stereo_f32_t *b, uint32_t n, float lo, float hi) {
  for (uint32_t i = 0; i < n; i++) {
    b[i].left = frand(lo, hi);
    b[i].right = frand(lo * 0.75f, hi * 0.75f);
  }
}

static void fill_s16(noctilio_stereo_s16_t *b, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    b[i].left = (int16_t)(rng_next() >> 16);
    b[i].right = (int16_t)(rng_next() >> 16);
  }
}

static int g_fail = 0;

static void fail_f32(const char *tag, uint32_t n, uint32_t i, float a, float b) {
  float d = a - b;
  if (d < 0.0f)
    d = -d;
  sh_puts("MVE_QEMU_FAIL ");
  sh_puts(tag);
  sh_puts(" frames=");
  sh_putu(n);
  sh_puts(" frame=");
  sh_putu(i);
  sh_putkv(" absdiff_x1e9", (unsigned)(d * 1e9f + 0.5f));
  sh_puts("\n");
  g_fail++;
}

/* Returns the worst absolute deviation seen; the tolerance is the caller's
 * policy (eps == 0 means EXACT: value equality). */
static float cmp_f32(const noctilio_stereo_f32_t *a,
                     const noctilio_stereo_f32_t *b, uint32_t n,
                     const char *tag, float eps) {
  float worst = 0.0f;
  for (uint32_t i = 0; i < n; i++) {
    float dl = a[i].left - b[i].left;
    float dr = a[i].right - b[i].right;
    if (dl < 0.0f)
      dl = -dl;
    if (dr < 0.0f)
      dr = -dr;
    if (dl > worst)
      worst = dl;
    if (dr > worst)
      worst = dr;
    if ((eps == 0.0f && (a[i].left != b[i].left || a[i].right != b[i].right)) ||
        dl > eps || dr > eps) {
      fail_f32(tag, n, i, a[i].left, b[i].left);
      return worst;
    }
  }
  return worst;
}

/* max_lsb is the caller's policy: 0 = EXACT (bit-equal). */
static int cmp_s16(const noctilio_stereo_s16_t *a,
                   const noctilio_stereo_s16_t *b, uint32_t n,
                   const char *tag, int max_lsb) {
  int worst = 0;
  for (uint32_t i = 0; i < n; i++) {
    int dl = (int)a[i].left - (int)b[i].left;
    int dr = (int)a[i].right - (int)b[i].right;
    if (dl < 0)
      dl = -dl;
    if (dr < 0)
      dr = -dr;
    if (dl > worst)
      worst = dl;
    if (dr > worst)
      worst = dr;
    if (dl > max_lsb || dr > max_lsb) {
      sh_puts("MVE_QEMU_FAIL ");
      sh_puts(tag);
      sh_putkv(" lsb_deviation_max", (unsigned)max_lsb);
      sh_putkv(" measured", (unsigned)(dl > dr ? dl : dr));
      sh_puts("\n");
      g_fail++;
      return worst;
    }
  }
  return worst;
}

/* Worst deviations, printed as integers scaled by 1e9 (no float printing in
 * a freestanding binary). */
static unsigned g_worst_1e9[8];
static const char *g_worst_tag[8];
static int g_worst_n = 0;

static void note_worst(const char *tag, float dev) {
  unsigned v = (unsigned)(dev * 1e9f + 0.5f);
  for (int i = 0; i < g_worst_n; i++) {
    if (str_eq(g_worst_tag[i], tag)) {
      if (v > g_worst_1e9[i])
        g_worst_1e9[i] = v;
      return;
    }
  }
  g_worst_tag[g_worst_n] = tag;
  g_worst_1e9[g_worst_n] = v;
  g_worst_n++;
}

/* ── Explicit INTERLEAVED stereo layout check (BOTH directions) ──────────
 *
 * The two conversion kernels shipped with a DEFECT that random vectors did
 * not make obvious: MVE's widen/narrow deinterleaved, so a file came out as
 * all-lefts then all-rights. This pins the element ORDER with the exact
 * fixed vector the defect was reported with — 100 200 300 400 500 600 700 800
 * = FOUR interleaved frames [L0 R0 L1 R1 L2 R2 L3 R3], every value distinct —
 * in BOTH directions, and prints the lanes so the transcript shows the order
 * rather than asserting it silently.
 *
 * Two lengths per direction: 4 frames (exactly one vector iteration) and 6
 * frames (one vector iteration plus the 2-frame scalar tail), so the vector
 * body and the tail are both pinned to the same order. */
static void layout_print(const char *tag, const int16_t *p, uint32_t n) {
  sh_puts("MVE_QEMU layout ");
  sh_puts(tag);
  sh_putkv(" lanes", n);
  for (uint32_t i = 0; i < n; i++) {
    sh_puti((int)p[i]);
    sh_puts(" ");
  }
  sh_puts("\n");
}

/* Round-tripped f32 lanes, printed in s16 units (x * 32768 is exact for a
 * value that came from an int16). */
static void layout_print_f32(const char *tag, const noctilio_stereo_f32_t *f,
                             uint32_t frames) {
  sh_puts("MVE_QEMU layout ");
  sh_puts(tag);
  sh_putkv(" frames", frames);
  for (uint32_t i = 0; i < frames; i++) {
    sh_puti((int)(f[i].left * 32768.0f + (f[i].left < 0.0f ? -0.5f : 0.5f)));
    sh_puts(" ");
    sh_puti((int)(f[i].right * 32768.0f + (f[i].right < 0.0f ? -0.5f : 0.5f)));
    sh_puts(" ");
  }
  sh_puts("\n");
}

static void layout_case(uint32_t frames,
                        const int16_t *src /* 2 * frames, interleaved */) {
  noctilio_stereo_f32_t f[8];
  noctilio_stereo_s16_t d16[8];
  int16_t got[16]; /* zeroed: only 2*frames lanes are written below */

  for (uint32_t i = 0; i < 16u; i++)
    got[i] = 0;

  /* s16 -> f32: the widened values, back in s16 units, must be src in the
   * SAME order (L0 R0 L1 R1 ...). */
  noctilio_s16_to_f32(f, (const noctilio_stereo_s16_t *)src, frames);
  layout_print("s16_to_f32 in ", src, 2u * frames);
  for (uint32_t i = 0; i < frames; i++) {
    float want_l = (float)src[2u * i] * (1.0f / 32768.0f);
    float want_r = (float)src[2u * i + 1u] * (1.0f / 32768.0f);
    if (f[i].left != want_l || f[i].right != want_r) {
      sh_puts("MVE_QEMU_FAIL s16_to_f32 layout");
      sh_putkv(" frames", frames);
      sh_putkv(" frame", i);
      sh_putkv(" got_l_x32768", (unsigned)(f[i].left * 32768.0f + 0.5f));
      sh_puts("\n");
      g_fail++;
      break;
    }
  }
  layout_print_f32("s16_to_f32 out", f, frames);

  /* f32 -> s16: encode the same interleaved vector back; it must return the
   * source halfwords in the SAME order. */
  for (uint32_t i = 0; i < frames; i++) {
    f[i].left = (float)src[2u * i] * (1.0f / 32768.0f);
    f[i].right = (float)src[2u * i + 1u] * (1.0f / 32768.0f);
  }
  noctilio_f32_to_s16(d16, f, frames);
  for (uint32_t i = 0; i < frames; i++) {
    got[2u * i] = d16[i].left;
    got[2u * i + 1u] = d16[i].right;
  }
  layout_print("f32_to_s16 out", got, 2u * frames);
  for (uint32_t i = 0; i < 2u * frames; i++) {
    if (got[i] != src[i]) {
      sh_puts("MVE_QEMU_FAIL f32_to_s16 layout");
      sh_putkv(" frames", frames);
      sh_putkv(" lane", i);
      sh_puti((int)got[i]);
      sh_puts(" want ");
      sh_puti((int)src[i]);
      sh_puts("\n");
      g_fail++;
      break;
    }
  }
}

static void layout_check(void) {
  /* The reported vector: FOUR interleaved frames, every value distinct so a
   * deinterleave (evens then odds) is unmistakable. */
  static const int16_t four[8] = {100, 200, 300, 400, 500, 600, 700, 800};
  /* SIX frames = one 4-frame vector iteration + the 2-frame scalar tail. */
  static const int16_t six[12] = {-32768, 32767, 1000, -1000, 2000, -2000,
                                  3000,   -3000, 4000, -4000, 5000, -5000};

  layout_case(4u, four);
  layout_case(6u, six);
}

int noc_mve_parity_run(void) {
  noctilio_stereo_f32_t in[MAX_N], in2[MAX_N], a[MAX_N], b[MAX_N];
  noctilio_stereo_s16_t s16[MAX_N], d16a[MAX_N], d16b[MAX_N];

  sh_puts("MVE_QEMU backend=mve cpu=cortex-m55\n");

  /* gain — exact */
  {
    static const float gains[] = {0.0f, 0.5f, 1.7f, -0.25f, 1.0f};
    float w = 0.0f;
    for (unsigned t = 0; t < sizeof(gains) / sizeof(gains[0]); t++) {
      for (uint32_t k = 0; k < 2u; k++) {
        uint32_t n = k ? N_TAIL : N_VEC;
        float d;
        fill_f32(in, n, -1.0f, 1.0f);
        memcpy(a, in, n * sizeof(in[0]));
        memcpy(b, in, n * sizeof(in[0]));
        noctilio_gain_stereo_f32(a, n, gains[t]);
        ref_noctilio__gain_stereo_f32_simd(b, n, gains[t]);
        d = cmp_f32(a, b, n, "gain", 0.0f);
        if (d > w)
          w = d;
      }
    }
    note_worst("gain", w);
  }

  /* gain_ramp — exact (scalar in every backend) */
  {
    static const float rs[] = {0.0f, 1.0f, 1.0f, 0.0f, 0.5f, 0.5f, 1.0f, 0.25f};
    float w = 0.0f;
    for (unsigned t = 0; t < 4u; t++) {
      for (uint32_t k = 0; k < 2u; k++) {
        uint32_t n = k ? N_TAIL : N_VEC;
        float d;
        fill_f32(in, n, -1.0f, 1.0f);
        memcpy(a, in, n * sizeof(in[0]));
        memcpy(b, in, n * sizeof(in[0]));
        noctilio_gain_ramp_stereo_f32(a, n, rs[2 * t], rs[2 * t + 1]);
        ref_noctilio__gain_ramp_stereo_f32_simd(b, n, rs[2 * t], rs[2 * t + 1]);
        d = cmp_f32(a, b, n, "gain_ramp", 0.0f);
        if (d > w)
          w = d;
      }
    }
    note_worst("gain_ramp", w);
  }

  /* pan — exact */
  {
    static const float pans[] = {-1.0f, -0.5f, 0.0f, 0.3f, 1.0f};
    float w = 0.0f;
    for (unsigned t = 0; t < sizeof(pans) / sizeof(pans[0]); t++) {
      for (uint32_t k = 0; k < 2u; k++) {
        uint32_t n = k ? N_TAIL : N_VEC;
        float d;
        fill_f32(in, n, -1.0f, 1.0f);
        memcpy(a, in, n * sizeof(in[0]));
        memcpy(b, in, n * sizeof(in[0]));
        noctilio_pan_stereo_f32(a, n, pans[t]);
        ref_noctilio__pan_stereo_f32_simd(b, n, pans[t]);
        d = cmp_f32(a, b, n, "pan", 0.0f);
        if (d > w)
          w = d;
      }
    }
    note_worst("pan", w);
  }

  /* balance — exact, including the out-of-range clamp */
  {
    static const float bs[] = {-1.0f, -0.5f, 0.0f, 0.5f, 1.0f, 2.0f, -2.0f};
    float w = 0.0f;
    for (unsigned t = 0; t < sizeof(bs) / sizeof(bs[0]); t++) {
      for (uint32_t k = 0; k < 2u; k++) {
        uint32_t n = k ? N_TAIL : N_VEC;
        float d;
        fill_f32(in, n, -1.0f, 1.0f);
        memcpy(a, in, n * sizeof(in[0]));
        memcpy(b, in, n * sizeof(in[0]));
        noctilio_balance_stereo_f32(a, n, bs[t]);
        ref_noctilio__balance_stereo_f32_simd(b, n, bs[t]);
        d = cmp_f32(a, b, n, "balance", 0.0f);
        if (d > w)
          w = d;
      }
    }
    note_worst("balance", w);
  }

  /* mix — bounded: vfmaq_f32 fuses one multiply-add */
  {
    static const float gs[][2] = {{0.5f, -0.25f}, {1.0f, 0.0f},  {0.0f, 1.0f},
                                  {-1.0f, 1.0f},  {0.3f, 0.7f},  {1.234f, -0.9f},
                                  {0.1f, 0.9f},   {-0.37f, 0.61f}};
    float w = 0.0f;
    for (unsigned t = 0; t < sizeof(gs) / sizeof(gs[0]); t++) {
      for (uint32_t k = 0; k < 2u; k++) {
        uint32_t n = k ? N_TAIL : N_VEC;
        float d;
        fill_f32(in, n, -1.0f, 1.0f);
        fill_f32(in2, n, -1.0f, 1.0f);
        memset(a, 0, n * sizeof(a[0]));
        memset(b, 0, n * sizeof(b[0]));
        noctilio_mix_stereo_f32(a, in, gs[t][0], in2, gs[t][1], n);
        ref_noctilio__mix_stereo_f32_simd(b, in, gs[t][0], in2, gs[t][1], n);
        d = cmp_f32(a, b, n, "mix", 1e-6f);
        if (d > w)
          w = d;
      }
    }
    note_worst("mix", w);
  }

  /* s16_to_f32 — exact */
  {
    float w = 0.0f;
    for (uint32_t k = 0; k < 2u; k++) {
      uint32_t n = k ? N_TAIL : N_VEC;
      float d;
      fill_s16(s16, n);
      noctilio_s16_to_f32(a, s16, n);
      ref_noctilio__s16_to_f32_simd(b, s16, n);
      d = cmp_f32(a, b, n, "s16_to_f32", 0.0f);
      if (d > w)
        w = d;
    }
    note_worst("s16_to_f32", w);
  }

  /* f32_to_s16 — EXACT: every backend rounds to nearest, ties to even, and
   * scales by the same 32768 (see src/platform/dsp_kernels.c). The old +-1
   * LSB allowance was the scalar reference truncating; it does not any more,
   * so this holds the MVE backend to the host test's zero tolerance. */
  {
    int w = 0;
    for (uint32_t k = 0; k < 2u; k++) {
      uint32_t n = k ? N_TAIL : N_VEC;
      int d;
      fill_f32(in, n, -2.0f, 2.0f);
      noctilio_f32_to_s16(d16a, in, n);
      ref_noctilio__f32_to_s16_simd(d16b, in, n);
      d = cmp_s16(d16a, d16b, n, "f32_to_s16", 0);
      if (d > w)
        w = d;
    }
    note_worst("f32_to_s16", (float)w);
  }

  /* The S16<->F32 element ORDER, both directions, on the exact vector the
   * defect was reported with. */
  layout_check();

  for (int i = 0; i < g_worst_n; i++) {
    sh_puts("MVE_QEMU kernel=");
    sh_puts(g_worst_tag[i]);
    sh_putkv(" worst_x1e9", g_worst_1e9[i]);
    sh_puts("\n");
  }

  if (g_fail) {
    sh_puts("MVE_QEMU_FAIL count=");
    sh_putu((unsigned)g_fail);
    sh_puts("\n");
    return 1;
  }
  sh_puts("MVE_QEMU_PASS\n");
  return 0;
}
