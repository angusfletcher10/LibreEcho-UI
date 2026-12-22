#ifndef MICD_SESSION_H
#define MICD_SESSION_H
#include "beam.h"
#include <vector>

/* One bounded recording or replay, with everything the report needs. */
struct Session {
    Mic mics[MICS] = {};
    int count = 0, samples = 0, frames = 0;
    bool live = false, enrollment = false;
    float threshold = .82f;
    std::vector<uint8_t> raw;
    std::vector<Audio> audio;
    std::vector<Frame> events;
};

/* Write the session to a new, owner-only directory. Returns -1 with errno
 * set and leaves no files behind on failure. */
int save_session(const Session &s, const char *directory);
#endif
