/* Deterministic classifier for the host trace test. Exercise the production
 * selection, speech gates, arbitration and cooldown without ONNX assets. */
#include "wake/model.h"

struct Model { int unused; };

Model *model_open(const char *library, const char *directory)
{
    (void)library;
    (void)directory;
    static Model model;
    return &model;
}

void model_close(Model *model) { (void)model; }

void model_reset(Model *model, History *h)
{
    (void)model;
    *h = (History){0};
}

float model_score(Model *model, History *h, const int16_t pcm[BLOCK])
{
    (void)model;
    (void)h;
    return pcm[0] >= 1000 ? .95f : 0;
}
