/* Deterministic overload test. The trained network runs in check_listener.
 * Here an isolated stream needs four contiguous blocks to score highly. */
#include "wake/stock.h"
#include <assert.h>
#include <string.h>

struct Stub final : Model {
    void reset(History &h) const override { h = History{}; }
    float score(History &h, const int16_t pcm[BLOCK]) override
    {
        return ++h.frames >= 4 && pcm[0] != 0 ? .95f : 0;
    }
};

int main()
{
    Stub model;
    Detector d(model);
    Listener p = {};
    p.count = 2;
    p.id[0] = 12, p.id[1] = 13;
    p.angle[0] = 20, p.angle[1] = 170;
    for (int i = 0; i < LISTENER_HOP; ++i) {
        p.pcm[0][i] = 1200;
        p.pcm[1][i] = 200;
    }
    int wakes = 0, woken = 0;
    for (; p.sample <= 16*BLOCK; p.sample += LISTENER_HOP) {
        /* The third side block is still outstanding. The guard must
         * finish that job, then skip exactly five more blocks. */
        d.backlog(p.sample == 3*BLOCK ? 8 : 0);
        std::optional<Detection> wake = d.feed(p);
        if (p.sample == 8*BLOCK) {
            Work w = d.work();
            assert(w.discovery == 8 && w.extra == 3 && w.guarded == 5);
        }
        if (wake) {
            ++wakes;
            woken = wake->source_id;
            /* The new stream starts at block 9. Support at 12 and 13,
             * followed by two arbitration blocks, permits a wake at 15. */
            assert(p.sample == 15*BLOCK);
            assert(wake->source_id == 12 && !strcmp(wake->path,"source"));
            assert(wake->angle == 20 && !wake->held);
        }
    }
    Work w = d.work();
    assert(w.discovery == 16 && w.extra == 11 && w.starts == 2 && wakes == 1);
    /* The display and command audio follow the same ID across movement,
     * slot reuse and expiry. A direction alone never selects a source. */
    Focus focus = wake_focus(woken,p.sample);
    assert(focus_slot(focus,&p) == 1);
    p.id[0] = 17;
    assert(focus_slot(focus,&p) == 0);
    p.id[1] = 12;
    assert(focus_slot(focus,&p) == 2);
    assert(focus_slot(wake_focus(0,p.sample),&p) == 0);
    p.sample += 5*16000;
    assert(focus_slot(focus,&p) == 0);
    return 0;
}
