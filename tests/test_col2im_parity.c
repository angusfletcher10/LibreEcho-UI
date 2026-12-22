/*
 * Deterministic host & ARMv7/QEMU bit-exact FP32 parity, guard-page,
 * IEEE-754 -0.0f, Piper HiFi-GAN shape, and fallback tests for
 * candidate/engine/portable.c + candidate/engine/col2im_fast.h.
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "col2im_fast.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Compile with -ffp-contract=off to preserve exact non-fused FP32 rounding. */

#define LE_COL_PARAM \
    const float *src, const int64_t *out, const int64_t *in, int64_t rows, \
    int64_t size, const int64_t *kernel, const int64_t *stride, \
    const int64_t *dilation, const int64_t *pad, int rank, float *dst, void *ctx

#define LE_COL_SYM \
    "_ZN11onnxruntime4math8Col2imNdIfNS_11CPUMathUtilELi2EEEvPKT_PKxS7_xxS7_S7_S7_S7_iPS3_PT0_"

void le_col2im_original(LE_COL_PARAM) __asm__("__real_" LE_COL_SYM);
extern void le_col2im_candidate(LE_COL_PARAM) __asm__("__wrap_" LE_COL_SYM);

static size_t g_real_calls = 0;

/* Reference implementation matching stock ONNX Runtime 1-D Col2imNd semantics. */
void le_col2im_original(LE_COL_PARAM)
{
    (void)ctx;
    ++g_real_calls;
    if (rank != 1 || !src || !dst || !out || !in || !kernel || !stride ||
        !dilation || !pad || rows <= 0 || size <= 0 || *out <= 0 || *in <= 0 ||
        *kernel <= 0 || *stride <= 0 || *dilation <= 0 || *pad < 0 ||
        (rows % *kernel) != 0 || (size % *out) != 0 ||
        (rows / *kernel) != (size / *out)) {
        return;
    }
    memset(dst, 0, (size_t)size * sizeof(float));
    for (int64_t r = 0; r < rows; ++r) {
        int64_t ch = r / *kernel;
        int64_t tap = r % *kernel;
        for (int64_t i = 0; i < *in; ++i) {
            int64_t pos = tap * *dilation + i * *stride - *pad;
            if (pos >= 0 && pos < *out) {
                dst[ch * *out + pos] += src[r * *in + i];
            }
        }
    }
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

static float rand_f32(void)
{
    return ((float)(xorshift32() & 0xFFFFu) / 65535.0f) - 0.5f;
}

static void check_all_modes(const float *src, int64_t len, int64_t w,
                            int64_t channels, int64_t k, int64_t s, int64_t d,
                            int64_t pad, const char *label)
{
    int64_t rows = channels * k;
    int64_t size = channels * len;
    int64_t pads[2] = {pad, pad};
    size_t buf_n = (size_t)size + 4u;

    float *y_ref = (float *)malloc(buf_n * sizeof(float));
    float *y_ctrl = (float *)malloc(buf_n * sizeof(float));
    float *y_tiled = (float *)malloc(buf_n * sizeof(float));
    float *y_cand = (float *)malloc(buf_n * sizeof(float));
    assert(y_ref && y_ctrl && y_tiled && y_cand);

    /* Poison outputs + trailing guard canaries to prove no uninitialized slots. */
    for (size_t i = 0; i < buf_n; ++i) {
        float poison = (i >= (size_t)size) ? 123.5f : -77.25f;
        y_ref[i] = y_ctrl[i] = y_tiled[i] = y_cand[i] = poison;
    }

    le_col2im_set_mode_for_test(LE_COL2IM_MODE_REF);
    le_col2im_candidate(src, &len, &w, rows, size, &k, &s, &d, pads, 1, y_ref, NULL);

    le_col2im_set_mode_for_test(LE_COL2IM_MODE_CONTROL);
    le_col2im_candidate(src, &len, &w, rows, size, &k, &s, &d, pads, 1, y_ctrl, NULL);

    le_col2im_set_mode_for_test(LE_COL2IM_MODE_TILED);
    le_col2im_candidate(src, &len, &w, rows, size, &k, &s, &d, pads, 1, y_tiled, NULL);

    le_col2im_set_mode_for_test(LE_COL2IM_MODE_CANDIDATE);
    le_col2im_candidate(src, &len, &w, rows, size, &k, &s, &d, pads, 1, y_cand, NULL);

    if (memcmp(y_ref, y_ctrl, buf_n * sizeof(float)) != 0 ||
        memcmp(y_ref, y_tiled, buf_n * sizeof(float)) != 0 ||
        memcmp(y_ref, y_cand, buf_n * sizeof(float)) != 0) {
        fprintf(stderr,
                "FAIL Col2im mismatch (%s): ch=%lld w=%lld len=%lld k=%lld s=%lld d=%lld pad=%lld\n",
                label, (long long)channels, (long long)w, (long long)len,
                (long long)k, (long long)s, (long long)d, (long long)pad);
        for (size_t i = 0; i < buf_n; ++i) {
            if (memcmp(&y_ref[i], &y_cand[i], sizeof(float)) != 0) {
                fprintf(stderr, "  first diff idx=%zu ref=%.9g cand=%.9g\n",
                        i, (double)y_ref[i], (double)y_cand[i]);
                break;
            }
        }
        exit(1);
    }

    free(y_ref);
    free(y_ctrl);
    free(y_tiled);
    free(y_cand);
}

static void test_tile_crossing_edges(void)
{
    static const int64_t ws[] = {1, 2, 3, 5, 16, 128, 513, 1024, 1025};
    static const int64_t ss[] = {1, 2, 4, 8};
    static const int64_t ds[] = {1, 2};
    static const int64_t extra_lens[] = {0, 1, 5, 1030};

    size_t max_src = 2u * 17u * 1025u;
    float *src = (float *)malloc(max_src * sizeof(float));
    assert(src);
    for (size_t i = 0; i < max_src; ++i) {
        src[i] = rand_f32();
    }

    size_t cases = 0;
    for (size_t iw = 0; iw < sizeof(ws) / sizeof(ws[0]); ++iw) {
        for (size_t is = 0; is < sizeof(ss) / sizeof(ss[0]); ++is) {
            int64_t w = ws[iw];
            int64_t s = ss[is];
            int64_t ks[3] = {s, 2 * s, 2 * s + 1};
            int64_t pads[4] = {0, s / 2, s, 2 * s + 3};
            for (size_t ik = 0; ik < 3; ++ik) {
                for (size_t id = 0; id < sizeof(ds) / sizeof(ds[0]); ++id) {
                    for (size_t ip = 0; ip < 4; ++ip) {
                        for (size_t ie = 0; ie < sizeof(extra_lens) / sizeof(extra_lens[0]); ++ie) {
                            int64_t k = ks[ik];
                            int64_t d = ds[id];
                            int64_t pad = pads[ip];
                            int64_t base_len = (w - 1) * s + (k - 1) * d + 1 - 2 * pad;
                            int64_t len = (base_len > 0 ? base_len : 1) + extra_lens[ie];
                            if (len > 12000) {
                                continue;
                            }
                            check_all_modes(src, len, w, 2, k, s, d, pad, "tile-edge");
                            ++cases;
                        }
                    }
                }
            }
        }
    }

    /* Also test huge pad where covered_end <= 0 (all output zeros). */
    check_all_modes(src, 2050, 4, 2, 16, 8, 1, 500, "huge-pad-zero");
    ++cases;

    free(src);
    printf("PASS Col2im tile-crossing edge cases=%zu (bit-exact FP32)\n", cases);
}

static void test_piper_hifigan_shapes(void)
{
    struct shape {
        const char *name;
        int64_t ch, k, s, d, pad, w, len;
    };
    static const struct shape shapes[] = {
        {"up0_short",  128, 16, 8, 1, 4,   78,  624},
        {"up0_med",    128, 16, 8, 1, 4,  167, 1336},
        {"up1_med",     64, 16, 8, 1, 4,  624, 4992},
        {"up2_med",     32,  4, 2, 1, 1, 2048, 4096},
        {"up3_med",     16,  4, 2, 1, 1, 4096, 8192},
        {"up3_s4",      16,  8, 4, 1, 2, 2048, 8192},
    };

    le_col2im_reset_stats_for_test();
    for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); ++i) {
        const struct shape *sh = &shapes[i];
        size_t src_n = (size_t)(sh->ch * sh->k * sh->w);
        float *src = (float *)malloc(src_n * sizeof(float));
        assert(src);
        for (size_t j = 0; j < src_n; ++j) {
            src[j] = rand_f32();
        }
        check_all_modes(src, sh->len, sh->w, sh->ch, sh->k, sh->s, sh->d,
                        sh->pad, sh->name);
        free(src);
    }

    size_t paired = 0, tiled = 0, ctrl = 0, fb = 0;
    le_col2im_get_stats_for_test(&paired, &tiled, &ctrl, &fb);
    assert(paired == sizeof(shapes) / sizeof(shapes[0]));
    assert(tiled == sizeof(shapes) / sizeof(shapes[0]));
    assert(ctrl == sizeof(shapes) / sizeof(shapes[0]));
    assert(fb == sizeof(shapes) / sizeof(shapes[0]));
    printf("PASS Piper HiFi-GAN Col2im shape sweep=%zu shapes (paired_l1=%zu bit-exact)\n",
           sizeof(shapes) / sizeof(shapes[0]), paired);
}

