#ifndef MICD_FFT_H
#define MICD_FFT_H
#include "beam.h"
#include <complex>
#include <utility>

using C = std::complex<float>;
inline const C I(0, 1);

/* libm's cexpf, kept so every steering table matches the measured results
 * bit for bit. It may round differently from cos and sin. */
inline C phasor(C z)
{
    float _Complex in;
    __real__ in = z.real();
    __imag__ in = z.imag();
    float _Complex out = __builtin_cexpf(in);
    return C(__real__ out, __imag__ out);
}

/* Shared 512-point transform for the tracked beams and the discovery beam. */
inline void transform(const C roots[HOP], C a[2*HOP], bool inverse)
{
    constexpr int N = 2*HOP;
    for (unsigned i = 1, j = 0; i < N; i++) {
        unsigned bit = N/2;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (int s = 1; s < N; s *= 2) {
        for (int i = 0; i < N; i += 2*s) {
            for (int j = 0; j < s; j++) {
                C r = roots[j * (HOP/s)];
                C t = a[i+j+s] * (inverse ? std::conj(r) : r);
                a[i+j+s] = a[i+j] - t;
                a[i+j] += t;
            }
        }
    }
    if (inverse)
        for (int i = 0; i < N; i++) a[i] /= (float)N;
}

#endif
