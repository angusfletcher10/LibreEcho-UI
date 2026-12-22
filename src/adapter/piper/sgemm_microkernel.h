/*
 * Private synthesis helper header: software-pipelined, prefetched ARMv7 NEON
 * FP32 SGEMM microkernels for ONNX Runtime MLAS (MlasSgemmKernelZero/Add).
 *
 * Scope: LE456-B-Synthesis isolated engine optimization.
 * Preserves exact MLAS packed-B (16-column panel) layout, IEEE-754 non-fused
 * FP32 rounding (vmla.f32), and sequential k = 0..K-1 reduction order.
 * Unsupported shapes (m == 0, k == 0, n < 16 tails, alpha != 1.0f) and
 * LE_KREF=1 fall back unmodified to the real MLAS kernel.
 */
#ifndef LE_SYNTHESIS_SGEMM_MICROKERNEL_H
#define LE_SYNTHESIS_SGEMM_MICROKERNEL_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/*
 * Compile with -ffp-contract=off so portable FP32 arithmetic matches non-fused
 * ARMv7 NEON vmla.f32 rounding across GCC and Clang without unknown-pragma errors.
 */

#ifdef __cplusplus
extern "C" {
#endif

#define LE_SGEMM_PARAM \
    const float *a, const float *b, float *c, size_t k, size_t m, size_t n, \
    size_t lda, size_t ldc, float alpha
#define LE_SGEMM_ARGS a, b, c, k, m, n, lda, ldc, alpha

typedef size_t (*le_sgemm_kernel_fn)(LE_SGEMM_PARAM);

enum le_sgemm_mode {
    LE_SGEMM_MODE_CANDIDATE = 0,
    LE_SGEMM_MODE_REF = 1,
    LE_SGEMM_MODE_CONTROL = 2
};

void le_sgemm_init_mode_from_env(void);

#if defined(LE_SGEMM_HOST_TEST) || defined(LE_SGEMM_ENABLE_TEST_HOOKS)
void le_sgemm_set_mode_for_test(int mode);
int le_sgemm_get_mode_for_test(void);
void le_sgemm_reset_stats_for_test(void);
void le_sgemm_get_stats_for_test(size_t *fast_calls, size_t *fallback_calls);
#endif

/*
 * Dispatch decision for one MlasSgemmKernelZero/Add invocation.
 * Returns the row count (1, 2, or 3) handled by the optimized path, or 0 when
 * the call must delegate unmodified to the real MLAS kernel.
 */
static inline size_t le_sgemm_select_fast_rows(int mode, const float *a,
                                               const float *b, const float *c,
                                               size_t k, size_t m, size_t n,
                                               float alpha)
{
    if (mode == LE_SGEMM_MODE_REF || !a || !b || !c || m == 0 || k == 0 ||
        n < 16 || alpha != 1.0f) {
        return 0;
    }
    if (mode == LE_SGEMM_MODE_CONTROL) {
        if (m < 3 || k < 2 || (k & 1u) != 0u) {
            return 0;
        }
        return 3;
    }
    if (m >= 3) {
        return 3;
    }
    if (m == 2) {
        return 2;
    }
    return 1;
}

/* Delegate an arbitrary row/tail slice to the unmodified MLAS kernel. */
static inline void le_sgemm_run_fallback(le_sgemm_kernel_fn orig,
                                         const float *a, const float *b,
                                         float *c, size_t k, size_t m, size_t n,
                                         size_t lda, size_t ldc, float alpha)
{
    while (m > 0) {
        size_t r = orig(a, b, c, k, m, n, lda, ldc, alpha);
        if (r == 0 || r > m) {
            abort();
        }
        a += r * lda;
        c += r * ldc;
        m -= r;
    }
}

/*
 * Portable exact FP32 semantic model of one 16-column panel (matches vmla.f32
 * non-fused rounding and exact k = 0..K-1 reduction order when compiled with
 * -ffp-contract=off). Used on non-ARMv7 hosts for deterministic parity tests.
 */
static inline const float *le_sgemm_portable_panel16(
    int add, size_t rows, const float *a, const float *b, float *c, size_t k,
    size_t lda, size_t ldc)
{
    float acc[3][16];
    for (size_t r = 0; r < rows; ++r) {
        for (size_t j = 0; j < 16; ++j) {
            acc[r][j] = 0.0f;
        }
    }
    for (size_t p = 0; p < k; ++p) {
        const float *bp = b + p * 16;
        for (size_t r = 0; r < rows; ++r) {
            float av = a[r * lda + p];
            for (size_t j = 0; j < 16; ++j) {
                float prod = av * bp[j];
                acc[r][j] = acc[r][j] + prod;
            }
        }
    }
    for (size_t r = 0; r < rows; ++r) {
        float *cr = c + r * ldc;
        if (add) {
            for (size_t j = 0; j < 16; ++j) {
                cr[j] = acc[r][j] + cr[j];
            }
        } else {
            for (size_t j = 0; j < 16; ++j) {
                cr[j] = acc[r][j];
            }
        }
    }
    return b + k * 16;
}

#if defined(__arm__) && defined(__ARM_NEON)

#define LE_VZERO(q) "veor " #q "," #q "," #q "\n\t"

/*
 * Legacy unpipelined 3x16 kernel matching control/engine/kernel.c (k >= 2, even),
 * retained behind LE_KMODE=control for controlled 3-way A/B benchmarks on device.
 */
#define LE_CTRL_ACC(r, s, t, l) \
    "vmla.f32 q" #r ",q2,d0[" #l "]\n\t" \
    "vmla.f32 q" #s ",q2,d1[" #l "]\n\t" \
    "vmla.f32 q" #t ",q2,d2[" #l "]\n\t"
#define LE_CTRL_NEXT(r, s, t, l) \
    "vmla.f32 q" #r ",q3,d0[" #l "]\n\t" \
    "vmla.f32 q" #s ",q3,d1[" #l "]\n\t" \
    "vmla.f32 q" #t ",q3,d2[" #l "]\n\t"
#define LE_CTRL_STEP(l) \
    "vld1.32 {d4-d7},[%[b]]!\n\t" LE_CTRL_ACC(4, 8, 12, l) LE_CTRL_NEXT(5, 9, 13, l) \
    "vld1.32 {d4-d7},[%[b]]!\n\t" LE_CTRL_ACC(6, 10, 14, l) LE_CTRL_NEXT(7, 11, 15, l)
#define LE_CTRL_SAVE(x, y, base) "vst1.32 {d" #x "-d" #y "},[%[" #base "]]!\n\t"
#define LE_CTRL_SUM(x, y, base) \
    "vld1.32 {d4-d7},[%[" #base "]]\n\t" \
    "vadd.f32 q" #x ",q" #x ",q2\n\t" \
    "vadd.f32 q" #y ",q" #y ",q3\n\t"

#define LE_CTRL_STORE_ZERO \
    LE_CTRL_SAVE(8, 11, u) LE_CTRL_SAVE(12, 15, u) \
    LE_CTRL_SAVE(16, 19, v) LE_CTRL_SAVE(20, 23, v) \
    LE_CTRL_SAVE(24, 27, w) LE_CTRL_SAVE(28, 31, w)

#define LE_CTRL_STORE_ADD \
    LE_CTRL_SUM(4, 5, u) LE_CTRL_SAVE(8, 11, u) \
    LE_CTRL_SUM(6, 7, u) LE_CTRL_SAVE(12, 15, u) \
    LE_CTRL_SUM(8, 9, v) LE_CTRL_SAVE(16, 19, v) \
    LE_CTRL_SUM(10, 11, v) LE_CTRL_SAVE(20, 23, v) \
    LE_CTRL_SUM(12, 13, w) LE_CTRL_SAVE(24, 27, w) \
    LE_CTRL_SUM(14, 15, w) LE_CTRL_SAVE(28, 31, w)

#define LE_DEFINE_CTRL_3X16_PANEL(fn_name, store_asm) \
static inline const float *fn_name( \
    const float *a, const float *b, float *c, size_t k, size_t lda, size_t ldc) \
{ \
    const float *x = a; \
    const float *y = a + lda; \
    const float *z = a + 2 * lda; \
    float *u = c; \
    float *v = c + ldc; \
    float *w = c + 2 * ldc; \
    size_t count = k / 2; \
    __asm__ volatile( \
        LE_VZERO(q4) LE_VZERO(q5) LE_VZERO(q6) LE_VZERO(q7) \
        LE_VZERO(q8) LE_VZERO(q9) LE_VZERO(q10) LE_VZERO(q11) \
        LE_VZERO(q12) LE_VZERO(q13) LE_VZERO(q14) LE_VZERO(q15) \
        "1:\n\t" \
        "vld1.32 {d0},[%[x]]!\n\t" \
        "vld1.32 {d1},[%[y]]!\n\t" \
        "vld1.32 {d2},[%[z]]!\n\t" \
        LE_CTRL_STEP(0) \
        LE_CTRL_STEP(1) \
        "subs %[count],%[count],#1\n\t" \
        "bne 1b\n\t" \
        store_asm \
        : [x] "+&r"(x), [y] "+&r"(y), [z] "+&r"(z), \
          [u] "+&r"(u), [v] "+&r"(v), [w] "+&r"(w), \
          [b] "+&r"(b), [count] "+&r"(count) \
        : \
        : "cc", "memory", \
          "q0", "q1", "q2", "q3", "q4", "q5", "q6", "q7", \
          "q8", "q9", "q10", "q11", "q12", "q13", "q14", "q15"); \
    return b; \
}

LE_DEFINE_CTRL_3X16_PANEL(le_sgemm_neon_control_3x16_zero_panel, LE_CTRL_STORE_ZERO)
LE_DEFINE_CTRL_3X16_PANEL(le_sgemm_neon_control_3x16_add_panel, LE_CTRL_STORE_ADD)

/*
 * Candidate 3x16 NEON microkernel:
 * - Ping-pong q2/q3 B-vector loads scheduled 6 cycles ahead of first consumer.
 * - Lookahead A-row loads (d0, d1, d2) emitted as soon as each row finishes l=1.
 * - Software pld prefetch on packed B (+192 B, 3 cache lines ahead) and A rows.
 * - Peel-last-2K loop ensures zero over-read past A+k or B+16*k.
 * - Handles all k >= 1 (even and odd) using exact non-fused vmla.f32 order.
 */
#define LE_3X16_K0_BODY(l) \
    "vmla.f32 q4, q2, d0[" #l "]\n\t" \
    "vmla.f32 q8, q2, d1[" #l "]\n\t" \
    "vmla.f32 q12, q2, d2[" #l "]\n\t" \
    "vld1.32 {d4-d5}, [%[b]]!\n\t" \
    "vmla.f32 q5, q3, d0[" #l "]\n\t" \
    "pld [%[b], #192]\n\t" \
    "vmla.f32 q9, q3, d1[" #l "]\n\t" \
    "vmla.f32 q13, q3, d2[" #l "]\n\t" \
    "vld1.32 {d6-d7}, [%[b]]!\n\t" \
    "vmla.f32 q6, q2, d0[" #l "]\n\t" \
    "vmla.f32 q10, q2, d1[" #l "]\n\t" \
    "vmla.f32 q14, q2, d2[" #l "]\n\t" \
    "vld1.32 {d4-d5}, [%[b]]!\n\t" \
    "vmla.f32 q7, q3, d0[" #l "]\n\t" \
    "vmla.f32 q11, q3, d1[" #l "]\n\t" \
    "vmla.f32 q15, q3, d2[" #l "]\n\t"

#define LE_3X16_K1_LOOP \
    "vld1.32 {d6-d7}, [%[b]]!\n\t" \
    "vmla.f32 q4, q2, d0[1]\n\t" \
    "pld [%[x], #64]\n\t" \
    "vmla.f32 q8, q2, d1[1]\n\t" \
    "pld [%[y], #64]\n\t" \
    "vmla.f32 q12, q2, d2[1]\n\t" \
    "vld1.32 {d4-d5}, [%[b]]!\n\t" \
    "vmla.f32 q5, q3, d0[1]\n\t" \
    "pld [%[b], #192]\n\t" \
    "vmla.f32 q9, q3, d1[1]\n\t" \
    "pld [%[z], #64]\n\t" \
    "vmla.f32 q13, q3, d2[1]\n\t" \
    "vld1.32 {d6-d7}, [%[b]]!\n\t" \
    "vmla.f32 q6, q2, d0[1]\n\t" \
    "vmla.f32 q10, q2, d1[1]\n\t" \
    "vmla.f32 q14, q2, d2[1]\n\t" \
    "vld1.32 {d4-d5}, [%[b]]!\n\t" \
    "vmla.f32 q7, q3, d0[1]\n\t" \
    "vld1.32 {d0}, [%[x]]!\n\t" \
    "vmla.f32 q11, q3, d1[1]\n\t" \
    "vld1.32 {d1}, [%[y]]!\n\t" \
    "vmla.f32 q15, q3, d2[1]\n\t" \
    "vld1.32 {d2}, [%[z]]!\n\t" \
    "vld1.32 {d6-d7}, [%[b]]!\n\t"

#define LE_3X16_K1_LAST \
    "vld1.32 {d6-d7}, [%[b]]!\n\t" \
    "vmla.f32 q4, q2, d0[1]\n\t" \
    "vmla.f32 q8, q2, d1[1]\n\t" \
    "vmla.f32 q12, q2, d2[1]\n\t" \
    "vld1.32 {d4-d5}, [%[b]]!\n\t" \
    "vmla.f32 q5, q3, d0[1]\n\t" \
    "vmla.f32 q9, q3, d1[1]\n\t" \
    "vmla.f32 q13, q3, d2[1]\n\t" \
    "vld1.32 {d6-d7}, [%[b]]!\n\t" \
    "vmla.f32 q6, q2, d0[1]\n\t" \
    "vmla.f32 q10, q2, d1[1]\n\t" \
    "vmla.f32 q14, q2, d2[1]\n\t" \
    "vmla.f32 q7, q3, d0[1]\n\t" \
    "vmla.f32 q11, q3, d1[1]\n\t" \
    "vmla.f32 q15, q3, d2[1]\n\t"

#define LE_3X16_ODD \
    "vld1.32 {d0[0]}, [%[x]]!\n\t" \
    "vld1.32 {d1[0]}, [%[y]]!\n\t" \
    "vld1.32 {d2[0]}, [%[z]]!\n\t" \
    "vld1.32 {d4-d5}, [%[b]]!\n\t" \
    "vld1.32 {d6-d7}, [%[b]]!\n\t" \
    "vmla.f32 q4, q2, d0[0]\n\t" \
    "vmla.f32 q8, q2, d1[0]\n\t" \
    "vmla.f32 q12, q2, d2[0]\n\t" \
    "vld1.32 {d4-d5}, [%[b]]!\n\t" \
    "vmla.f32 q5, q3, d0[0]\n\t" \
    "vmla.f32 q9, q3, d1[0]\n\t" \
    "vmla.f32 q13, q3, d2[0]\n\t" \
    "vld1.32 {d6-d7}, [%[b]]!\n\t" \
    "vmla.f32 q6, q2, d0[0]\n\t" \
    "vmla.f32 q10, q2, d1[0]\n\t" \
    "vmla.f32 q14, q2, d2[0]\n\t" \
    "vmla.f32 q7, q3, d0[0]\n\t" \
    "vmla.f32 q11, q3, d1[0]\n\t" \
    "vmla.f32 q15, q3, d2[0]\n\t"

#define LE_3X16_STORE_ZERO \
    "vst1.32 {d8-d11}, [%[u]]!\n\t" \
    "vst1.32 {d12-d15}, [%[u]]!\n\t" \
    "vst1.32 {d16-d19}, [%[v]]!\n\t" \
    "vst1.32 {d20-d23}, [%[v]]!\n\t" \
    "vst1.32 {d24-d27}, [%[w]]!\n\t" \
    "vst1.32 {d28-d31}, [%[w]]!\n\t"

#define LE_3X16_STORE_ADD \
    "vld1.32 {d4-d7}, [%[u]]\n\t" \
    "vld1.32 {d0-d3}, [%[v]]\n\t" \
    "vadd.f32 q4, q4, q2\n\t" \
    "vadd.f32 q5, q5, q3\n\t" \
    "vst1.32 {d8-d11}, [%[u]]!\n\t" \
    "vld1.32 {d4-d7}, [%[u]]\n\t" \
    "vadd.f32 q8, q8, q0\n\t" \
    "vadd.f32 q9, q9, q1\n\t" \
    "vst1.32 {d16-d19}, [%[v]]!\n\t" \
    "vld1.32 {d0-d3}, [%[v]]\n\t" \
    "vadd.f32 q6, q6, q2\n\t" \
    "vadd.f32 q7, q7, q3\n\t" \
    "vst1.32 {d12-d15}, [%[u]]!\n\t" \
    "vld1.32 {d4-d7}, [%[w]]\n\t" \
    "vadd.f32 q10, q10, q0\n\t" \
    "vadd.f32 q11, q11, q1\n\t" \
    "vst1.32 {d20-d23}, [%[v]]!\n\t" \
    "vadd.f32 q12, q12, q2\n\t" \
    "vadd.f32 q13, q13, q3\n\t" \
    "vst1.32 {d24-d27}, [%[w]]!\n\t" \
    "vld1.32 {d4-d7}, [%[w]]\n\t" \
    "vadd.f32 q14, q14, q2\n\t" \
    "vadd.f32 q15, q15, q3\n\t" \
    "vst1.32 {d28-d31}, [%[w]]!\n\t"

#define LE_DEFINE_3X16_PANEL(fn_name, store_asm) \
static inline const float *fn_name( \
    const float *a, const float *b, float *c, size_t k, size_t lda, size_t ldc) \
{ \
    const float *x = a; \
    const float *y = a + lda; \
    const float *z = a + 2 * lda; \
    float *u = c; \
    float *v = c + ldc; \
    float *w = c + 2 * ldc; \
    size_t rem_k = k; \
    __asm__ volatile( \
        LE_VZERO(q4) LE_VZERO(q5) LE_VZERO(q6) LE_VZERO(q7) \
        LE_VZERO(q8) LE_VZERO(q9) LE_VZERO(q10) LE_VZERO(q11) \
        LE_VZERO(q12) LE_VZERO(q13) LE_VZERO(q14) LE_VZERO(q15) \
        "cmp %[k], #2\n\t" \
        "blo 4f\n\t" \
        "pld [%[b], #64]\n\t" \
        "pld [%[b], #128]\n\t" \
        "vld1.32 {d0}, [%[x]]!\n\t" \
        "vld1.32 {d1}, [%[y]]!\n\t" \
        "vld1.32 {d2}, [%[z]]!\n\t" \
        "vld1.32 {d4-d5}, [%[b]]!\n\t" \
        "vld1.32 {d6-d7}, [%[b]]!\n\t" \
        "cmp %[k], #4\n\t" \
        "blo 2f\n\t" \
        "1:\n\t" \
        LE_3X16_K0_BODY(0) \
        LE_3X16_K1_LOOP \
        "subs %[k], %[k], #2\n\t" \
        "cmp %[k], #4\n\t" \
        "bhs 1b\n\t" \
        "2:\n\t" \
        LE_3X16_K0_BODY(0) \
        LE_3X16_K1_LAST \
        "subs %[k], %[k], #2\n\t" \
        "4:\n\t" \
        "cmp %[k], #0\n\t" \
        "beq 5f\n\t" \
        LE_3X16_ODD \
        "5:\n\t" \
        store_asm \
        : [x] "+&r"(x), [y] "+&r"(y), [z] "+&r"(z), \
          [u] "+&r"(u), [v] "+&r"(v), [w] "+&r"(w), \
          [b] "+&r"(b), [k] "+&r"(rem_k) \
        : \
        : "cc", "memory", \
          "q0", "q1", "q2", "q3", "q4", "q5", "q6", "q7", \
          "q8", "q9", "q10", "q11", "q12", "q13", "q14", "q15"); \
    return b; \
}

LE_DEFINE_3X16_PANEL(le_sgemm_neon_3x16_zero_panel, LE_3X16_STORE_ZERO)
LE_DEFINE_3X16_PANEL(le_sgemm_neon_3x16_add_panel, LE_3X16_STORE_ADD)

/*
 * Candidate 2x16 NEON microkernel (handles m == 2 remainder rows on M=32, 128, ...):
 * Uses 4-way B buffering (q2, q3, q12, q13) with 8+ cycles of load-to-use slack.
 */
#define LE_2X16_STORE_ZERO \
    "vst1.32 {d8-d11}, [%[u]]!\n\t" \
    "vst1.32 {d12-d15}, [%[u]]!\n\t" \
    "vst1.32 {d16-d19}, [%[v]]!\n\t" \
    "vst1.32 {d20-d23}, [%[v]]!\n\t"

#define LE_2X16_STORE_ADD \
    "vld1.32 {d4-d7}, [%[u]]\n\t" \
    "vld1.32 {d0-d3}, [%[v]]\n\t" \
    "vadd.f32 q4, q4, q2\n\t" \
    "vadd.f32 q5, q5, q3\n\t" \
    "vst1.32 {d8-d11}, [%[u]]!\n\t" \
    "vld1.32 {d4-d7}, [%[u]]\n\t" \
    "vadd.f32 q8, q8, q0\n\t" \
    "vadd.f32 q9, q9, q1\n\t" \
    "vst1.32 {d16-d19}, [%[v]]!\n\t" \
    "vld1.32 {d0-d3}, [%[v]]\n\t" \
    "vadd.f32 q6, q6, q2\n\t" \
    "vadd.f32 q7, q7, q3\n\t" \
    "vst1.32 {d12-d15}, [%[u]]!\n\t" \
    "vadd.f32 q10, q10, q0\n\t" \
    "vadd.f32 q11, q11, q1\n\t" \
    "vst1.32 {d20-d23}, [%[v]]!\n\t"

#define LE_DEFINE_2X16_PANEL(fn_name, store_asm) \
static inline const float *fn_name( \
    const float *a, const float *b, float *c, size_t k, size_t lda, size_t ldc) \
{ \
    const float *x = a; \
    const float *y = a + lda; \
    float *u = c; \
    float *v = c + ldc; \
    size_t rem_k = k; \
    __asm__ volatile( \
        LE_VZERO(q4) LE_VZERO(q5) LE_VZERO(q6) LE_VZERO(q7) \
        LE_VZERO(q8) LE_VZERO(q9) LE_VZERO(q10) LE_VZERO(q11) \
        "cmp %[k], #2\n\t" \
        "blo 4f\n\t" \
        "pld [%[b], #64]\n\t" \
        "pld [%[b], #128]\n\t" \
        "vld1.32 {d0}, [%[x]]!\n\t" \
        "vld1.32 {d1}, [%[y]]!\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "cmp %[k], #4\n\t" \
        "blo 2f\n\t" \
        "1:\n\t" \
        "vmla.f32 q4, q2, d0[0]\n\t" \
        "vmla.f32 q8, q2, d1[0]\n\t" \
        "vmla.f32 q5, q3, d0[0]\n\t" \
        "vmla.f32 q9, q3, d1[0]\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "pld [%[b], #192]\n\t" \
        "vmla.f32 q6, q12, d0[0]\n\t" \
        "vmla.f32 q10, q12, d1[0]\n\t" \
        "vmla.f32 q7, q13, d0[0]\n\t" \
        "vmla.f32 q11, q13, d1[0]\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "vmla.f32 q4, q2, d0[1]\n\t" \
        "pld [%[x], #64]\n\t" \
        "vmla.f32 q8, q2, d1[1]\n\t" \
        "pld [%[y], #64]\n\t" \
        "vmla.f32 q5, q3, d0[1]\n\t" \
        "vmla.f32 q9, q3, d1[1]\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "pld [%[b], #192]\n\t" \
        "vmla.f32 q6, q12, d0[1]\n\t" \
        "vmla.f32 q10, q12, d1[1]\n\t" \
        "vmla.f32 q7, q13, d0[1]\n\t" \
        "vld1.32 {d0}, [%[x]]!\n\t" \
        "vmla.f32 q11, q13, d1[1]\n\t" \
        "vld1.32 {d1}, [%[y]]!\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "subs %[k], %[k], #2\n\t" \
        "cmp %[k], #4\n\t" \
        "bhs 1b\n\t" \
        "2:\n\t" \
        "vmla.f32 q4, q2, d0[0]\n\t" \
        "vmla.f32 q8, q2, d1[0]\n\t" \
        "vmla.f32 q5, q3, d0[0]\n\t" \
        "vmla.f32 q9, q3, d1[0]\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "vmla.f32 q6, q12, d0[0]\n\t" \
        "vmla.f32 q10, q12, d1[0]\n\t" \
        "vmla.f32 q7, q13, d0[0]\n\t" \
        "vmla.f32 q11, q13, d1[0]\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "vmla.f32 q4, q2, d0[1]\n\t" \
        "vmla.f32 q8, q2, d1[1]\n\t" \
        "vmla.f32 q5, q3, d0[1]\n\t" \
        "vmla.f32 q9, q3, d1[1]\n\t" \
        "vmla.f32 q6, q12, d0[1]\n\t" \
        "vmla.f32 q10, q12, d1[1]\n\t" \
        "vmla.f32 q7, q13, d0[1]\n\t" \
        "vmla.f32 q11, q13, d1[1]\n\t" \
        "subs %[k], %[k], #2\n\t" \
        "4:\n\t" \
        "cmp %[k], #0\n\t" \
        "beq 5f\n\t" \
        "vld1.32 {d0[0]}, [%[x]]!\n\t" \
        "vld1.32 {d1[0]}, [%[y]]!\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "vmla.f32 q4, q2, d0[0]\n\t" \
        "vmla.f32 q8, q2, d1[0]\n\t" \
        "vmla.f32 q5, q3, d0[0]\n\t" \
        "vmla.f32 q9, q3, d1[0]\n\t" \
        "vmla.f32 q6, q12, d0[0]\n\t" \
        "vmla.f32 q10, q12, d1[0]\n\t" \
        "vmla.f32 q7, q13, d0[0]\n\t" \
        "vmla.f32 q11, q13, d1[0]\n\t" \
        "5:\n\t" \
        store_asm \
        : [x] "+&r"(x), [y] "+&r"(y), \
          [u] "+&r"(u), [v] "+&r"(v), \
          [b] "+&r"(b), [k] "+&r"(rem_k) \
        : \
        : "cc", "memory", \
          "q0", "q1", "q2", "q3", "q4", "q5", "q6", "q7", \
          "q8", "q9", "q10", "q11", "q12", "q13"); \
    return b; \
}

LE_DEFINE_2X16_PANEL(le_sgemm_neon_2x16_zero_panel, LE_2X16_STORE_ZERO)
LE_DEFINE_2X16_PANEL(le_sgemm_neon_2x16_add_panel, LE_2X16_STORE_ADD)

/*
 * Candidate 1x16 NEON microkernel (handles m == 1 final conv and M=16, 64, 256 tail).
 */
#define LE_1X16_STORE_ZERO \
    "vst1.32 {d8-d11}, [%[u]]!\n\t" \
    "vst1.32 {d12-d15}, [%[u]]!\n\t"

#define LE_1X16_STORE_ADD \
    "vld1.32 {d4-d7}, [%[u]]\n\t" \
    "vadd.f32 q4, q4, q2\n\t" \
    "vadd.f32 q5, q5, q3\n\t" \
    "vst1.32 {d8-d11}, [%[u]]!\n\t" \
    "vld1.32 {d4-d7}, [%[u]]\n\t" \
    "vadd.f32 q6, q6, q2\n\t" \
    "vadd.f32 q7, q7, q3\n\t" \
    "vst1.32 {d12-d15}, [%[u]]!\n\t"

#define LE_DEFINE_1X16_PANEL(fn_name, store_asm) \
static inline const float *fn_name( \
    const float *a, const float *b, float *c, size_t k) \
{ \
    const float *x = a; \
    float *u = c; \
    size_t rem_k = k; \
    __asm__ volatile( \
        LE_VZERO(q4) LE_VZERO(q5) LE_VZERO(q6) LE_VZERO(q7) \
        "cmp %[k], #2\n\t" \
        "blo 4f\n\t" \
        "pld [%[b], #64]\n\t" \
        "pld [%[b], #128]\n\t" \
        "vld1.32 {d0}, [%[x]]!\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "cmp %[k], #4\n\t" \
        "blo 2f\n\t" \
        "1:\n\t" \
        "vmla.f32 q4, q2, d0[0]\n\t" \
        "vmla.f32 q5, q3, d0[0]\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "pld [%[b], #192]\n\t" \
        "vmla.f32 q6, q12, d0[0]\n\t" \
        "vmla.f32 q7, q13, d0[0]\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "vmla.f32 q4, q2, d0[1]\n\t" \
        "pld [%[x], #64]\n\t" \
        "vmla.f32 q5, q3, d0[1]\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "pld [%[b], #192]\n\t" \
        "vmla.f32 q6, q12, d0[1]\n\t" \
        "vmla.f32 q7, q13, d0[1]\n\t" \
        "vld1.32 {d0}, [%[x]]!\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "subs %[k], %[k], #2\n\t" \
        "cmp %[k], #4\n\t" \
        "bhs 1b\n\t" \
        "2:\n\t" \
        "vmla.f32 q4, q2, d0[0]\n\t" \
        "vmla.f32 q5, q3, d0[0]\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "vmla.f32 q6, q12, d0[0]\n\t" \
        "vmla.f32 q7, q13, d0[0]\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "vmla.f32 q4, q2, d0[1]\n\t" \
        "vmla.f32 q5, q3, d0[1]\n\t" \
        "vmla.f32 q6, q12, d0[1]\n\t" \
        "vmla.f32 q7, q13, d0[1]\n\t" \
        "subs %[k], %[k], #2\n\t" \
        "4:\n\t" \
        "cmp %[k], #0\n\t" \
        "beq 5f\n\t" \
        "vld1.32 {d0[0]}, [%[x]]!\n\t" \
        "vld1.32 {d4-d7}, [%[b]]!\n\t" \
        "vld1.32 {d24-d27}, [%[b]]!\n\t" \
        "vmla.f32 q4, q2, d0[0]\n\t" \
        "vmla.f32 q5, q3, d0[0]\n\t" \
        "vmla.f32 q6, q12, d0[0]\n\t" \
        "vmla.f32 q7, q13, d0[0]\n\t" \
        "5:\n\t" \
        store_asm \
        : [x] "+&r"(x), [u] "+&r"(u), [b] "+&r"(b), [k] "+&r"(rem_k) \
        : \
        : "cc", "memory", \
          "q0", "q2", "q3", "q4", "q5", "q6", "q7", "q12", "q13"); \
    return b; \
}

LE_DEFINE_1X16_PANEL(le_sgemm_neon_1x16_zero_panel, LE_1X16_STORE_ZERO)
LE_DEFINE_1X16_PANEL(le_sgemm_neon_1x16_add_panel, LE_1X16_STORE_ADD)

#endif /* defined(__arm__) && defined(__ARM_NEON) */

#ifdef __cplusplus
}
#endif

#endif /* LE_SYNTHESIS_SGEMM_MICROKERNEL_H */
