/*
 * Private synthesis helper header: L1-tiled, paired-tap 1-D FP32 NCHW Col2im
 * optimization for ONNX Runtime ConvTranspose1d (Col2imNd).
 *
 * Scope: LE456-B-Synthesis isolated engine optimization.
 * - Tensor-shape eligibility only (no model names, voice metadata, or fixed hops).
 * - Preserves 100% bit-exact IEEE-754 FP32 parity (memcmp == 0, including -0.0f)
 *   with stock ONNX Runtime Col2imNd and control/engine/portable.c when compiled
 *   with -ffp-contract=off.
 * - Zero heap allocations (bounded stack/register footprint).
 * - Unsupported ranks/shapes and LE_COL_REFERENCE=1 fall back unmodified.
 */
#ifndef LE_SYNTHESIS_COL2IM_FAST_H
#define LE_SYNTHESIS_COL2IM_FAST_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LE_COL2IM_TILE_FLOATS 1024 /* 4 KiB L1D-resident output tile */

enum le_col2im_mode {
    LE_COL2IM_MODE_CANDIDATE = 0,
    LE_COL2IM_MODE_REF = 1,
    LE_COL2IM_MODE_CONTROL = 2,
    LE_COL2IM_MODE_TILED = 3
};

enum le_col2im_path {
    LE_COL2IM_PATH_FALLBACK = 0,
    LE_COL2IM_PATH_CONTROL = 1,
    LE_COL2IM_PATH_TILED = 2,
    LE_COL2IM_PATH_PAIRED_L1 = 3
};

void le_col2im_init_mode_from_env(void);

#if defined(LE_COL2IM_HOST_TEST) || defined(LE_COL2IM_ENABLE_TEST_HOOKS)
void le_col2im_set_mode_for_test(int mode);
int le_col2im_get_mode_for_test(void);
void le_col2im_reset_stats_for_test(void);
void le_col2im_get_stats_for_test(size_t *paired_calls, size_t *tiled_calls,
                                  size_t *control_calls, size_t *fallback_calls);
#endif

static inline int le_col2im_eligible(int rank, int64_t rows, int64_t size,
                                     int64_t len, int64_t w, int64_t k,
                                     int64_t s, int64_t d, int64_t pad)
{
    if (rank != 1) {
        return 0;
    }
    if (rows <= 0 || rows > 1048576) {
        return 0;
    }
    if (k <= 0 || k > rows || (rows % k) != 0) {
        return 0;
    }
    if (s <= 0 || s > 65536 || d <= 0 || d > 65536) {
        return 0;
    }
    if (pad < 0 || pad > 16777216) {
        return 0;
    }
    if (len <= 0 || len > 16777216 || w <= 0 || w > 16777216) {
        return 0;
    }
    int64_t channels = rows / k;
    if (channels > 64000000 / len) {
        return 0;
    }
    if (size != channels * len || size > 64000000) {
        return 0;
    }
    if (rows > 64000000 / w) {
        return 0;
    }
    return 1;
}

static inline int le_col2im_select_path(int mode, int rank, const float *src,
                                        const float *dst, int64_t rows,
                                        int64_t size, int64_t len, int64_t w,
                                        int64_t k, int64_t s, int64_t d,
                                        int64_t pad)
{
    if (mode == LE_COL2IM_MODE_REF || !src || !dst) {
        return LE_COL2IM_PATH_FALLBACK;
    }
    if (!le_col2im_eligible(rank, rows, size, len, w, k, s, d, pad)) {
        return LE_COL2IM_PATH_FALLBACK;
    }
    if (mode == LE_COL2IM_MODE_CONTROL) {
        return LE_COL2IM_PATH_CONTROL;
    }
    if (mode == LE_COL2IM_MODE_CANDIDATE && d == 1 && k == 2 * s) {
        return LE_COL2IM_PATH_PAIRED_L1;
    }
    return LE_COL2IM_PATH_TILED;
}