static void test_random_seeded_5000(void)
{
    static float src[8192];
    rng_state = 659u;
    for (size_t i = 0; i < 8192; ++i) {
        src[i] = rand_f32();
    }

    size_t count = 0;
    size_t paired_hits = 0;
    for (int j = 0; j < 5000; ++j) {
        int64_t w = 1 + (int64_t)(xorshift32() % 64u);
        int64_t s = 1 + (int64_t)(xorshift32() % 11u);
        int64_t d = (j % 3 == 0) ? 1 : (1 + (int64_t)(xorshift32() % 7u));
        int64_t k = (j % 3 == 0) ? (2 * s) : (1 + (int64_t)(xorshift32() % 19u));
        int64_t pad = (int64_t)(xorshift32() % 21u);
        int64_t pad_r = (int64_t)(xorshift32() % 21u);
        int64_t len = (w - 1) * s + (k - 1) * d + 1 - pad - pad_r +
                      (int64_t)(xorshift32() % (uint32_t)s);
        if (len <= 0) {
            continue;
        }
        int64_t channels = 1 + (int64_t)(xorshift32() % 5u);
        if (channels * k * w > 8192) {
            continue;
        }
        check_all_modes(src, len, w, channels, k, s, d, pad, "seeded-5000");
        ++count;
        if (d == 1 && k == 2 * s) {
            ++paired_hits;
        }
    }
    assert(count > 4000 && paired_hits > 1000);
    printf("PASS Col2im seeded random cases=%zu (paired_l1=%zu bit-exact)\n",
           count, paired_hits);
}

