#ifndef WAKED_MODEL_H
#define WAKED_MODEL_H
#include <stdint.h>

enum { BLOCK = 1280, OVERLAP = 480, MEL = 76*32, EMB = 16*96 };

/* Weights are shared. All temporal state, including the 30 ms overlap,
 * belongs to exactly one stream. */
typedef struct {
    float mel[MEL], features[EMB], tail[OVERLAP];
    int frames;
} History;

typedef struct Model Model;
Model *model_open(const char *library, const char *directory);
void model_close(Model *model);
void model_reset(Model *model, History *h);
float model_score(Model *model, History *h, const int16_t pcm[BLOCK]);
#endif
