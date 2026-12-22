#ifndef WAKED_HYBRID_H
#define WAKED_HYBRID_H
#include "../listener.h"
#include "model.h"
#include <condition_variable>
#include <mutex>
#include <stdlib.h>
#include <thread>

class Priority;

/* One block of the selected source, scored on the second thread. */
struct Assist {
    int id, angle;
    bool fresh; /* the model history restarted for this block */
    int16_t pcm[BLOCK];
    float score;
};

/* Circular distance between two bearings in degrees. */
inline int bearing_gap(int a, int b)
{
    int delta = abs(a-b);
    return delta > 180 ? 360-delta : delta;
}

/* The extra stream of the hybrid listener. It picks at most one isolated
 * source while two separated sources compete and scores that source on a
 * second thread with its own model history. */
class Hybrid {
public:
    explicit Hybrid(Model &model);
    ~Hybrid();
    /* Reserve the next five blocks (400 ms) for discovery. */
    void pause() { paused = 5; }
    /* Submit at most one source block. Collect it after the next discovery
     * hop, before submitting any more work. Returns 1 for a submitted job,
     * -1 for a block under load protection, and 0 otherwise. */
    int push(const Listener &p);
    void reset();
    void submit(Priority *batch);
    const Assist &finish();
private:
    struct Source {
        int id, angle, active;
        int16_t pcm[BLOCK];
        float background, rise;
    };
    int choose(const Listener &p);
    void score_source();

    Source source[SOURCES] = {};
    int selected = 0, remaining = 0, paused = 0;
    Model &model;
    History history = {};
    std::mutex lock;
    std::condition_variable changed;
    bool busy = false, stop = false;
    Assist job = {};
    Priority *batch = nullptr;
    std::thread worker; /* last, so it starts with everything above ready */
};
#endif
