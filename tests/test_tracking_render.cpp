// Every live beam must agree with an independent renderer using the same
// samples. Compare two subscribers with different start times and settings.
#include "array.h"
#include "ears.h"

#include <cassert>
#include <cmath>
#include <cstring>
#include <cstdio>

int main()
{
    Mic array[MICS];
    array_default(array);
    for (int m = 0; m < MICS; ++m) array[m].gain = .65f+.05f*m;
    Beam report(array,MICS), streams(array,MICS,Beam::Output::Streams);
    Ears ears(array,MICS);
    std::unique_ptr<Spatial> shared[2], independent[2];
    unsigned audible[2]{}, tracks = 0;
    for (int hop = 0; hop < 230; ++hop) {
        if (hop == 2 || hop == 97) {
            int s = hop == 97;
            shared[s] = ears.focus(s ? 350 : 103,s);
            independent[s] = std::make_unique<Spatial>(*shared[s]);
        }
        uint8_t raw[HOP*STRIDE]{};
        for (int i = 0; i < HOP; i++) {
            for (int m = 0; m < MICS; m++) {
                double t = hop*HOP+i;
                const Mic &mic = array[m];
                double near = t + mic.y*RATE/343000;
                double rival = t + mic.x*RATE/343000;
                int16_t v = (int16_t)(3100*sin(.221*near)+1700*cos(.083*near)
                    + (hop>=34 ? 2400*sin(.56*rival) : 0));
                raw[i*STRIDE+m*3+1] = v;
                raw[i*STRIDE+m*3+2] = (uint16_t)v>>8;
            }
        }
        Frame a, b;
        Audio reference, out;
        report.process(raw,HOP,nullptr,&a,&reference);
        streams.process(raw,HOP,nullptr,&b,&out);
        for (int s = 0; s < TRACKS; s++) {
            assert(a.id[s]==b.id[s] && a.bearing[s]==b.bearing[s]);
            assert(std::abs(a.snr_db[s]-b.snr_db[s]) < 1e-4f);
            assert(!memcmp(reference.source[s],out.source[s],sizeof(out.source[s])));
            tracks += b.bearing[s]>=0;
        }
        Listener listener;
        ears.push(raw,&b,&out,&listener);
        for (int s = 0; s < 2; ++s) {
            if (!shared[s]) continue;
            int16_t expected[HOP], actual[HOP];
            int angle = independent[s]->process(raw,expected);
            assert(ears.render(*shared[s],actual)==angle);
            assert(!memcmp(actual,expected,sizeof(actual)));
            for (auto v : actual) audible[s] += v!=0;
        }
    }
    assert(tracks>100 && audible[0]>HOP && audible[1]>HOP);
    puts("streamed sources and concurrent beams match independent renders");
}
