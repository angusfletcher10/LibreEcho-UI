#include "ears.h"
#include "spatial.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { LIMIT = RATE*3, RING = LIMIT+16 };
_Static_assert((int)HOP == (int)LISTENER_HOP && TRACKS <= (int)SOURCES, "listener dimensions");

struct Ears {
    uint8_t raw[RING][STRIDE];
    Mic mics[MICS];
    int count, center;
    uint64_t end;
    Spatial *discovery;
};

Ears *ears_new(const Beam *beam)
{
    Ears *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    if (beam) e->count = beam_geometry(beam, e->mics);
    else {
        e->count = MICS;
        for (int m = 0; m < MICS; m++) {
            double a = (150+60*m)*3.141592653589793/180;
            float r = m == 6 ? 0 : 36;
            e->mics[m] = (Mic){m, r*sinf(a), r*cosf(a), 1};
        }
    }
    float radius = INFINITY;
    for (int i = 0; i < e->count; ++i) {
        float r = hypotf(e->mics[i].x, e->mics[i].y);
        if (r < radius) { radius = r; e->center = i; }
    }
    e->discovery = spatial_array(e->mics, e->count);
    if (!e->discovery) { free(e); return NULL; }
    return e;
}

void ears_disable_discovery(Ears *e)
{
    free(e->discovery);
    e->discovery = NULL;
}

void ears_free(Ears *e)
{
    if (!e) return;
    free(e->discovery);
    free(e);
}

uint64_t ears_end(const Ears *e)
{
    return e->end;
}

static int16_t clip(float sample)
{
    return lrintf(fmaxf(-32768, fminf(sample, 32767)));
}

void ears_push(Ears *e, const uint8_t *raw, const Frame *frame, const Audio *audio, Listener *p)
{
    *p = (Listener){.version=LISTENER_V1, .sample=e->end};
    Mic center = e->mics[e->center];
    for (int i = 0; i < HOP; ++i) {
        memcpy(e->raw[e->end++%RING], raw+i*STRIDE, STRIDE);
        p->center[i] = clip(decode(raw+i*STRIDE, center.lane)*center.gain);
    }
    if (e->discovery) {
        p->bearing = spatial_process(e->discovery, raw, p->discovery, NULL, NULL);
        spatial_growth(e->discovery, p->growth);
    }
    for (int s = 0; frame && s < TRACKS; s++) {
        if (frame->bearing[s] < 0) continue;
        int i = p->count++;
        p->id[i] = frame->id[s];
        p->angle[i] = frame->bearing[s]*5;
        memcpy(p->pcm[i], audio->source[s], sizeof(p->pcm[i]));
    }
}

int ears_history(const Ears *e, uint64_t end, int samples, int angle, void *dest)
{
    if (samples <= 0 || samples > LIMIT || end > e->end || end < (uint64_t)samples ||
        e->end-(end-samples) > LIMIT || angle < -1 || angle >= 360) return -1;
    uint64_t first = end-samples;
    if (angle < 0) {
        size_t at = first%RING, n = RING-at;
        if (n > (size_t)samples) n = samples;
        memcpy(dest, e->raw[at], n*STRIDE);
        memcpy((uint8_t *)dest+n*STRIDE, e->raw, (samples-n)*STRIDE);
        return samples;
    }
    /* Delay and sum over the configured array. A common delay makes the
     * interpolation causal. Keep a small guard before the 3 s public ring. */
    double theta = angle*3.141592653589793/180;
    double delay[MICS], base = 2;
    for (int m = 0; m < e->count; m++) {
        Mic mic = e->mics[m];
        delay[m] = RATE*(sin(theta)*mic.x+cos(theta)*mic.y)/343000;
        base = fmax(base, ceil(-delay[m]));
    }
    int offset[MICS];
    float frac[MICS];
    for (int m = 0; m < e->count; m++) {
        offset[m] = (int)(base+delay[m]);
        frac[m] = base+delay[m]-offset[m];
    }
    for (int i = 0; i < samples; i++) {
        float sum = 0;
        for (int m = 0; m < e->count; m++) {
            Mic mic = e->mics[m];
            uint64_t t = first+i+RING-offset[m];
            float x = t < RING ? 0 : decode(e->raw[t%RING], mic.lane);
            float prev = t <= RING ? 0 : decode(e->raw[(t-1)%RING], mic.lane);
            sum += mic.gain*(x+frac[m]*(prev-x));
        }
        int16_t sample = clip(sum/e->count);
        memcpy((uint8_t *)dest+2*i, &sample, sizeof(sample));
    }
    return samples;
}

struct Focus { Spatial *filter; };

static Focus *focus_new(Ears *e, int angle, int follow)
{
    if (!e->discovery || angle < 0 || angle >= 360) return NULL;
    Focus *f = malloc(sizeof(*f));
    if (!f) return NULL;
    f->filter = spatial_copy(e->discovery);
    if (!f->filter) { free(f); return NULL; }
    if (follow) spatial_lock(f->filter, angle);
    else spatial_fixed(f->filter, angle);
    return f;
}

Focus *ears_focus(Ears *e, int angle) { return focus_new(e, angle, 0); }
Focus *ears_focus_follow(Ears *e, int angle) { return focus_new(e, angle, 1); }

int ears_render(Focus *f, const uint8_t *raw, int16_t *mono)
{
    spatial_process(f->filter, raw, mono, NULL, NULL);
    return 0;
}

void ears_unfocus(Focus *f)
{
    if (!f) return;
    free(f->filter);
    free(f);
}