/*
 * Legacy 1-D scatter matching control/engine/portable.c, retained behind
 * LE_COL_MODE=control for controlled 3-way A/B benchmarks.
 */
static inline void le_col2im_1d_control(const float *src, float *dst,
                                        int64_t rows, int64_t size, int len,
                                        int w, int k, int s, int64_t d,
                                        int64_t pad)
{
    memset(dst, 0, (size_t)size * sizeof(float));
    int channels = (int)(rows / k);
    for (int c = 0; c < channels; ++c, dst += len) {
        for (int tap = 0; tap < k; ++tap, src += w) {
            int64_t start = (int64_t)tap * d - pad;
            if (start >= len) {
                continue;
            }
            int first = (start < 0) ? (int)((s - 1 - start) / s) : 0;
            int end = (int)((len - 1 - start) / s + 1);
            if (end > w) {
                end = w;
            }
            if (first >= end) {
                continue;
            }
            int offset = (int)(start + (int64_t)first * s);
            for (int i = first; i < end; ++i, offset += s) {
                dst[offset] += src[i];
            }
        }
    }
}

/*
 * General L1-tiled 1-D FP32 Col2im (4 KiB output tile per channel).
 * Preserves exact tap = 0..k-1 IEEE-754 addition order for every output element.
 */
static inline void le_col2im_1d_tiled(const float *src, float *dst,
                                      int64_t rows, int len, int w, int k,
                                      int s, int64_t d, int64_t pad)
{
    int channels = (int)(rows / k);
    size_t chan_src_stride = (size_t)k * (size_t)w;
    int s2 = s * 2;
    int s3 = s * 3;
    int s4 = s * 4;

    for (int c = 0; c < channels; ++c) {
        const float *src_c = src + (size_t)c * chan_src_stride;
        float *dst_c = dst + (size_t)c * (size_t)len;

        for (int tile_lo = 0; tile_lo < len; tile_lo += LE_COL2IM_TILE_FLOATS) {
            int tile_hi = tile_lo + LE_COL2IM_TILE_FLOATS;
            if (tile_hi > len) {
                tile_hi = len;
            }
            memset(dst_c + tile_lo, 0, (size_t)(tile_hi - tile_lo) * sizeof(float));

            for (int tap = 0; tap < k; ++tap) {
                int64_t base = (int64_t)tap * d - pad;
                int64_t limit = (int64_t)(tile_hi - 1) - base;
                if (limit < 0) {
                    continue;
                }
                int64_t need = (int64_t)tile_lo - base;
                int64_t first64 = (need <= 0) ? 0 : (need + s - 1) / s;
                int64_t end64 = (limit / s) + 1;
                if (end64 > w) {
                    end64 = w;
                }
                if (first64 >= end64) {
                    continue;
                }
                int first = (int)first64;
                int end = (int)end64;
                int offset = (int)(base + first64 * s);
                const float *src_tap = src_c + (size_t)tap * (size_t)w;

                if (s == 1) {
                    float *dp = dst_c + offset;
                    const float *sp = src_tap + first;
                    int count = end - first;
                    for (int j = 0; j < count; ++j) {
                        dp[j] += sp[j];
                    }
                } else {
                    int i = first;
                    for (; i + 4 <= end; i += 4, offset += s4) {
                        dst_c[offset] += src_tap[i];
                        dst_c[offset + s] += src_tap[i + 1];
                        dst_c[offset + s2] += src_tap[i + 2];
                        dst_c[offset + s3] += src_tap[i + 3];
                    }
                    for (; i < end; ++i, offset += s) {
                        dst_c[offset] += src_tap[i];
                    }
                }
            }
        }
    }
}

/*
 * Paired-tap direct-store L1-tiled 1-D FP32 Col2im for general d == 1, k == 2*s.
 *
 * For each residue r in [0, s), output pos = r - pad + i * s receives at most
 * tap r (src_a[i], for i in [0, w-1]) followed by tap r + s (src_b[i-1], for
 * i in [1, w]). Using (0.0f + src_a[i]) + src_b[i-1] under -ffp-contract=off
 * eliminates full-tensor memset and output RMW loads while matching exact
 * IEEE-754 FP32 bit patterns (including -0.0f -> +0.0f).
 */
