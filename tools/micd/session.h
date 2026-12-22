#ifndef MICD_SESSION_H
#define MICD_SESSION_H
#include "beam.h"
typedef struct {
    Mic mics[MICS];
    int count, samples, frames;
    int live, enrollment;
    float threshold;
    uint8_t *raw;
    Audio *audio;
    Frame *events;
} Session;

int save_session(const Session *s, const char *directory);
#endif
