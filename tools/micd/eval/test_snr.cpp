/* Exercise the public frame API with a plane wave and independent mic noise. */
#include "beam.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const double tau = 6.283185307179586;

static void wave(uint8_t *raw, const Mic *mics, double noise)
{
    static uint32_t seed = 27;
    static const int hz[] = {1000, 1500, 2250, 3000};
    /* Each tone has a whole number of cycles per hop. Source is due north. */
    for (int i = 0; i < HOP; ++i) {
        for (int m = 0; m < MICS; ++m) {
            double time = (double)i / RATE + mics[m].y / 343000.;
            seed = 1664525u*seed + 1013904223u;
            double x = noise*(seed/2147483648. - 1);
            for (int j = 0; j < 4; ++j) x += .05*sin(tau*hz[j]*time);
            uint16_t sample = (uint16_t)lrint(x*32768);
            raw[i*STRIDE+3*m+1] = sample & 255;
            raw[i*STRIDE+3*m+2] = sample >> 8;
        }
    }
}

static int north(const Frame *f)
{
    for (int i = 0; i < TRACKS; ++i)
        if (f->bearing[i] == 0) return i;
    return -1;
}

int main()
{
    Mic mics[MICS];
    for (int m = 0; m < MICS; ++m) {
        double a = m*tau/6, r = m == 6 ? 0 : 36;
        mics[m] = Mic{m, (float)(r*sin(a)), (float)(r*cos(a)), 1};
    }
    auto b = std::make_unique<Beam>(mics,MICS), control = std::make_unique<Beam>(mics,MICS);
    uint8_t raw[STRIDE*HOP] = {};
    Frame f, other;
    Audio audio, reference;
    assert(b->hold(0,10) == -1);
    int id = 0;
    for (int pass = 0; pass < 2; ++pass) {
        double noise = pass ? .06 : .012;
        for (int i = 0; i < 100; ++i) {
            wave(raw,mics,noise);
            b->process(raw,HOP,nullptr,&f,&audio);
            control->process(raw,HOP,nullptr,&other,&reference);
            assert(!memcmp(&audio,&reference,sizeof(audio)));
            assert(f.target == -1);
            if (!id && north(&f) >= 0) {
                id = f.id[north(&f)];
                assert(!b->hold(id,300));
            }
        }
        int s = north(&f);
        assert(s >= 0 && f.id[s] == id && f.held[s]);
        /* Known tone power divided by white noise in the speech band,
         * accounting for the 7-microphone delay-and-sum array gain. */
        double expected = 10*log10((4*.05*.05/2)/(noise*noise/3 * 113/HOP/MICS));
        printf("SNR %.2f dB, expected %.2f dB\n", f.snr_db[s], expected);
        assert(fabs(f.snr_db[s]-expected) < 3);
    }
    control.reset();
    memset(raw,0,sizeof(raw));
    /* A four-second hold outlasts ordinary source retention. */
    assert(!b->hold(id,250));
    for (int i = 0; i < 250; ++i) {
        assert(b->held(id));
        b->process(raw,HOP,nullptr,&f,&audio);
        int s = north(&f);
        assert(s >= 0 && f.id[s] == id && f.held[s] && isfinite(f.snr_db[s]));
    }
    assert(!b->held(id));
    b->process(raw,HOP,nullptr,&f,&audio);
    assert(north(&f) < 0);
    for (int i = 0; i < 12; ++i) {
        wave(raw,mics,.012);
        b->process(raw,HOP,nullptr,&f,&audio);
    }
    int slot = north(&f);
    assert(slot >= 0 && f.id[slot] != id && !f.held[slot]);
    assert(b->hold(id,5) == -1);
    int fresh = f.id[slot];
    assert(!b->hold(fresh,80));
    assert(b->hold(id,0) == -1 && b->held(fresh));
    assert(!b->hold(fresh,0) && !b->held(fresh));
    return 0;
}
