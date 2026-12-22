/*
 * LE456-B-Synthesis — L1-tiled, paired-tap 1-D FP32 NCHW Col2im wrapper for
 * ONNX Runtime (onnxruntime::math::Col2imNd<float, CPUMathUtil, 2>).
 *
 * Link with:
 *   -Wl,--wrap=_ZN11onnxruntime4math8Col2imNdIfNS_11CPUMathUtilELi2EEEvPKT_PKxS7_xxS7_S7_S7_S7_iPS3_PT0_
 *
 * Runtime controls (read once at startup, zero per-call getenv overhead):
 *   LE_COL_REFERENCE=1 : bypass to unmodified stock ORT Col2imNd
 *   LE_COL_MODE=control: run legacy control/engine/portable.c 1-D scatter
 *   LE_COL_MODE=tiled  : force general L1-tiled 1-D scatter
 *   LE_COL_STATS=1     : print active dispatch counts and compute time on exit
 *   LE_VERIFY_COL=1    : run built-in FP32 bit-exact parity self-test (when -DVALIDATE)
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "col2im_fast.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LE_COL_PARAM \
    const float *src, const int64_t *out, const int64_t *in, int64_t rows, \
    int64_t size, const int64_t *kernel, const int64_t *stride, \
    const int64_t *dilation, const int64_t *pad, int rank, float *dst, void *ctx
#define LE_COL_SEND \
    src, out, in, rows, size, kernel, stride, dilation, pad, rank, dst, ctx

#define LE_COL_SYM \
    "_ZN11onnxruntime4math8Col2imNdIfNS_11CPUMathUtilELi2EEEvPKT_PKxS7_xxS7_S7_S7_S7_iPS3_PT0_"

extern void le_col2im_original(LE_COL_PARAM) __asm__("__real_" LE_COL_SYM);
void le_col2im_candidate(LE_COL_PARAM) __asm__("__wrap_" LE_COL_SYM);

static int g_col_mode = LE_COL2IM_MODE_CANDIDATE;
static int g_col_stats_enabled = 0;

static uint32_t g_col_paired_calls = 0;
static uint32_t g_col_tiled_calls = 0;
static uint32_t g_col_control_calls = 0;
static uint32_t g_col_fallback_calls = 0;
static uint32_t g_col_elems_k = 0;
static uint32_t g_col_time_us = 0;

static int le_col_env_truthy(const char *name)
{
    const char *v = getenv(name);
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

void le_col2im_init_mode_from_env(void)
{
    g_col_stats_enabled = le_col_env_truthy("LE_COL_STATS");
    if (le_col_env_truthy("LE_COL_REFERENCE")) {
        g_col_mode = LE_COL2IM_MODE_REF;
        return;
    }
    const char *mode_env = getenv("LE_COL_MODE");
    if (mode_env && strcmp(mode_env, "control") == 0) {
        g_col_mode = LE_COL2IM_MODE_CONTROL;
    } else if (mode_env && strcmp(mode_env, "tiled") == 0) {
        g_col_mode = LE_COL2IM_MODE_TILED;
    } else if (mode_env && strcmp(mode_env, "ref") == 0) {
        g_col_mode = LE_COL2IM_MODE_REF;
    } else {
        g_col_mode = LE_COL2IM_MODE_CANDIDATE;
    }
}

#if defined(LE_COL2IM_HOST_TEST) || defined(LE_COL2IM_ENABLE_TEST_HOOKS)
void le_col2im_set_mode_for_test(int mode)
{
    g_col_mode = mode;
}

int le_col2im_get_mode_for_test(void)
{
    return g_col_mode;
}

void le_col2im_reset_stats_for_test(void)
{
    g_col_paired_calls = 0;
    g_col_tiled_calls = 0;
    g_col_control_calls = 0;
    g_col_fallback_calls = 0;
    g_col_elems_k = 0;
    g_col_time_us = 0;
}

void le_col2im_get_stats_for_test(size_t *paired_calls, size_t *tiled_calls,
                                  size_t *control_calls, size_t *fallback_calls)
{
    if (paired_calls) {
        *paired_calls = (size_t)g_col_paired_calls;
    }
    if (tiled_calls) {
        *tiled_calls = (size_t)g_col_tiled_calls;
    }
    if (control_calls) {
        *control_calls = (size_t)g_col_control_calls;
    }
    if (fallback_calls) {
        *fallback_calls = (size_t)g_col_fallback_calls;
    }
}
#endif

static uint64_t le_col_now_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

void le_col2im_candidate(LE_COL_PARAM)
{
    int path = LE_COL2IM_PATH_FALLBACK;
    if (rank == 1 && out && in && kernel && stride && dilation && pad) {
        path = le_col2im_select_path(g_col_mode, rank, src, dst, rows, size,
                                     *out, *in, *kernel, *stride, *dilation,
                                     *pad);
    }

    int record = g_col_stats_enabled;
    uint64_t t0 = record ? le_col_now_us() : 0;

    if (path == LE_COL2IM_PATH_FALLBACK) {
#if defined(LE_COL2IM_HOST_TEST) || defined(LE_COL2IM_ENABLE_TEST_HOOKS)
        __atomic_fetch_add(&g_col_fallback_calls, 1u, __ATOMIC_RELAXED);
#else
        if (record) {
            __atomic_fetch_add(&g_col_fallback_calls, 1u, __ATOMIC_RELAXED);
        }
#endif
        le_col2im_original(LE_COL_SEND);
    } else if (path == LE_COL2IM_PATH_PAIRED_L1) {
#if defined(LE_COL2IM_HOST_TEST) || defined(LE_COL2IM_ENABLE_TEST_HOOKS)
        __atomic_fetch_add(&g_col_paired_calls, 1u, __ATOMIC_RELAXED);
#else
        if (record) {
            __atomic_fetch_add(&g_col_paired_calls, 1u, __ATOMIC_RELAXED);
        }
#endif
        le_col2im_1d_paired_l1(src, dst, rows, (int)*out, (int)*in,
                               (int)*kernel, (int)*stride, *pad);
    } else if (path == LE_COL2IM_PATH_TILED) {
#if defined(LE_COL2IM_HOST_TEST) || defined(LE_COL2IM_ENABLE_TEST_HOOKS)
        __atomic_fetch_add(&g_col_tiled_calls, 1u, __ATOMIC_RELAXED);
#else
        if (record) {
            __atomic_fetch_add(&g_col_tiled_calls, 1u, __ATOMIC_RELAXED);
        }
#endif
        le_col2im_1d_tiled(src, dst, rows, (int)*out, (int)*in, (int)*kernel,
                           (int)*stride, *dilation, *pad);
    } else {
#if defined(LE_COL2IM_HOST_TEST) || defined(LE_COL2IM_ENABLE_TEST_HOOKS)
        __atomic_fetch_add(&g_col_control_calls, 1u, __ATOMIC_RELAXED);
#else
        if (record) {
            __atomic_fetch_add(&g_col_control_calls, 1u, __ATOMIC_RELAXED);
        }
#endif
        le_col2im_1d_control(src, dst, rows, size, (int)*out, (int)*in,
                             (int)*kernel, (int)*stride, *dilation, *pad);
    }

    if (record) {
        uint64_t dt = le_col_now_us() - t0;
        __atomic_fetch_add(&g_col_time_us, (uint32_t)dt, __ATOMIC_RELAXED);
        if (in && rows > 0 && *in > 0) {
            uint64_t elems = (uint64_t)rows * (uint64_t)(*in);
            __atomic_fetch_add(&g_col_elems_k, (uint32_t)(elems / 1000ULL),
                               __ATOMIC_RELAXED);
        }
    }
}

#if !defined(LE_COL2IM_HOST_TEST) && !defined(HOST_TEST)
#ifdef VALIDATE
static void le_col2im_trial(void);
#endif

__attribute__((constructor)) static void le_col2im_ctor(void)
{
    le_col2im_init_mode_from_env();
#ifdef VALIDATE
    if (le_col_env_truthy("LE_VERIFY_COL")) {
        le_col2im_trial();
        exit(0);
    }
#endif
}

__attribute__((destructor)) static void le_col2im_dtor(void)
{
    if (!g_col_stats_enabled) {
        return;
    }
    const char *m =
        (g_col_mode == LE_COL2IM_MODE_REF) ? "ref" :
        (g_col_mode == LE_COL2IM_MODE_CONTROL) ? "control" :
        (g_col_mode == LE_COL2IM_MODE_TILED) ? "tiled" : "candidate";
    fprintf(stderr,
            "COL2IM_STATS mode=%s paired=%u tiled=%u control=%u fallback=%u "
            "src_k_elems=%u time_ms=%.3f\n",
            m, g_col_paired_calls, g_col_tiled_calls, g_col_control_calls,
            g_col_fallback_calls, g_col_elems_k,
            (double)g_col_time_us / 1000.0);
}
#endif

#ifdef HOST_TEST
static int fallback_count;
void le_col2im_original(LE_COL_PARAM)
{
    (void)ctx;
    ++fallback_count;
    if (rank != 1) {
        return;
    }
    memset(dst, 0, (size_t)size * sizeof(float));
    for (int64_t r = 0; r < rows; ++r) {
        for (int64_t i = 0; i < *in; ++i) {
            int64_t pos = (r % *kernel) * *dilation + i * *stride - *pad;
            if (pos >= 0 && pos < *out) {
                dst[(r / *kernel) * *out + pos] += src[r * *in + i];
            }
        }
    }
}
#endif

#if defined(HOST_TEST) || defined(VALIDATE)
#include <assert.h>
static void le_col2im_trial(void)
{
    static float x[8192], y[65536], z[65536];
    int count = 0;
    int saved_mode = g_col_mode;
    g_col_mode = LE_COL2IM_MODE_CANDIDATE;
    srand(659);
    for (int i = 0; i < 8192; ++i) {
        x[i] = (float)rand() / (float)RAND_MAX - 0.5f;
    }
    for (int j = 0; j < 5000; ++j) {
        int64_t w = 1 + rand() % 64;
        int64_t k = 1 + rand() % 19;
        int64_t s = 1 + rand() % 11;
        int64_t d = 1 + rand() % 7;
        int64_t pads[2] = {rand() % 21, rand() % 21};
        int64_t len = (w - 1) * s + (k - 1) * d + 1 - pads[0] - pads[1] + rand() % s;
        if (len <= 0) {
            continue;
        }
        int64_t channels = 1 + rand() % 5;
        int64_t rows = channels * k;
        int64_t size = len * channels;
        y[size] = z[size] = 123.0f;
        le_col2im_original(x, &len, &w, rows, size, &k, &s, &d, pads, 1, y, NULL);
        le_col2im_candidate(x, &len, &w, rows, size, &k, &s, &d, pads, 1, z, NULL);
        if (memcmp(y, z, (size_t)(size + 1) * sizeof(float)) != 0 || z[size] != 123.0f) {
            abort();
        }
        ++count;
    }
#ifdef HOST_TEST
    int64_t one = 1, zero = 0;
    int before = fallback_count;
    le_col2im_candidate(x, &one, &one, 1, 1, &one, &one, &one, &zero, 2, z, NULL);
    assert(fallback_count == before + 1 && before == count);
    assert(!le_col2im_eligible(1, INT64_MAX, 1, 1, 1, 1, 1, 1, 0));
#endif
    g_col_mode = saved_mode;
    printf("general FP32 Col2im exact cases=%d\n", count);
}

#ifdef HOST_TEST
int main(void)
{
    le_col2im_init_mode_from_env();
    le_col2im_trial();
    return 0;
}
#endif
#endif
