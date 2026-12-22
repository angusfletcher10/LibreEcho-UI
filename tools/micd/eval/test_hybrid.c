/* Deterministic overload test. The trained network runs in check_listener.
 * Here an isolated stream needs four contiguous blocks to score highly. */
#include "wake/stock.h"
#include <assert.h>
#include <string.h>

void model_reset(Model *m, History *h)
{
    (void)m;
    *h = (History){0};
}

float model_score(Model *m, History *h, const int16_t pcm[BLOCK])
{
    (void)m;
    return ++h->frames >= 4 && pcm[0] != 0 ? .95f : 0;
}

int main(void)
{
    Detector *d = detector_new(NULL,NULL,NULL);
    assert(d);
    Listener p = {.count=2,.id={12,13},.angle={20,170}};
    for (int i = 0; i < LISTENER_HOP; ++i) {
        p.pcm[0][i] = 1200;
        p.pcm[1][i] = 200;
    }
    Detection wake;
    int wakes = 0;
    for (; p.sample <= 16*BLOCK; p.sample += LISTENER_HOP) {
        /* The third side block is still outstanding. The guard must
         * finish that job, then skip exactly five more blocks. */
        detector_backlog(d,p.sample == 3*BLOCK ? 8 : 0);
        int woke = detector_feed(d,&p,&wake);
        if (p.sample == 8*BLOCK) {
            Work w = detector_work(d);
            assert(w.discovery == 8 && w.extra == 3 && w.guarded == 5);
        }
        if (woke) {
            ++wakes;
            /* The new stream starts at block 9. Support at 12 and 13,
             * followed by two arbitration blocks, permits a wake at 15. */
            assert(p.sample == 15*BLOCK);
            assert(wake.source_id == 12 && !strcmp(wake.path,"source"));
            assert(wake.angle == 20 && !wake.held);
        }
    }
    Work w = detector_work(d);
    assert(w.discovery == 16 && w.extra == 11 && w.starts == 2 && wakes == 1);
    /* The display and command audio follow the same ID across movement,
     * slot reuse and expiry. A direction alone never selects a source. */
    Focus focus = wake_focus(wake.source_id,p.sample);
    assert(focus_slot(focus,&p) == 1);
    p.id[0] = 17;
    assert(focus_slot(focus,&p) == 0);
    p.id[1] = 12;
    assert(focus_slot(focus,&p) == 2);
    assert(focus_slot(wake_focus(0,p.sample),&p) == 0);
    p.sample += 5*16000;
    assert(focus_slot(focus,&p) == 0);
    detector_free(d);
    return 0;
}
