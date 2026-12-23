#include "ears.h"
#include <math.h>
#include <string.h>
#include <time.h>

constexpr int LIMIT = RATE*3, RING = LIMIT+16;
constexpr int DISCOVERY_SAMPLES = (LIMIT/HOP)*HOP;
static_assert(HOP == LISTENER_HOP && TRACKS <= SOURCES, "listener dimensions");

Ears::Ears(const Mic *array, int count)
    : raw((size_t)RING*STRIDE), clean((size_t)RING*count), discovered(DISCOVERY_SAMPLES),
      mics(), count(count), discovery(array,count)
{
    /* A mute or capture restart invalidates every prior sample index. */
    timespec now;
    if (!clock_gettime(CLOCK_MONOTONIC,&now))
        capture = (uint64_t)now.tv_sec*1000000000 + now.tv_nsec;
    memcpy(mics, array, count*sizeof(*array));
    float radius = INFINITY;
    for (int i = 0; i < count; ++i) {
        float r = hypotf(mics[i].x, mics[i].y);
        if (r < radius) { radius = r; center = i; }
    }
}

static int16_t clip(float sample)
{
    return lrintf(fmaxf(-32768, fminf(sample, 32767)));
}

int Ears::center_history(uint64_t first, uint8_t *out) const
{
    if (first > next || next-first > LIMIT) return -1;
    const Mic &mic = mics[center];
    for (uint64_t i = first; i < next; ++i) {
        int16_t sample = clip(clean[i%RING*count+center]*mic.gain);
        memcpy(out,&sample,sizeof(sample));
        out += sizeof(sample);
    }
    return 0;
}

int Ears::discovery_history(uint64_t first, uint8_t *out) const
{
    if (first%HOP || first>next || next-first>DISCOVERY_SAMPLES) return -1;
    for (uint64_t at = first; at+HOP<next; at+=HOP) {
        memcpy(out,&discovered[at%DISCOVERY_SAMPLES],HOP*sizeof(int16_t));
        out += HOP*sizeof(int16_t);
    }
    return 0;
}

void Ears::push(const uint8_t *hop, const Frame *frame, const Audio *audio, Listener *p,
                const uint8_t *original)
{
    if (!original) original = hop;
    *p = Listener{};
    p->version = LISTENER_V1;
    p->sample = next;
    Mic middle = mics[center];
    for (int i = 0; i < HOP; ++i) {
        size_t at = next++%RING;
        memcpy(&raw[at*STRIDE], original+i*STRIDE, STRIDE);
        for (int m = 0; m < count; ++m)
            clean[at*count+m] = decode(hop+i*STRIDE,mics[m].lane);
        p->center[i] = clip(clean[at*count+center]*middle.gain);
    }
    p->bearing = discovery.process(hop, p->discovery);
    if (p->sample>=HOP)
        memcpy(&discovered[(p->sample-HOP)%DISCOVERY_SAMPLES],p->discovery,sizeof(p->discovery));
    discovery.growth(p->growth);
    for (int s = 0; frame && s < TRACKS; s++) {
        if (frame->bearing[s] < 0) continue;
        int i = p->count++;
        p->id[i] = frame->id[s];
        p->angle[i] = frame->bearing[s]*5;
        memcpy(p->pcm[i], audio->source[s], sizeof(p->pcm[i]));
    }
}

int Ears::history(uint64_t end, int samples, int angle, void *out) const
{
    if (samples <= 0 || samples > LIMIT || end > next || end < (uint64_t)samples ||
        next-(end-samples) > LIMIT || angle < -1 || angle >= 360) return -1;
    uint64_t first = end-samples;
    uint8_t *dest = (uint8_t *)out;
    if (angle < 0) {
        size_t at = first%RING, n = RING-at;
        if (n > (size_t)samples) n = samples;
        memcpy(dest, &raw[at*STRIDE], n*STRIDE);
        memcpy(dest+n*STRIDE, raw.data(), (samples-n)*STRIDE);
        return samples;
    }
    /* Delay and sum over the configured array. A common delay makes the
     * interpolation causal. Keep a small guard before the 3 s public ring. */
    double theta = angle*3.141592653589793/180;
    double delay[MICS], base = 2;
    for (int m = 0; m < count; m++) {
        Mic mic = mics[m];
        delay[m] = RATE*(sin(theta)*mic.x+cos(theta)*mic.y)/343000;
        base = fmax(base, ceil(-delay[m]));
    }
    int offset[MICS];
    float frac[MICS];
    for (int m = 0; m < count; m++) {
        offset[m] = (int)(base+delay[m]);
        frac[m] = base+delay[m]-offset[m];
    }
    for (int i = 0; i < samples; i++) {
        float sum = 0;
        for (int m = 0; m < count; m++) {
            Mic mic = mics[m];
            uint64_t t = first+i+RING-offset[m];
            float x = t < RING ? 0 : clean[t%RING*count+m];
            float prev = t <= RING ? 0 : clean[(t-1)%RING*count+m];
            sum += mic.gain*(x+frac[m]*(prev-x));
        }
        int16_t sample = clip(sum/count);
        memcpy(dest+2*i, &sample, sizeof(sample));
    }
    return samples;
}

std::unique_ptr<Spatial> Ears::focus(int angle, bool follow) const
{
    if (angle < 0 || angle >= 360) return nullptr;
    auto filter = std::make_unique<Spatial>(discovery);
    if (follow) filter->lock(angle);
    else filter->fixed(angle);
    return filter;
}
