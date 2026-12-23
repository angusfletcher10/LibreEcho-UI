#pragma once

#include <stddef.h>
#include <stdint.h>

#ifndef LE_AGENT_KEY
#define LE_AGENT_KEY "/data/libreecho/agentd/openai.key"
#endif
#ifndef LE_AGENT_RTC
#define LE_AGENT_RTC "/run/libreecho/features/assistant/root/usr/local/libexec/libreecho-agent-webrtc"
#endif

namespace live {
constexpr size_t SDP_SIZE = 16384;
constexpr int FRAME = 320; // 20 ms at the capture rate
constexpr int START_MS = 6000;

struct Standby {
    int64_t first_deadline = 0;
    int64_t paused = 0;
    bool started = false;
    bool resumed = false;
    char speaker = 0;

    bool event(const char *json, int64_t now);
    bool expired(int64_t now, int64_t playback_until) const {
        if (!resumed && now >= first_deadline) return true;
        // Media and control travel independently. Allow late audio and a
        // resume during drain before closing the microphone.
        // Some peers continue sending silent RTP after a pause.
        return paused && now >= paused+300 &&
            (now >= playback_until+100 || now >= paused+1500);
    }
};

bool request_body(const char *offer, char *out, size_t capacity);
bool read_answer(const char *body, size_t length, char *sdp);
bool read_key(const char *path, char *key, size_t capacity);
bool exchange(const char *curl_path, const char *offer, char *answer);
} // namespace live
