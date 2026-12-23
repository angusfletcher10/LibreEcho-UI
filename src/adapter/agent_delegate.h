#pragma once
#include "agent_live.h"
#include <atomic>
#include <pthread.h>

namespace live {

constexpr int CONTEXT_LIMIT = 8;
constexpr int REQUEST_LIMIT = 32;
constexpr size_t MAX_ID = 96;
constexpr size_t MAX_REPLY = 481;
struct Turn {
    char role = 0;
    bool valid = true;
    char text[2048]{};
};
struct Conversation {
    Turn turns[CONTEXT_LIMIT]{};
    int count = 0;
    void append(const Delta &part);
    bool messages(char *out, size_t capacity) const;
};

// One immutable snapshot per request. Only the network thread touches
// answer. The media loop can invalidate the snapshot without taking a lock.
enum class Gate { Closed, Waiting, Ready, Prepared, Cleared, Sent, Cancelled };
struct Task {
    const char *curl = nullptr;
    char id[MAX_ID]{};
    int number = 0, revision = 0;
    Conversation history;
    Turn request;
    bool hold_write = false;
    char answer[MAX_REPLY]{};
    std::atomic<Gate> gate{Gate::Closed};
    std::atomic<bool> cancelled{false}, done{false};
    std::atomic<int> posted{0};
    Signal changes[16]{};

    void note(Signal signal);
    bool wait_for_turn();
    bool prepare_dispatch();
    bool claim_dispatch();
    void answer_question();
    void run();
};

enum class Endpoint { Responses, Decisions };
bool post(Task &task, Endpoint endpoint, const char *body, char *reply, size_t capacity);
bool response_text(const char *json, char (&answer)[MAX_REPLY]);

// Used only by the per-call process. All methods run on the media thread.
// A new process and therefore an empty conversation starts on every wake.
class Delegate {
    void *owner = nullptr;
    void (*notice)(void *,Signal,int) = nullptr;
    bool (*send)(void *,const char *) = nullptr;
    const char *curl = nullptr;
    Conversation history;
    Turn request;
    int64_t waiting_since = 0;
    char ids[REQUEST_LIMIT][MAX_ID]{};
    int seen = 0, current = 0, revision = 0, used = 0, delivered = 0;
    int last_offset = -1, used_until = -1, reply_end = -1;
    int input_end = -1; // Includes timed gaps with missing caller text.
    bool untimed_gap = false;
    Delta last_user;
    bool awaiting_ack[REQUEST_LIMIT]{};
    int64_t received = 0, changed = 0;
    bool active = false, hold_write = false;
    Task job;
    pthread_t worker{};

    void finish(const char *result);
    void created(const char *event, int64_t now);
    void update();
    void stop();
public:
    void init(const char *path, void *context, void (*progress)(void *,Signal,int),
              bool (*submit)(void *,const char *));
    void ingest(const char *event, Signal signal, const Delta &part, int64_t now);
    void advance(int64_t now);
    void cancel();
    bool busy() const { return active || current; }
};

} // namespace live
