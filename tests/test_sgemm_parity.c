/*
 * Deterministic host & ARMv7/QEMU bit-exact FP32 parity, fallback, guard-page,
 * and Piper VITS shape-coverage tests for candidate/engine/kernel.c.
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "sgemm_microkernel.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Compile with -ffp-contract=off to preserve exact non-fused FP32 rounding. */

extern size_t __wrap_MlasSgemmKernelZero(LE_SGEMM_PARAM);
extern size_t __wrap_MlasSgemmKernelAdd(LE_SGEMM_PARAM);
size_t __real_MlasSgemmKernelZero(LE_SGEMM_PARAM);
size_t __real_MlasSgemmKernelAdd(LE_SGEMM_PARAM);

static size_t g_real_calls = 0;

/*
 * Exact reference model of stock ARMv7 ORT MLAS MlasSgemmKernelZero / Add:
 * - Processes 2 rows when m >= 2, else 1 row (matching SgemmKernelNeon.S).
 * - Consumes MLAS 16-column packed B panels (stride 16 floats per K step;
 *   final partial n < 16 panel also stored in 16-float strips).
 * - Non-fused IEEE-754 FP32 multiply-add in exact k = 0..K-1 order.
 */
static size_t real_mlas_sgemm(int add, LE_SGEMM_PARAM)
{
    ++g_real_calls;
    if (!a || !b || !c || m == 0) {
        return 0;
    }
    size_t rows = (m >= 2) ? 2 : 1;
    if (n == 0) {
        return rows;
    }
    const float *bp_base = b;
    for (size_t col = 0; col < n; col += 16) {
        size_t chunk = (n - col >= 16) ? 16 : (n - col);
        for (size_t r = 0; r < rows; ++r) {
            float acc[16];
            for (size_t j = 0; j < chunk; ++j) {
                acc[j] = 0.0f;
            }
            for (size_t p = 0; p < k; ++p) {
                float av = a[r * lda + p];
                const float *bp = bp_base + p * 16;
                for (size_t j = 0; j < chunk; ++j) {
                    float prod = av * bp[j];
                    acc[j] = acc[j] + prod;
                }
            }
            float *cr = c + r * ldc + col;
            for (size_t j = 0; j < chunk; ++j) {
                float scaled = (alpha == 1.0f) ? acc[j] : (acc[j] * alpha);
                cr[j] = add ? (scaled + cr[j]) : scaled;
            }
        }
        bp_base += k * 16;
    }
    return rows;
}

size_t __real_MlasSgemmKernelZero(LE_SGEMM_PARAM)
{
    return real_mlas_sgemm(0, LE_SGEMM_ARGS);
}

size_t __real_MlasSgemmKernelAdd(LE_SGEMM_PARAM)
{
    return real_mlas_sgemm(1, LE_SGEMM_ARGS);
}

static uint32_t rng_state = 659u;

