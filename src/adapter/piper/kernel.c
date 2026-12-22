/*
 * LE456-B-Synthesis — Software-pipelined, prefetched ARMv7 NEON FP32 SGEMM
 * wrapper for ONNX Runtime MLAS (MlasSgemmKernelZero / MlasSgemmKernelAdd).
 *
 * Link with:
 *   -Wl,--wrap=MlasSgemmKernelZero -Wl,--wrap=MlasSgemmKernelAdd
 *
 * Runtime controls (read once at startup, zero per-call getenv overhead):
 *   LE_KREF=1        : bypass to unmodified __real_MlasSgemmKernelZero/Add
 *   LE_KMODE=control : run legacy unpipelined 3x16 kernel (control/engine/kernel.c)
 *   LE_KTEST=1       : run built-in FP32 bit-exact parity self-test and exit
 */
#include "sgemm_microkernel.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern size_t __real_MlasSgemmKernelZero(LE_SGEMM_PARAM);
extern size_t __real_MlasSgemmKernelAdd(LE_SGEMM_PARAM);

size_t __wrap_MlasSgemmKernelZero(LE_SGEMM_PARAM);
size_t __wrap_MlasSgemmKernelAdd(LE_SGEMM_PARAM);

static int g_sgemm_mode = LE_SGEMM_MODE_CANDIDATE;
static int g_kstats_enabled = 0;
static uint32_t g_kstats_fast3 = 0;
static uint32_t g_kstats_fast2 = 0;
static uint32_t g_kstats_fast1 = 0;
static uint32_t g_kstats_ctrl = 0;
static uint32_t g_kstats_fb = 0;

#if defined(LE_SGEMM_HOST_TEST) || defined(LE_SGEMM_ENABLE_TEST_HOOKS)
static size_t g_fast_calls = 0;
static size_t g_fallback_calls = 0;

void le_sgemm_set_mode_for_test(int mode)
{
    g_sgemm_mode = mode;
}

int le_sgemm_get_mode_for_test(void)
{
    return g_sgemm_mode;
}

void le_sgemm_reset_stats_for_test(void)
{
    g_fast_calls = 0;
    g_fallback_calls = 0;
}

void le_sgemm_get_stats_for_test(size_t *fast_calls, size_t *fallback_calls)
{
    if (fast_calls) {
        *fast_calls = g_fast_calls;
    }
    if (fallback_calls) {
        *fallback_calls = g_fallback_calls;
    }
}
#endif

