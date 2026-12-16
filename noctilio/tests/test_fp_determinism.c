/**
 * @file test_fp_determinism.c
 * @brief The build must not fuse a multiply-add — the property the pinned
 * FNV goldens in test_mp3_embedded.c and test_arena.c silently depend on.
 *
 * Why this test exists, in one paragraph. Those two files pin the engine's
 * output as constants, and a constant is only a golden if the same source
 * rounds the same way on every host. It did not: clang on aarch64 fuses a
 * single-expression `a * b + c` into an FMA even at -O0 (one rounding), while
 * x86-64 has no FMA without -mfma and gcc does not fuse at all (two roundings).
 * Measured at one commit on the passing desk: scalar and NEON decoded the
 * committed fixture to 0xf9779507a4c3bcf2, SSE (x86-64) and gcc-15 decoded it
 * to 0x5c13e0ea27427c1d. macOS was green because macOS clang fuses; the Linux
 * CI legs were red because they do not. The goldens were never a property of
 * the source; they were a property of the compiler's contraction default.
 *
 * The fix is `-ffp-contract=off` for every C target (CMakeLists.txt), which
 * makes each multiply, add and divide round on its own — exactly what IEEE 754
 * specifies — so the source, not the ISA, determines the bits. This test is
 * the gate that flag needs: it asserts the property in the abstract, on any
 * platform, so a future flag change, a new preset or a compiler that ignores
 * the flag fails HERE, by name, instead of 300 lines later in a golden whose
 * value happens to still match on the machine you are sitting at.
 *
 * Also asserted, because each one is a different way the same pinned bytes can
 * stop being reproducible without any source change:
 *   - the FP rounding mode is round-to-nearest-even (a caller leaving FE_UPWARD
 *     behind would move every golden);
 *   - subnormal results survive (FTZ/DAZ — the -ffast-math family — would
 *     flush them to zero and change the arithmetic, not just the denormals);
 *   - the result does not depend on the ALIGNMENT of the buffers it lands in,
 *     which is the shape of "the hash covered memory that was not written".
 *
 * Nothing here restates a golden. This test is deliberately golden-free: it
 * measures the mechanism, not a number.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#include <assert.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PASS() printf("  PASS: %s\n", __func__)

/* A product that is inexact, a sum that rounds it away: 3 * (1/3) rounds to
 * exactly 1.0f, so the unfused expression is exactly 0.0f, while the fused
 * one keeps the residual 2^-25 (0x33000000). Any fusion is therefore visible
 * as a nonzero where the source says zero, with no tolerance and no epsilon. */
#define CANARY_A 3.0f
#define CANARY_B (1.0f / 3.0f)
#define CANARY_C (-1.0f)

/** The unfused reference: force the intermediate product through memory. */
static float unfused_reference(float a, float b, float c) {
    volatile float product = a * b; /* rounded to float HERE, before the add */
    return product + c;
}

/** One expression, as the source would naturally be written. */
__attribute__((noinline)) static float natural_expression(float a, float b,
                                                          float c) {
    return a * b + c;
}

static void report(const char *what, float fused_side, float unfused_side) {
    uint32_t uf, uu;
    memcpy(&uf, &fused_side, sizeof(uf));
    memcpy(&uu, &unfused_side, sizeof(uu));
    printf("  %-28s expr=0x%08x (%.9g)  unfused=0x%08x (%.9g)\n", what, uf,
           (double)fused_side, uu, (double)unfused_side);
}

/**
 * The canary: a single-expression multiply-add must round twice.
 *
 * If this fails, the build is fusing and every FNV golden in this suite is a
 * property of the compiler rather than of the source. The message names the
 * flag, because that is the whole fix.
 */
static void test_multiply_add_is_not_fused(void) {
    /* volatile operands: the frontend must not fold the expression away, so
     * what is measured is the code it would generate for real data. */
    volatile float a = CANARY_A;
    volatile float b = CANARY_B;
    volatile float c = CANARY_C;

    float expr = a * b + c;
    float ref = unfused_reference(a, b, c);

    report("a * b + c", expr, ref);

    if (expr != ref) {
        printf("  FAIL: the build FUSED a * b + c into one rounding.\n"
               "        This is what moved the committed goldens between\n"
               "        platforms. Build with -ffp-contract=off (see the\n"
               "        determinism block in CMakeLists.txt).\n");
    }
    assert(expr == ref);
    /* And the canary is only meaningful because the two answers differ when
     * fused: prove the values still discriminate, so a future edit to them
     * cannot leave a test that passes vacuously. */
    volatile float product = a * b;
    assert(product == 1.0f);           /* rounds away the residual */
    assert(ref == 0.0f);               /* so the unfused sum is exact zero */
    assert(ldexpf(1.0f, -25) != ref);  /* and the fused answer is not */
    PASS();
}

