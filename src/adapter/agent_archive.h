#pragma once

#include "tracking/listener.h"
#include <stddef.h>

#ifndef LE_AGENT_CONVERSATIONS
#define LE_AGENT_CONVERSATIONS "/data/libreecho/agentd/conversations.jsonl"
#endif

namespace archive {
constexpr unsigned MAX_FRAMES = 120*16000;
struct Recording {
    int16_t *stereo = nullptr;
    unsigned frames = 0, rendered = 0;
    uint8_t present[MAX_FRAMES/LISTENER_HOP/8+1]{};
    uint64_t emitted = 0, capture = 0, next = 0;
    uint8_t angle = 0, mode = 0;
    int fd = -1;
    CallRender block{};
    size_t used = 0;

    void start(int socket, uint64_t id, uint64_t sample);
    void mic(uint64_t sample, const int16_t *pcm);
    void receive(void (*mark)(int, const char *, int));
    void stop();
};

struct Entry {
    long long started, capture, trigger;
    const char *summary, *deltas, *events;
    unsigned delta_bytes, event_bytes, dropped;
    const char *omit;  // Set when saving audio is prohibited.
};

// Called only after capture and playback have released their streams.
void recover();
bool save(const Entry &entry, const Recording &recording);
} // namespace archive
