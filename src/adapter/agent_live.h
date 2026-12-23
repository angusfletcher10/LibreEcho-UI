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
constexpr unsigned PREPARE_LIMIT = 128; // 2.56 s of locally encoded Opus

// The worker sends optional, lossy reports here. In the reverse direction
// the parent releases locally prepared speech once the track opens, with
// the exact backlog. A full report queue cannot block that direction.
constexpr int REPORT_FD = 3;
struct Grant {
    uint32_t tag, frames;
};
static_assert(sizeof(Grant)==8);
struct Delta {
    uint32_t role = 0; // U or A
    uint32_t dropped = 0;
    int32_t start_ms = -1, end_ms = -1; // Live clock, not the Dot's clock
    char text[1008]{};
};
static_assert(sizeof(Delta)==1024);

// Fixed, content-free markers. Only these codes can cross from the
// network worker into diagnostics. Never forward arbitrary event payloads.
enum class Signal : uint32_t {
    None, Started, Resumed, Paused, Closed, Error,
    Delegation, Superseded, Duplicate, Rejected, Submitted, SubmitFailed,
    ModelStarted, ModelFinished, ModelFailed, Acknowledged,
    Deciding, Decided, Undecided, Denied, ReadTimers, ReadAlarms, ReadVolume,
    ReadRadio, Verified, Unavailable,
    Intent, BadArguments, Waiting, Recorded, Dispatched, Reconciled,
    Uncertain, Replay, StartTimer, CancelTimer, StartAlarm, CancelAlarm,
    PauseRadio, ResumeRadio, StopRadio, LightOn, LightOff, ConfirmLookup
};
struct Notice {
    uint32_t tag = 'E';
    Signal type = Signal::None;
    int32_t value = -1;
    uint32_t dropped = 0;
};
static_assert(sizeof(Notice)==16);

struct Media {
    uint32_t tag = 'M', dropped = 0;
    uint32_t sent = 0, received = 0, lost = 0, late = 0, reordered = 0;
    uint32_t concealed_ms = 0, jitter_ms = 0;
    uint32_t queued_ms = 0, peak_ms = 0, skipped_ms = 0, stalls = 0;
    uint32_t primed_ms = 0, fifo_ms = 0;
    uint32_t mic_peak = 0, mic_rms = 0, limited = 0;
    int32_t first_packet_ms = -1, first_play_ms = -1;
    int32_t offer_ms = -1, exchange_ms = -1, track_ms = -1, events_ms = -1;
    uint32_t batch_ms = 0, batch_send_ms = 0, longest_gap_ms = 0;
    uint32_t fifo_empty = 0, low_ms = 0;
    uint32_t prepared_ms = 0;
    int32_t ice_ms = -1;
    uint32_t padded_ms = 0, trimmed_ms = 0;
    uint32_t events_dropped = 0;
};
static_assert(sizeof(Media)<sizeof(Delta));

struct Standby {
    int64_t first_deadline = 0;
    int64_t paused = 0;
    bool started = false;
    bool resumed = false;
    char speaker = 0;
    Signal signal = Signal::None;

    bool event(const char *json, int64_t now, Delta *delta = nullptr);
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
bool read_private_file(const char *path, char *buffer, size_t capacity);
bool read_key(const char *path, char *key, size_t capacity);
bool exchange(const char *curl_path, const char *offer, char *answer);
} // namespace live
