#ifndef WAKED_HYBRID_H
#define WAKED_HYBRID_H
#include "../listener.h"
#include "model.h"
#include <stdlib.h>

/* The extra stream of the hybrid listener. It picks at most one isolated
 * source while two separated sources compete and scores that source on a
 * second thread with its own model history. */
typedef struct Hybrid Hybrid;
typedef struct {
    int id, angle, fresh; /* fresh: the model history restarted for this block */
    int16_t pcm[BLOCK];
    float score;
} Assist;

/* Circular distance between two bearings in degrees. */
static inline int bearing_gap(int a, int b)
{
    int delta = abs(a-b);
    return delta > 180 ? 360-delta : delta;
}

Hybrid *hybrid_new(Model *model);
void hybrid_free(Hybrid *h);
/* Reserve the next five blocks (400 ms) for discovery. */
void hybrid_pause(Hybrid *h);
/* Submit at most one source block. Collect it after the next discovery
 * hop, before submitting any more work. Returns 1 for a submitted job,
 * -1 for a block under load protection, and 0 otherwise. */
int hybrid_push(Hybrid *h, const Listener *p);
const Assist *hybrid_finish(Hybrid *h);
#endif