static uint32_t xorshift32(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static float rand_unit_f32(void)
{
    return ((float)(xorshift32() & 0xFFFFu) / 65535.0f) - 0.5f;
}

static void run_driver(le_sgemm_kernel_fn fn, const float *a, const float *b,
                       float *c, size_t k, size_t m, size_t n, size_t lda,
                       size_t ldc, float alpha)
{
    while (m > 0) {
        size_t r = fn(a, b, c, k, m, n, lda, ldc, alpha);
        assert(r > 0 && r <= m);
        a += r * lda;
        c += r * ldc;
        m -= r;
    }
}

static void check_case(int add, const float *a, const float *b, size_t k,
                       size_t m, size_t n, size_t lda, size_t ldc, float alpha,
                       float *c_ref, float *c_ctrl, float *c_cand,
                       size_t c_len, const char *label)
{
    for (size_t i = 0; i < c_len; ++i) {
        float init = (float)((i % 29u) + 1u) * 0.03125f - 0.25f;
        c_ref[i] = init;
        c_ctrl[i] = init;
        c_cand[i] = init;
    }
    le_sgemm_kernel_fn fn =
        add ? __wrap_MlasSgemmKernelAdd : __wrap_MlasSgemmKernelZero;

    le_sgemm_set_mode_for_test(LE_SGEMM_MODE_REF);
    run_driver(fn, a, b, c_ref, k, m, n, lda, ldc, alpha);

    le_sgemm_set_mode_for_test(LE_SGEMM_MODE_CONTROL);
    run_driver(fn, a, b, c_ctrl, k, m, n, lda, ldc, alpha);

    le_sgemm_set_mode_for_test(LE_SGEMM_MODE_CANDIDATE);
    run_driver(fn, a, b, c_cand, k, m, n, lda, ldc, alpha);

    if (memcmp(c_ref, c_ctrl, c_len * sizeof(float)) != 0) {
        fprintf(stderr, "FAIL control mismatch (%s): add=%d m=%zu n=%zu k=%zu alpha=%g\n",
                label, add, m, n, k, (double)alpha);
        exit(1);
    }
    if (memcmp(c_ref, c_cand, c_len * sizeof(float)) != 0) {
        fprintf(stderr, "FAIL candidate mismatch (%s): add=%d m=%zu n=%zu k=%zu alpha=%g\n",
                label, add, m, n, k, (double)alpha);
        for (size_t i = 0; i < c_len; ++i) {
            if (memcmp(&c_ref[i], &c_cand[i], sizeof(float)) != 0) {
                fprintf(stderr, "  first diff idx=%zu ref=%.9g cand=%.9g\n",
                        i, (double)c_ref[i], (double)c_cand[i]);
                break;
            }
        }
        exit(2);
    }
}

static void test_exhaustive_edges(void)
{
    static const size_t ms[] = {1, 2, 3, 4, 5, 6, 7, 15, 16, 17};
    static const size_t ks[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 31, 32, 33};
    static const size_t ns[] = {1, 3, 7, 8, 15, 16, 17, 23, 31, 32, 33, 48};

    const size_t max_m = 17, max_k = 36, max_n = 52;
    const size_t panels = (max_n + 15) / 16;
    float *a = (float *)malloc(max_m * max_k * sizeof(float));
    float *b = (float *)malloc(panels * 16 * max_k * sizeof(float));
    size_t c_len = (max_m + 2) * (max_n + 4);
    float *c_ref = (float *)malloc(c_len * sizeof(float));
    float *c_ctrl = (float *)malloc(c_len * sizeof(float));
    float *c_cand = (float *)malloc(c_len * sizeof(float));
    assert(a && b && c_ref && c_ctrl && c_cand);

    for (size_t i = 0; i < max_m * max_k; ++i) {
        a[i] = rand_unit_f32();
    }
    for (size_t i = 0; i < panels * 16 * max_k; ++i) {
        b[i] = rand_unit_f32();
    }

    size_t total = 0;
    for (size_t im = 0; im < sizeof(ms) / sizeof(ms[0]); ++im) {
        for (size_t ik = 0; ik < sizeof(ks) / sizeof(ks[0]); ++ik) {
            for (size_t in = 0; in < sizeof(ns) / sizeof(ns[0]); ++in) {
                size_t m = ms[im], k = ks[ik], n = ns[in];
                size_t lda = k + 3;
                size_t ldc = n + 3;
                check_case(0, a, b, k, m, n, lda, ldc, 1.0f,
                           c_ref, c_ctrl, c_cand, c_len, "edge-zero");
                check_case(1, a, b, k, m, n, lda, ldc, 1.0f,
                           c_ref, c_ctrl, c_cand, c_len, "edge-add");
                total += 2;
            }
        }
    }

    free(a);
    free(b);
    free(c_ref);
    free(c_ctrl);
    free(c_cand);
    printf("PASS exhaustive edge cases=%zu (bit-exact FP32)\n", total);
}

static void test_piper_vits_shapes(void)
{
    struct shape {
        const char *name;
        size_t m, k, n;
    };
    static const struct shape shapes[] = {
        {"enc_attn_qkv",     192, 192,  74},
        {"enc_ffn_up",       384, 192,  74},
        {"enc_wavenet_k3",   192, 576,  74},
        {"flow_conv_pre",    256, 192, 167},
        {"dec_up0_ct",       128, 256,  78},
        {"dec_s0_k3",        128, 384, 128},
        {"dec_s0_k7",        128, 896,  64},
        {"dec_up1_ct",        64, 128, 256},
        {"dec_s1_k3",         64, 192, 256},
        {"dec_s1_k7",         64, 448, 192},
        {"dec_up2_ct",        32,  64, 256},
        {"dec_s2_k3",         32,  96, 256},
        {"dec_s2_k7",         32, 224, 256},
        {"dec_up3_ct",        16,  32, 256},
        {"dec_s3_k3",         16,  48, 256},
        {"dec_s3_k7",         16, 112, 256},
        {"dec_final_m1",       1, 112, 256},
        {"dec_final_m1_oddk",  1, 113, 256},
    };

    size_t ctrl_fast_total = 0, ctrl_fb_total = 0;
    size_t cand_fast_total = 0, cand_fb_total = 0;

    for (size_t s = 0; s < sizeof(shapes) / sizeof(shapes[0]); ++s) {
        size_t m = shapes[s].m, k = shapes[s].k, n = shapes[s].n;
        size_t lda = k;
        size_t ldc = n;
        size_t panels = (n + 15) / 16;
        float *a = (float *)malloc(m * lda * sizeof(float));
        float *b = (float *)malloc(panels * 16 * k * sizeof(float));
        size_t c_len = m * ldc + 16;
        float *c_ref = (float *)malloc(c_len * sizeof(float));
        float *c_ctrl = (float *)malloc(c_len * sizeof(float));
        float *c_cand = (float *)malloc(c_len * sizeof(float));
        assert(a && b && c_ref && c_ctrl && c_cand);

        for (size_t i = 0; i < m * lda; ++i) {
            a[i] = rand_unit_f32();
        }
        for (size_t i = 0; i < panels * 16 * k; ++i) {
            b[i] = rand_unit_f32();
        }

        for (int add = 0; add <= 1; ++add) {
            le_sgemm_kernel_fn fn =
                add ? __wrap_MlasSgemmKernelAdd : __wrap_MlasSgemmKernelZero;

            for (size_t i = 0; i < c_len; ++i) {
                float init = (float)(i % 13u) * 0.0625f;
                c_ref[i] = c_ctrl[i] = c_cand[i] = init;
            }

            le_sgemm_set_mode_for_test(LE_SGEMM_MODE_REF);
            run_driver(fn, a, b, c_ref, k, m, n, lda, ldc, 1.0f);

            le_sgemm_reset_stats_for_test();
            le_sgemm_set_mode_for_test(LE_SGEMM_MODE_CONTROL);
            run_driver(fn, a, b, c_ctrl, k, m, n, lda, ldc, 1.0f);
            size_t fc = 0, fb = 0;
            le_sgemm_get_stats_for_test(&fc, &fb);
            ctrl_fast_total += fc;
            ctrl_fb_total += fb;

            le_sgemm_reset_stats_for_test();
            le_sgemm_set_mode_for_test(LE_SGEMM_MODE_CANDIDATE);
            run_driver(fn, a, b, c_cand, k, m, n, lda, ldc, 1.0f);
            le_sgemm_get_stats_for_test(&fc, &fb);
            cand_fast_total += fc;
            cand_fb_total += fb;

            assert(memcmp(c_ref, c_ctrl, c_len * sizeof(float)) == 0);
            assert(memcmp(c_ref, c_cand, c_len * sizeof(float)) == 0);
        }

        free(a);
        free(b);
        free(c_ref);
        free(c_ctrl);
        free(c_cand);
    }

    assert(cand_fb_total == 0);
    assert(ctrl_fb_total > 0);
    printf("PASS Piper VITS shape sweep=%zu shapes (ctrl fast=%zu fallback=%zu; cand fast=%zu fallback=%zu)\n",
           sizeof(shapes) / sizeof(shapes[0]),
           ctrl_fast_total, ctrl_fb_total, cand_fast_total, cand_fb_total);
}

static void test_random_seeded_2000(void)
{
    static float A[16 * 260];
    static float B[8 * 16 * 260];
    static float C_ref[16 * 132];
    static float C_ctrl[16 * 132];
    static float C_cand[16 * 132];

    rng_state = 659u;
    for (size_t i = 0; i < sizeof(A) / sizeof(A[0]); ++i) {
        A[i] = rand_unit_f32();
    }
    for (size_t i = 0; i < sizeof(B) / sizeof(B[0]); ++i) {
        B[i] = rand_unit_f32();
    }

    size_t fast_cases = 0, odd_k_cases = 0, small_m_cases = 0, alpha_fb = 0;
    for (int t = 0; t < 2000; ++t) {
        size_t m = 1u + (size_t)(xorshift32() % 16u);
        size_t n = 1u + (size_t)(xorshift32() % 128u);
        size_t k = 1u + (size_t)(xorshift32() % 257u);
        size_t lda = k + 3u;
        size_t ldc = n + 3u;
        float alpha = (t % 9) ? 1.0f : ((t % 18 == 0) ? 0.0f : -0.25f);
        int add = t & 1;

        check_case(add, A, B, k, m, n, lda, ldc, alpha,
                   C_ref, C_ctrl, C_cand, 16 * 132, "seeded-2000");

        if (alpha != 1.0f) {
            ++alpha_fb;
        } else if (n >= 16u) {
            ++fast_cases;
            if ((k & 1u) != 0u) {
                ++odd_k_cases;
            }
            if (m < 3u) {
                ++small_m_cases;
            }
        }
    }
    assert(fast_cases > 1400 && odd_k_cases > 600 && small_m_cases > 80 && alpha_fb > 150);
    printf("PASS seeded 2000 cases (fast=%zu odd_k=%zu small_m=%zu alpha_fallback=%zu)\n",
           fast_cases, odd_k_cases, small_m_cases, alpha_fb);
}

/*
 * Place exact end of A and packed B flush against a PROT_NONE guard page to
 * prove the peel-last-2K NEON/portable loops perform zero out-of-bounds reads.
 */
static void test_guard_page_no_overread(void)
{
    long pg_raw = sysconf(_SC_PAGESIZE);
    assert(pg_raw > 0);
    size_t pg = (size_t)pg_raw;

    char *a_map = (char *)mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *b_map = (char *)mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(a_map != MAP_FAILED && b_map != MAP_FAILED);
    assert(mprotect(a_map + pg, pg, PROT_NONE) == 0);
    assert(mprotect(b_map + pg, pg, PROT_NONE) == 0);

    static const size_t ks[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 32, 33};
    float c_ref[3 * 16];
    float c_cand[3 * 16];

    size_t checks = 0;
    for (size_t m = 1; m <= 3; ++m) {
        for (size_t ik = 0; ik < sizeof(ks) / sizeof(ks[0]); ++ik) {
            size_t k = ks[ik];
            size_t a_bytes = m * k * sizeof(float);
            size_t b_bytes = 16 * k * sizeof(float);
            assert(a_bytes <= pg && b_bytes <= pg);

            float *a_ptr = (float *)(void *)(a_map + pg - a_bytes);
            float *b_ptr = (float *)(void *)(b_map + pg - b_bytes);
            for (size_t i = 0; i < m * k; ++i) {
                a_ptr[i] = rand_unit_f32();
            }
            for (size_t i = 0; i < 16 * k; ++i) {
                b_ptr[i] = rand_unit_f32();
            }

            for (int add = 0; add <= 1; ++add) {
                for (size_t i = 0; i < 3 * 16; ++i) {
                    c_ref[i] = c_cand[i] = (float)(i % 11u) * 0.125f;
                }
                le_sgemm_kernel_fn fn =
                    add ? __wrap_MlasSgemmKernelAdd : __wrap_MlasSgemmKernelZero;
                le_sgemm_set_mode_for_test(LE_SGEMM_MODE_REF);
                run_driver(fn, a_ptr, b_ptr, c_ref, k, m, 16, k, 16, 1.0f);
                le_sgemm_set_mode_for_test(LE_SGEMM_MODE_CANDIDATE);
                run_driver(fn, a_ptr, b_ptr, c_cand, k, m, 16, k, 16, 1.0f);
                assert(memcmp(c_ref, c_cand, sizeof(c_ref)) == 0);
                ++checks;
            }
        }
    }

    assert(munmap(a_map, 2 * pg) == 0);
    assert(munmap(b_map, 2 * pg) == 0);
    printf("PASS guard-page zero-overread checks=%zu\n", checks);
}

static void test_special_ieee754_and_fallbacks(void)
{
    float a[3 * 5] = {
        -0.0f,  0.0f,  1e-6f, -1e6f,  0.5f,
         0.0f, -0.0f, -1e-6f,  1e6f, -0.5f,
         1e-20f, -1e-20f, 3.1415927f, -2.7182817f, 0.0f
    };
    float b[5 * 16];
    for (size_t i = 0; i < 5 * 16; ++i) {
        b[i] = (i % 5 == 0) ? -0.0f : ((i % 3 == 0) ? 1e-5f : -0.125f * (float)(i % 7));
    }
    float c_ref[3 * 16], c_ctrl[3 * 16], c_cand[3 * 16];
    check_case(0, a, b, 5, 3, 16, 5, 16, 1.0f, c_ref, c_ctrl, c_cand, 48, "ieee-zero");
    check_case(1, a, b, 5, 3, 16, 5, 16, 1.0f, c_ref, c_ctrl, c_cand, 48, "ieee-add");

    /* Verify env-variable mode routing. */
    unsetenv("LE_KREF");
    unsetenv("LE_KMODE");
    le_sgemm_init_mode_from_env();
    assert(le_sgemm_get_mode_for_test() == LE_SGEMM_MODE_CANDIDATE);

    setenv("LE_KREF", "0", 1);
    le_sgemm_init_mode_from_env();
    assert(le_sgemm_get_mode_for_test() == LE_SGEMM_MODE_CANDIDATE);

    setenv("LE_KREF", "1", 1);
    le_sgemm_init_mode_from_env();
    assert(le_sgemm_get_mode_for_test() == LE_SGEMM_MODE_REF);

    le_sgemm_reset_stats_for_test();
    size_t real_before = g_real_calls;
    run_driver(__wrap_MlasSgemmKernelZero, a, b, c_cand, 5, 3, 16, 5, 16, 1.0f);
    size_t fc = 0, fb = 0;
    le_sgemm_get_stats_for_test(&fc, &fb);
    assert(fc == 0 && fb == 2 && g_real_calls == real_before + 2);

    unsetenv("LE_KREF");
    setenv("LE_KMODE", "control", 1);
    le_sgemm_init_mode_from_env();
    assert(le_sgemm_get_mode_for_test() == LE_SGEMM_MODE_CONTROL);

    /* Odd k=5 in control mode must fall back unmodified. */
    le_sgemm_reset_stats_for_test();
    run_driver(__wrap_MlasSgemmKernelZero, a, b, c_cand, 5, 3, 16, 5, 16, 1.0f);
    le_sgemm_get_stats_for_test(&fc, &fb);
    assert(fc == 0 && fb == 2);

    /* Unsupported shapes in candidate mode must fall back unmodified. */
    unsetenv("LE_KMODE");
    le_sgemm_init_mode_from_env();
    assert(le_sgemm_get_mode_for_test() == LE_SGEMM_MODE_CANDIDATE);

    le_sgemm_reset_stats_for_test();
    /* alpha != 1.0f */
    run_driver(__wrap_MlasSgemmKernelZero, a, b, c_cand, 5, 3, 16, 5, 16, 0.5f);
    /* n < 16 */
    run_driver(__wrap_MlasSgemmKernelZero, a, b, c_cand, 5, 3, 15, 5, 16, 1.0f);
    /* k == 0 */
    run_driver(__wrap_MlasSgemmKernelZero, a, b, c_cand, 0, 3, 16, 5, 16, 1.0f);
    /* m == 0 and null pointers */
    assert(__wrap_MlasSgemmKernelZero(a, b, c_cand, 5, 0, 16, 5, 16, 1.0f) == 0);
    assert(__wrap_MlasSgemmKernelZero(NULL, b, c_cand, 5, 3, 16, 5, 16, 1.0f) == 0);
    le_sgemm_get_stats_for_test(&fc, &fb);
    assert(fc == 0 && fb == 8);

    printf("PASS IEEE-754 special values, env toggles, and unmodified fallback checks\n");
}

int main(void)
{
    test_exhaustive_edges();
    test_piper_vits_shapes();
    test_random_seeded_2000();
    test_guard_page_no_overread();
    test_special_ieee754_and_fallbacks();
    printf("ALL SGEMM PARITY TESTS PASSED\n");
    return 0;
}
