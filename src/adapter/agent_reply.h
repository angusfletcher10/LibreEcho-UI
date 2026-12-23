#pragma once

#include <algorithm>
#include <cmath>
#include <stdint.h>

namespace live {
// One per playback writer. Only the decoded assistant goes through this
// stage, before the shared mixer and its echo reference.
class ReplyDynamics {
    double z1 = 0, z2 = 0;
    float gain = 2;
public:
    static constexpr int RATE = 48000;
    static constexpr int BLOCK = RATE/50;

    void process(int16_t *pcm, int n) {
        while (n>0) {
            int count = std::min(n,BLOCK);
            process_block(pcm,count);
            pcm += count;
            n -= count;
        }
    }
private:
    void process_block(int16_t *pcm, int n) {
        float filtered[BLOCK], target[BLOCK];
        // Second-order Butterworth high pass at 150 Hz, 48 kHz.
        constexpr double b = 0.9862119246270823;
        for (int i=0;i<n;++i) {
            double x = b*pcm[i], y = x+z1;
            z1 = z2-2*x+1.9722337291952663*y;
            z2 = x-0.972613969313063*y;
            filtered[i] = (float)y;
        }
        // +6 dB for quiet speech, 2:1 above -12 dBFS, then cap peaks
        // at -2 dBFS. Anticipate peaks within the already queued block
        // without delaying a packet or extending the end of a reply.
        float next = 2;
        for (int i=n-1;i>=0;--i) {
            float peak = std::abs(filtered[i]);
            float limit = peak<=8192 ? 2 : std::min(2*std::sqrt(8192/peak),26000/peak);
            next = std::min(limit,next+1.0f/(RATE/400));
            target[i] = next;
        }
        for (int i=0;i<n;++i) {
            // Carry the 100 ms release across packets and gap fades.
            gain = std::min(target[i],gain+(2-gain)/(RATE/10));
            pcm[i] = (int16_t)std::lround(filtered[i]*gain);
        }
    }
};
}