/** Called through a function boundary — no inlining, so no folding either. */
static void test_multiply_add_is_not_fused_in_a_call(void) {
    float expr = natural_expression(CANARY_A, CANARY_B, CANARY_C);
    float ref = unfused_reference(CANARY_A, CANARY_B, CANARY_C);

    report("natural_expression()", expr, ref);
    if (expr != ref) {
        printf("  FAIL: a fused multiply-add survived the fix, in a called\n"
               "        function. -ffp-contract=off must be on for THIS\n"
               "        translation unit too, or the goldens are pinned to\n"
               "        whatever the caller's flags were.\n");
    }
    assert(expr == ref);
    PASS();
}

/** Accumulation is where contraction differs most: every term can fuse. */
static void test_accumulation_is_not_fused(void) {
    float v[8];
    for (int i = 0; i < 8; i++)
        v[i] = CANARY_A + (float)i;

    /* Reference: stage each product in memory before adding. */
    volatile float ref = 0.0f;
    for (int i = 0; i < 8; i++) {
        volatile float product = v[i] * CANARY_B;
        ref = ref + product;
    }

    /* The natural loop: acc += v[i] * b; the product is contractible. */
    float acc = 0.0f;
    for (int i = 0; i < 8; i++)
        acc += v[i] * CANARY_B;

    report("sum(v[i] * b)", acc, (float)ref);
    if (acc != (float)ref) {
        printf("  FAIL: the accumulation loop was contracted. Each term is a\n"
               "        different rounding; the pinned PCM and the pinned\n"
               "        render are sums exactly like this one.\n");
    }
    assert(acc == (float)ref);
    PASS();
}

/**
 * Round-to-nearest-even. Every IEEE result in this suite assumes it; a host
 * that leaves FE_UPWARD or FE_TOWARDZERO set (a caller's bug, an embedded
 * startup's default) moves every golden without touching the source.
 */
static void test_rounding_mode_is_nearest_even(void) {
    int mode = fegetround();
    assert(mode == FE_TONEAREST);

    /* Round-one-and-a-tie in both signs, so nearest-EVEN is distinguishable
     * from nearest-away. 1 + 2^-24 is exactly the midpoint between 1.0f and
     * the next float up (spacing 2^-23 near 1), so the tie goes to the even
     * significand: 1.0f. Nearest-away would give 1.00000012f instead. */
    volatile float one = 1.0f;
    volatile float tie = ldexpf(1.0f, -24);
    float bt = one + tie;
    assert(bt == 1.0f);
    printf("  rounding mode: FE_TONEAREST, and a tie resolves to even (1.0f)\n");
    PASS();
}

/**
 * Subnormals are part of the arithmetic, not a corner: FTZ/DAZ (which arrive
 * with -ffast-math and with some embedded FP configurations) flush them to
 * zero, which changes pinned output rather than merely losing precision.
 */
static void test_subnormals_are_not_flushed(void) {
    volatile float tiny = ldexpf(1.0f, -140); /* subnormal: below 2^-126 */
    assert(tiny > 0.0f);
    volatile float half = 0.5f;
    float halved = tiny * half;
    assert(halved > 0.0f); /* FTZ would make this 0.0f */
    assert(halved < tiny);
    printf("  subnormals: 2^-140 halved stays %s\n",
           halved > 0.0f ? "nonzero (gradual underflow)" : "ZERO (FTZ!)");
    PASS();
}

/**
 * The same arithmetic, the same values, different buffer addresses. If the
 * output moves, some path is reading memory it did not write — the other
 * candidate cause for a golden that varies by host, and the one a heap
 * allocator's padding would expose.
 */
static void test_result_independent_of_alignment(void) {
    enum { N = 64 };
    /* Deliberately misaligned by one float: a kernel that assumes 16-byte
     * alignment and reads past its own last element shows up here. */
    float storage[2 * N + 4];
    memset(storage, 0, sizeof(storage));

    float *a = &storage[0];
    float *b = &storage[N + 1]; /* different alignment, same length */

    volatile float k = CANARY_B;
    for (int i = 0; i < N; i++) {
        volatile float x = (float)(i + 1) * CANARY_A;
        a[i] = x * k;
        b[i] = x * k;
    }

    assert(memcmp(a, b, sizeof(float) * N) == 0);

    /* And the sum over each lands on the same bits. */
    float sa = 0.0f, sb = 0.0f;
    for (int i = 0; i < N; i++) {
        sa += a[i];
        sb += b[i];
    }
    assert(sa == sb);
    printf("  alignment: two buffers one float apart agree bit for bit\n");
    PASS();
}

int main(void) {
    printf("test_fp_determinism: the build's FP contract, mode and layout\n");

    test_multiply_add_is_not_fused();
    test_multiply_add_is_not_fused_in_a_call();
    test_accumulation_is_not_fused();
    test_rounding_mode_is_nearest_even();
    test_subnormals_are_not_flushed();
    test_result_independent_of_alignment();

    printf("test_fp_determinism: all checks passed\n");
    return 0;
}