static void test_guard_page_bounds(void)
{
    long pg_raw = sysconf(_SC_PAGESIZE);
    assert(pg_raw > 0);
    size_t pg = (size_t)pg_raw;

    char *s_map = (char *)mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *d_map = (char *)mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(s_map != MAP_FAILED && d_map != MAP_FAILED);
    assert(mprotect(s_map + pg, pg, PROT_NONE) == 0);
    assert(mprotect(d_map + pg, pg, PROT_NONE) == 0);

    static const int64_t ws[] = {1, 2, 3, 4, 5, 16, 63};
    static const int64_t ss[] = {1, 2, 4, 8};
    size_t checks = 0;

    for (size_t iw = 0; iw < sizeof(ws) / sizeof(ws[0]); ++iw) {
        for (size_t is = 0; is < sizeof(ss) / sizeof(ss[0]); ++is) {
            int64_t w = ws[iw];
            int64_t s = ss[is];
            int64_t ks[2] = {2 * s, 2 * s + 1};
            for (size_t ik = 0; ik < 2; ++ik) {
                int64_t k = ks[ik];
                int64_t d = 1;
                int64_t pad = s / 2;
                int64_t len = w * s;
                size_t s_bytes = (size_t)(k * w) * sizeof(float);
                size_t d_bytes = (size_t)len * sizeof(float);
                if (s_bytes > pg || d_bytes > pg) {
                    continue;
                }
                float *s_ptr = (float *)(void *)(s_map + pg - s_bytes);
                float *d_ptr = (float *)(void *)(d_map + pg - d_bytes);
                float *d_ref = (float *)malloc(d_bytes);
                assert(d_ref);
                for (size_t i = 0; i < (size_t)(k * w); ++i) {
                    s_ptr[i] = rand_f32();
                }
                int64_t pads[2] = {pad, pad};
                le_col2im_original(s_ptr, &len, &w, k, len, &k, &s, &d, pads, 1,
                                   d_ref, NULL);
                le_col2im_set_mode_for_test(LE_COL2IM_MODE_CANDIDATE);
                le_col2im_candidate(s_ptr, &len, &w, k, len, &k, &s, &d, pads, 1,
                                    d_ptr, NULL);
                assert(memcmp(d_ref, d_ptr, d_bytes) == 0);
                free(d_ref);
                ++checks;
            }
        }
    }

    assert(munmap(s_map, 2 * pg) == 0);
    assert(munmap(d_map, 2 * pg) == 0);
    printf("PASS Col2im guard-page zero-overread/zero-overwrite checks=%zu\n",
           checks);
}