static inline void le_col2im_1d_paired_l1(const float *src, float *dst,
                                          int64_t rows, int len, int w, int k,
                                          int s, int64_t pad)
{
    int channels = (int)(rows / k);
    size_t chan_src_stride = (size_t)k * (size_t)w;
    int64_t covered_end = ((int64_t)w + 1) * (int64_t)s - pad;
    int s2 = s * 2;
    int s3 = s * 3;
    int s4 = s * 4;

    for (int c = 0; c < channels; ++c) {
        const float *src_c = src + (size_t)c * chan_src_stride;
        float *dst_c = dst + (size_t)c * (size_t)len;

        for (int tile_lo = 0; tile_lo < len; tile_lo += LE_COL2IM_TILE_FLOATS) {
            int tile_hi = tile_lo + LE_COL2IM_TILE_FLOATS;
            if (tile_hi > len) {
                tile_hi = len;
            }
            if (covered_end <= tile_lo) {
                memset(dst_c + tile_lo, 0,
                       (size_t)(tile_hi - tile_lo) * sizeof(float));
                continue;
            }
            int active_hi = tile_hi;
            if (covered_end < tile_hi) {
                active_hi = (int)covered_end;
                memset(dst_c + active_hi, 0,
                       (size_t)(tile_hi - active_hi) * sizeof(float));
            }

            for (int r = 0; r < s; ++r) {
                int64_t base = (int64_t)r - pad;
                int64_t limit = (int64_t)(active_hi - 1) - base;
                if (limit < 0) {
                    continue;
                }
                int64_t need = (int64_t)tile_lo - base;
                int64_t i_start64 = (need <= 0) ? 0 : (need + s - 1) / s;
                int64_t i_end64 = (limit / s) + 1;
                if (i_end64 > (int64_t)w + 1) {
                    i_end64 = (int64_t)w + 1;
                }
                if (i_start64 >= i_end64) {
                    continue;
                }

                const float *src_a = src_c + (size_t)r * (size_t)w;
                const float *src_b = src_c + (size_t)(r + s) * (size_t)w;
                int i_start = (int)i_start64;
                int i_end = (int)i_end64;

                if (i_start == 0) {
                    dst_c[(int)base] = 0.0f + src_a[0];
                    i_start = 1;
                }
                if (i_end == w + 1) {
                    dst_c[(int)(base + (int64_t)w * s)] = 0.0f + src_b[w - 1];
                    i_end = w;
                }
                if (i_start >= i_end) {
                    continue;
                }

                int offset = (int)(base + (int64_t)i_start * s);
                if (s == 1) {
                    float *dp = dst_c + offset;
                    const float *sa = src_a + i_start;
                    const float *sb = src_b + (i_start - 1);
                    int count = i_end - i_start;
                    for (int j = 0; j < count; ++j) {
                        dp[j] = (0.0f + sa[j]) + sb[j];
                    }
                } else {
                    int i = i_start;
                    for (; i + 4 <= i_end; i += 4, offset += s4) {
                        dst_c[offset] = (0.0f + src_a[i]) + src_b[i - 1];
                        dst_c[offset + s] = (0.0f + src_a[i + 1]) + src_b[i];
                        dst_c[offset + s2] = (0.0f + src_a[i + 2]) + src_b[i + 1];
                        dst_c[offset + s3] = (0.0f + src_a[i + 3]) + src_b[i + 2];
                    }
                    for (; i < i_end; ++i, offset += s) {
                        dst_c[offset] = (0.0f + src_a[i]) + src_b[i - 1];
                    }
                }
            }
        }
    }
}

#ifdef __cplusplus
}
#endif

#endif /* LE_SYNTHESIS_COL2IM_FAST_H */
