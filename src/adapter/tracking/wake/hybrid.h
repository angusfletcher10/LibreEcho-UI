#ifndef WAKED_HYBRID_H
#define WAKED_HYBRID_H
#include "../listener.h"
#include "model.h"

typedef struct Hybrid Hybrid;
typedef struct {
    int id, angle, fresh;
    int16_t pcm[BLOCK];
    float score;
} Assist;

Hybrid *hybrid_new(Model *model);
void hybrid_free(Hybrid *h);
void hybrid_pause(Hybrid *h);
/* Submit at most one source block. Collect it after the next discovery
 * hop, before submitting any more work. Returns 1 for a submitted job,
 * -1 for a block under load protection, and 0 otherwise. */
int hybrid_push(Hybrid *h, const Listener *p);
const Assist *hybrid_finish(Hybrid *h);
#endif
