#ifndef WAKED_PRIORITY_H
#define WAKED_PRIORITY_H
#include "../listener.h"
#include "hybrid.h"

struct CandidateTrace {
    int id, gap, active;
    float penalty;
    const char *status;
};

/* Experimental extra listener. The reader accumulates each ID independently.
 * At a block boundary the worker owns the selected queue until finish(). */
class Priority {
public:
    static constexpr int LANES = 2;
    explicit Priority(Model &model);
    struct Audio {
        int16_t pcm[BLOCK];
        int angle;
        bool eligible;
        float score;
    };
    void reset();
    void retire(const Listener &p);
    void append(const Listener &p);
    int prepare(const Listener &p);
    void finish();
    const Audio &result(int lane, int index) const;
    void budget(unsigned queued) { limit = queued >= 3 ? 1 : QUEUE; }
    void pause() { paused = 5; }

    struct Selection {
        int slot, id, calls, skipped, hold, remaining;
        bool fresh;
    };
    struct Turn {
        Selection jobs[LANES];
        int count;
        CandidateTrace candidates[SOURCES];
    };
    const Turn &turn() const { return latest; }
private:
    static constexpr int QUEUE = 2, PERSIST = 375, COVERED = 20;
    struct Track {
        int id, active, waiting, queued, overflow;
        float background, rise;
        bool started;
        History history;
        Audio queue[QUEUE];
    };
    Track tracks[SOURCES] = {};
    int age[360] = {};
    int paused = 0, limit = QUEUE;
    uint64_t tick = 0;
    Turn latest = {};
    void score(Model &model, int lane);
    InferenceWorker workers[LANES];
};
#endif
