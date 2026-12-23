#ifndef WAKED_STOCK_H
#define WAKED_STOCK_H
#include "detect.h"
#include <sys/stat.h>

/* Follow the detected ID for five seconds of incoming audio. A track
 * can move between slots, and a replacement must never inherit focus. */
struct Focus {
    int id = 0;
    uint64_t until = 0;
};

inline Focus wake_focus(int id, uint64_t next)
{
    return Focus{id, next + 5*16000};
}

/* The one-based slot of the followed source in this packet, or zero. */
inline int focus_slot(Focus focus, const Listener *p)
{
    if (focus.id && p->sample < focus.until)
        for (int i = 0; i < p->count; ++i)
            if (p->id[i] == focus.id) return i+1;
    return 0;
}

/* Optional LibreEcho v1 compatibility: the wakeword.sock endpoint of the
 * stock listener. Call serially under the live lock. */
class Stock {
public:
    /* Bind a new socket. Null, with errno set, if the path is taken. */
    static std::unique_ptr<Stock> open(const char *path, const char *tracking, bool call_ring);
    ~Stock();
    void start_capture(uint64_t id) { capture_id = id; }
    /* Accept and answer clients, and stream this packet's command audio.
     * A null packet only serves clients, for use while muted. Returns the
     * one-based source slot actually used for command audio, or zero. */
    int service(const Listener *p);
    /* Count one scored packet and announce its wake, if any. */
    void processed(const Detection *wake);
    void trace(const Detector &detector, const Detection *wake);
    void disconnect();
private:
    enum Mode { REQUEST, EVENTS, AUDIO, TRACE };
    static constexpr int CLIENTS = 12;
    struct Client {
        int fd = -1;
        Mode mode = REQUEST;
        int64_t deadline = 0;
        size_t used = 0;
        char line[256] = {};
    };
    Stock(const char *path, const char *tracking, bool call_ring)
        : path(path), tracking(tracking), call_ring(call_ring) {}
    void broadcast(Mode mode, const void *buf, size_t size);
    void notify(const Detection &hit, const char *model);
    void status(char out[768]) const;
    void command(Client &c);

    int fd = -1;
    const char *path;
    const char *tracking;
    bool call_ring;
    struct stat node = {};
    Client clients[CLIENTS];
    uint64_t next = 0, frames = 0, detections = 0, capture_id = 0;
    Focus focus;
    int sources = 0;
    bool conversation = false;
    int64_t capture = 0, inference = 0;
};
#endif