static void test_ieee754_and_fallbacks(void)
{
    /* Verify -0.0f on left edge, interior (-0.0f + -0.0f), and right edge. */
    float negz[16 * 8];
    for (size_t i = 0; i < sizeof(negz) / sizeof(negz[0]); ++i) {
        if (i % 4 == 0) {
            negz[i] = -0.0f;
        } else if (i % 4 == 1) {
            negz[i] = 0.0f;
        } else if (i % 4 == 2) {
            negz[i] = -1e-38f;
        } else {
            negz[i] = 1e-38f;
        }
    }
    check_all_modes(negz, 32, 4, 1, 16, 8, 1, 0, "ieee-negzero-pad0");
    check_all_modes(negz, 32, 4, 1, 16, 8, 1, 4, "ieee-negzero-pad4");
    check_all_modes(negz, 10, 4, 1, 4, 2, 1, 0, "ieee-negzero-s2");
    check_all_modes(negz, 8, 4, 1, 2, 1, 1, 0, "ieee-negzero-s1");

    /* Env-variable mode routing. */
    unsetenv("LE_COL_REFERENCE");
    unsetenv("LE_COL_MODE");
    unsetenv("LE_COL_STATS");
    le_col2im_init_mode_from_env();
    assert(le_col2im_get_mode_for_test() == LE_COL2IM_MODE_CANDIDATE);

    setenv("LE_COL_REFERENCE", "0", 1);
    le_col2im_init_mode_from_env();
    assert(le_col2im_get_mode_for_test() == LE_COL2IM_MODE_CANDIDATE);

    setenv("LE_COL_REFERENCE", "1", 1);
    le_col2im_init_mode_from_env();
    assert(le_col2im_get_mode_for_test() == LE_COL2IM_MODE_REF);

    unsetenv("LE_COL_REFERENCE");
    setenv("LE_COL_MODE", "control", 1);
    le_col2im_init_mode_from_env();
    assert(le_col2im_get_mode_for_test() == LE_COL2IM_MODE_CONTROL);

    setenv("LE_COL_MODE", "tiled", 1);
    le_col2im_init_mode_from_env();
    assert(le_col2im_get_mode_for_test() == LE_COL2IM_MODE_TILED);

    unsetenv("LE_COL_MODE");
    le_col2im_init_mode_from_env();
    assert(le_col2im_get_mode_for_test() == LE_COL2IM_MODE_CANDIDATE);

    /* Unsupported shapes must delegate unmodified to __real_Col2imNd. */
    float dst[16];
    int64_t one = 1, two = 2, neg = -1, zero = 0, big = INT64_MAX;
    size_t real_before = g_real_calls;
    le_col2im_reset_stats_for_test();
    le_col2im_candidate(negz, &one, &one, 1, 1, &one, &one, &one, &zero, 2, dst, NULL);
    le_col2im_candidate(negz, &one, &one, 0, 1, &one, &one, &one, &zero, 1, dst, NULL);
    le_col2im_candidate(negz, &one, &one, big, 1, &one, &one, &one, &zero, 1, dst, NULL);
    le_col2im_candidate(negz, &one, &one, 3, 1, &two, &one, &one, &zero, 1, dst, NULL);
    le_col2im_candidate(negz, &one, &one, 1, 1, &one, &one, &one, &neg, 1, dst, NULL);
    le_col2im_candidate(negz, &one, &one, 1, 2, &one, &one, &one, &zero, 1, dst, NULL);
    le_col2im_candidate(NULL, &one, &one, 1, 1, &one, &one, &one, &zero, 1, dst, NULL);

    size_t paired = 0, tiled = 0, ctrl = 0, fb = 0;
    le_col2im_get_stats_for_test(&paired, &tiled, &ctrl, &fb);
    assert(paired == 0 && tiled == 0 && ctrl == 0 && fb == 7);
    assert(g_real_calls == real_before + 7);

    printf("PASS Col2im IEEE-754 -0.0f, env toggles, and unmodified fallback checks\n");
}

int main(void)
{
    test_tile_crossing_edges();
    test_piper_hifigan_shapes();
    test_random_seeded_5000();
    test_guard_page_bounds();
    test_ieee754_and_fallbacks();
    printf("ALL COL2IM PARITY TESTS PASSED\n");
    return 0;
}