static int le_env_truthy(const char *name)
{
    const char *v = getenv(name);
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

void le_sgemm_init_mode_from_env(void)
{
    g_kstats_enabled = le_env_truthy("LE_KSTATS");
    if (le_env_truthy("LE_KREF")) {
        g_sgemm_mode = LE_SGEMM_MODE_REF;
    } else {
        const char *mode_env = getenv("LE_KMODE");
        if (mode_env && strcmp(mode_env, "control") == 0) {
            g_sgemm_mode = LE_SGEMM_MODE_CONTROL;
        } else if (mode_env && strcmp(mode_env, "ref") == 0) {
            g_sgemm_mode = LE_SGEMM_MODE_REF;
        } else {
            g_sgemm_mode = LE_SGEMM_MODE_CANDIDATE;
        }
    }
}

static size_t le_sgemm_tile(int add, LE_SGEMM_PARAM)
{
    le_sgemm_kernel_fn orig =
        add ? __real_MlasSgemmKernelAdd : __real_MlasSgemmKernelZero;
    size_t rows = le_sgemm_select_fast_rows(g_sgemm_mode, a, b, c, k, m, n, alpha);
    if (rows == 0) {
#if defined(LE_SGEMM_HOST_TEST) || defined(LE_SGEMM_ENABLE_TEST_HOOKS)
        ++g_fallback_calls;
#endif
        if (g_kstats_enabled) {
            __atomic_fetch_add(&g_kstats_fb, 1u, __ATOMIC_RELAXED);
        }
        return orig(LE_SGEMM_ARGS);
    }

#if defined(LE_SGEMM_HOST_TEST) || defined(LE_SGEMM_ENABLE_TEST_HOOKS)
    ++g_fast_calls;
#endif

    if (g_sgemm_mode == LE_SGEMM_MODE_CONTROL) {
        if (g_kstats_enabled) {
            __atomic_fetch_add(&g_kstats_ctrl, 1u, __ATOMIC_RELAXED);
        }
        if (add) {
            for (; n >= 16; n -= 16, c += 16) {
#if defined(__arm__) && defined(__ARM_NEON)
                b = le_sgemm_neon_control_3x16_add_panel(a, b, c, k, lda, ldc);
#else
                b = le_sgemm_portable_panel16(1, 3, a, b, c, k, lda, ldc);
#endif
            }
        } else {
            for (; n >= 16; n -= 16, c += 16) {
#if defined(__arm__) && defined(__ARM_NEON)
                b = le_sgemm_neon_control_3x16_zero_panel(a, b, c, k, lda, ldc);
#else
                b = le_sgemm_portable_panel16(0, 3, a, b, c, k, lda, ldc);
#endif
            }
        }
        if (n > 0) {
            le_sgemm_run_fallback(orig, a, b, c, k, 3, n, lda, ldc, alpha);
        }
        return 3;
    }

    if (rows == 3) {
        if (g_kstats_enabled) {
            __atomic_fetch_add(&g_kstats_fast3, 1u, __ATOMIC_RELAXED);
        }
        if (add) {
            for (; n >= 16; n -= 16, c += 16) {
#if defined(__arm__) && defined(__ARM_NEON)
                b = le_sgemm_neon_3x16_add_panel(a, b, c, k, lda, ldc);
#else
                b = le_sgemm_portable_panel16(1, 3, a, b, c, k, lda, ldc);
#endif
            }
        } else {
            for (; n >= 16; n -= 16, c += 16) {
#if defined(__arm__) && defined(__ARM_NEON)
                b = le_sgemm_neon_3x16_zero_panel(a, b, c, k, lda, ldc);
#else
                b = le_sgemm_portable_panel16(0, 3, a, b, c, k, lda, ldc);
#endif
            }
        }
    } else if (rows == 2) {
        if (g_kstats_enabled) {
            __atomic_fetch_add(&g_kstats_fast2, 1u, __ATOMIC_RELAXED);
        }
        if (add) {
            for (; n >= 16; n -= 16, c += 16) {
#if defined(__arm__) && defined(__ARM_NEON)
                b = le_sgemm_neon_2x16_add_panel(a, b, c, k, lda, ldc);
#else
                b = le_sgemm_portable_panel16(1, 2, a, b, c, k, lda, ldc);
#endif
            }
        } else {
            for (; n >= 16; n -= 16, c += 16) {
#if defined(__arm__) && defined(__ARM_NEON)
                b = le_sgemm_neon_2x16_zero_panel(a, b, c, k, lda, ldc);
#else
                b = le_sgemm_portable_panel16(0, 2, a, b, c, k, lda, ldc);
#endif
            }
        }
    } else {
        if (g_kstats_enabled) {
            __atomic_fetch_add(&g_kstats_fast1, 1u, __ATOMIC_RELAXED);
        }
        if (add) {
            for (; n >= 16; n -= 16, c += 16) {
#if defined(__arm__) && defined(__ARM_NEON)
                b = le_sgemm_neon_1x16_add_panel(a, b, c, k);
#else
                b = le_sgemm_portable_panel16(1, 1, a, b, c, k, lda, ldc);
#endif
            }
        } else {
            for (; n >= 16; n -= 16, c += 16) {
#if defined(__arm__) && defined(__ARM_NEON)
                b = le_sgemm_neon_1x16_zero_panel(a, b, c, k);
#else
                b = le_sgemm_portable_panel16(0, 1, a, b, c, k, lda, ldc);
#endif
            }
        }
    }

    if (n > 0) {
        le_sgemm_run_fallback(orig, a, b, c, k, rows, n, lda, ldc, alpha);
    }
    return rows;
}

size_t __wrap_MlasSgemmKernelZero(LE_SGEMM_PARAM)
{
    return le_sgemm_tile(0, LE_SGEMM_ARGS);
}

size_t __wrap_MlasSgemmKernelAdd(LE_SGEMM_PARAM)
{
    return le_sgemm_tile(1, LE_SGEMM_ARGS);
}

#if !defined(LE_SGEMM_HOST_TEST)
static void le_sgemm_run_all(le_sgemm_kernel_fn f, LE_SGEMM_PARAM)
{
    while (m > 0) {
        size_t r = f(LE_SGEMM_ARGS);
        if (r == 0 || r > m) {
            abort();
        }
        a += r * lda;
        c += r * ldc;
        m -= r;
    }
}

__attribute__((constructor)) static void le_sgemm_init_and_verify(void)
{
    le_sgemm_init_mode_from_env();

    if (!le_env_truthy("LE_KTEST")) {
        return;
    }

    static float A[16 * 260];
    static float B[128 * 260];
    static float C[16 * 132];
    static float D[16 * 132];
    srand(659);
    for (int i = 0; i < 16 * 260; ++i) {
        A[i] = (float)rand() / (float)RAND_MAX - 0.5f;
    }
    for (int i = 0; i < 128 * 260; ++i) {
        B[i] = (float)rand() / (float)RAND_MAX - 0.5f;
    }

    int tries = 0;
    int odd_k_tries = 0;
    int small_m_tries = 0;
    int saved_mode = g_sgemm_mode;
    for (int t = 0; t < 2000; ++t) {
        size_t m = 1u + (size_t)(rand() % 16);
        size_t n = 1u + (size_t)(rand() % 128);
        size_t k = 1u + (size_t)(rand() % 257);
        size_t lda = k + 3u;
        size_t ldc = n + 3u;
        float alpha = (t % 9) ? 1.0f : -0.25f;
        for (int j = 0; j < 16 * 132; ++j) {
            C[j] = D[j] = (float)(j % 17) * 0.03125f;
        }
        le_sgemm_kernel_fn f =
            (t % 2) ? __wrap_MlasSgemmKernelAdd : __wrap_MlasSgemmKernelZero;
        g_sgemm_mode = LE_SGEMM_MODE_REF;
        le_sgemm_run_all(f, A, B, C, k, m, n, lda, ldc, alpha);
        g_sgemm_mode = LE_SGEMM_MODE_CANDIDATE;
        le_sgemm_run_all(f, A, B, D, k, m, n, lda, ldc, alpha);
        if (memcmp(C, D, sizeof(C)) != 0) {
            fprintf(stderr, "mismatch case=%d m=%zu n=%zu k=%zu alpha=%g\n",
                    t, m, n, k, (double)alpha);
            exit(45);
        }
        if (n >= 16u && alpha == 1.0f) {
            ++tries;
            if ((k & 1u) != 0u) {
                ++odd_k_tries;
            }
            if (m < 3u) {
                ++small_m_tries;
            }
        }
    }
    g_sgemm_mode = saved_mode;
    printf("FP32 parity 2000 cases, optimized=%d odd_k=%d small_m=%d\n",
           tries, odd_k_tries, small_m_tries);
    exit(tries < 1400 || odd_k_tries < 600 || small_m_tries < 80 ? 46 : 0);
}

__attribute__((destructor)) static void le_sgemm_print_stats(void)
{
    if (!g_kstats_enabled) {
        return;
    }
    const char *m =
        (g_sgemm_mode == LE_SGEMM_MODE_REF) ? "ref" :
        (g_sgemm_mode == LE_SGEMM_MODE_CONTROL) ? "control" : "candidate";
    fprintf(stderr,
            "SGEMM_STATS mode=%s fast3=%u fast2=%u fast1=%u control=%u fallback=%u\n",
            m, g_kstats_fast3, g_kstats_fast2, g_kstats_fast1,
            g_kstats_ctrl, g_kstats_fb);
}
#endif
