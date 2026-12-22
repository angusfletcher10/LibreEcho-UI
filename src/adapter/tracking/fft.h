#ifndef MICD_FFT_H
#define MICD_FFT_H
#include "beam.h"
#include <complex.h>

/* Shared 512-point transform for the array and the wake listener. */
static inline void transform(const float complex roots[HOP], float complex a[2*HOP], int inverse)
{
    enum { N = 2*HOP };
    for (unsigned i = 1, j = 0; i < N; i++) {
        unsigned bit = N/2;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float complex tmp = a[i];
            a[i] = a[j];
            a[j] = tmp;
        }
    }
    for (int s = 1; s < N; s *= 2) {
        for (int i = 0; i < N; i += 2*s) {
            for (int j = 0; j < s; j++) {
                float complex r = roots[j * (HOP/s)];
                float complex t = a[i+j+s] * (inverse ? conjf(r) : r);
                a[i+j+s] = a[i+j] - t;
                a[i+j] += t;
            }
        }
    }
    if (inverse)
        for (int i = 0; i < N; i++) a[i] /= N;
}

#endif
