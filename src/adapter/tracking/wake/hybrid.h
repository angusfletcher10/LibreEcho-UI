#ifndef WAKED_HYBRID_H
#define WAKED_HYBRID_H
#include "../listener.h"
#include "model.h"
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stdlib.h>
#include <thread>

/* Linux Dot priority layout. On hosts with a different allowed CPU set,
 * leave placement to the scheduler. Only inference threads call this. */
void pin_inference(int cpu);

class InferenceWorker {
public:
    explicit InferenceWorker(std::function<void()> score, int cpu = 0);
    ~InferenceWorker();
    void submit();
    void finish();
private:
    void run(int cpu);
    std::function<void()> score;
    std::mutex lock;
    std::condition_variable changed;
    bool busy = false, stop = false;
    std::thread worker;
};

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
    /* Reserve the next five blocks (400 ms) for discovery. */
    void pause() { paused = 5; }
    /* Submit at most one source block. Collect it after the next discovery
     * hop, before submitting any more work. Returns 1 for a submitted job,
     * -1 for a block under load protection, and 0 otherwise. */
    int push(const Listener &p);
    void reset();
    const Assist &finish();
private:
    struct Source {
        int id, angle, active;
        int16_t pcm[BLOCK];
        float background, rise;
    };
    int choose(const Listener &p);

    Source source[SOURCES] = {};
    int selected = 0, remaining = 0, paused = 0;
    History history = {};
    Assist job = {};
    InferenceWorker worker; /* join before releasing the input and history */
};
#endif
