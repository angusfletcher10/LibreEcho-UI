#ifndef WAKED_PRIORITY_H
#define WAKED_PRIORITY_H
#include "../listener.h"
#include "model.h"

struct CandidateTrace {
    int id, gap, active;
    float penalty;
    const char *status;
};

/* Experimental extra listener. The reader accumulates each ID independently.
 * At a block boundary the worker owns the selected queue until finish(). */
class Priority {
public:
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
    void score(Model &model);
    const Audio &result(int index) const;
    void budget(unsigned queued) { limit = queued >= 3 ? 1 : QUEUE; }
    void pause() { paused = 5; }

    struct Turn {
        int slot, id, calls, skipped, hold, count;
        bool fresh;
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
    int paused = 0, limit = QUEUE, remaining = 0;
    uint64_t tick = 0;
    Turn latest = {};
};
#endif
