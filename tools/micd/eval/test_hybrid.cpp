/* Deterministic scheduling tests. The trained network runs in check_listener.
 * Here an isolated stream needs four contiguous blocks to score highly. */
#include "wake/stock.h"
#include <assert.h>
#include <string.h>

struct Stub final : Model {
    bool immediate = false;
    void reset(History &h) const override { h = History{}; }
    float score(History &h, const int16_t pcm[BLOCK]) override
    {
        if (immediate) return pcm[0] >= 1000 ? .95f : 0;
        return ++h.frames >= 4 && pcm[0] != 0 ? .95f : 0;
    }
};

/* Advance one block and its Discovery lookahead. A change of packet
 * supplies the first hop of the following block, including slot swaps. */
struct Trial {
    Stub model;
    Detector detector{model,nullptr,true};
    std::optional<Detection> wake;

    DetectorTrace step(Listener p, int bearing, const Listener *next = nullptr)
    {
        uint64_t start = detector.work().discovery*BLOCK;
        for (int i = start ? LISTENER_HOP : 0; i < BLOCK; i += LISTENER_HOP) {
            p.sample = start+i;
            auto early = detector.feed(p);
            assert(!early);
        }
        if (next) p = *next;
        p.sample = start+BLOCK;
        p.bearing = bearing;
        wake = detector.feed(p);
        return detector.trace();
    }
};

static Listener single(int id, int angle, int level)
{
    Listener p = {};
    p.count = 1;
    p.id[0] = id;
    p.angle[0] = angle;
    for (auto &x : p.pcm[0]) x = level;
    return p;
}

static void activity()
{
    /* Straddle -80 dBFS, 3.2768 PCM units RMS, by one sample per hop. */
    Listener below = single(1,90,3);
    for (int i=0; i<63; ++i) below.pcm[0][i] = 4;
    Listener above = below;
    above.pcm[0][63] = 4;
    Trial t;
    auto silent = t.step(below,0,&above);
    assert(!silent.source && !strcmp(silent.candidates[0].status,"quiet"));
    auto audible = t.step(above,0,&below);
    assert(audible.source && audible.candidates[0].penalty > 0);
    for (int i=0; i<4; ++i) {
        auto trailing = t.step(below,0);
        assert(trailing.source);
    }
    auto quiet = t.step(below,0);
    assert(!quiet.source && !quiet.candidates[0].active && !quiet.candidates[0].penalty);
}

static void coverage()
{
    Trial t;
    t.model.immediate = true;
    Listener p = single(1,350,1400);
    auto covered = t.step(p,10);
    assert(!covered.source && covered.candidates[0].gap == 20);
    auto outside = t.step(p,11);
    assert(outside.source && outside.source->support == 1 && outside.hold == 2);
    auto again = t.step(p,10);
    assert(!again.source && !again.hold);
    for (int i=0; i<8; ++i) t.step(p,10);
    auto resume = t.step(p,11);
    assert(resume.calls == 2 && resume.skipped == 8 && resume.source->support == 1);
}

static void rotation()
{
    Trial t;
    t.model.immediate = true;
    Listener p = single(1,45,100);
    p.count = 2;
    p.id[1] = 2;
    p.angle[1] = 145;
    for (auto &x : p.pcm[1]) x = 1400;
    Listener swap = single(2,145,100);
    swap.count = 2;
    swap.id[1] = 1;
    swap.angle[1] = 45;
    for (auto &x : swap.pcm[1]) x = 1400;
    auto first = t.step(p,0,&swap);
    assert(first.source && first.source->id == 2 && first.hold == 2);
    for (auto &x : p.pcm[1]) x = 100;
    auto second = t.step(swap,0,&p);
    assert(second.source && second.source->id == 2 && second.hold == 1);
    auto third = t.step(p,0);
    assert(third.source && third.source->id == 2 && !third.hold);
    /* Steady rivals rotate after a word-length turn. Expired evidence
     * from ID 1's second block must not count when it gets selected. */
    for (int i=3; i<12; ++i) {
        auto steady = t.step(p,0);
        assert(steady.source && steady.source->id == 2);
    }
    Listener louder = p;
    for (auto &x : louder.pcm[1]) x = 2000;
    auto rotate = t.step(p,0,&louder);
    assert(rotate.source && rotate.source->id == 1 && rotate.calls == 2 && rotate.skipped == 11);
    assert(!rotate.source->support);
    /* A fresh onset can interrupt the turn. */
    auto onset = t.step(louder,0);
    assert(onset.source && onset.source->id == 2 && onset.hold == 2);
}

static void persistence()
{
    Trial t;
    Listener tv = single(44,357,100), replacement = single(50,2,100);
    auto start = t.step(tv,220);
    for (int i=0; i<373; ++i) t.step(tv,220);
    auto sustained = t.step(tv,220);
    assert(start.candidates[0].penalty < sustained.candidates[0].penalty);
    Listener pair = replacement;
    pair.count = 2;
    pair.id[1] = 61;
    pair.angle[1] = 120;
    for (auto &x : pair.pcm[1]) x = 100;
    t.step(tv,220,&pair);
    auto newcomer = t.step(pair,220);
    assert(newcomer.source && newcomer.source->id == 61 && newcomer.calls == 1);
    for (int i=0; i<newcomer.count; ++i) {
        auto s = newcomer.candidates[i];
        assert(s.id == 50 ? s.penalty == .9f : s.penalty < .05f);
    }
    auto resume = t.step(pair,220,&replacement);
    assert(resume.source && resume.source->id == 50 && resume.calls == 2);
    Listener silence = single(50,2,0);
    t.step(replacement,220,&silence);
    for (int i=0; i<374; ++i) t.step(silence,220);
    auto quiet = t.step(silence,220);
    assert(!quiet.source && !quiet.candidates[0].penalty);
}

static void priority_overload()
{
    Trial t;
    Listener p = single(42,30,1400);
    for (int i=1; i<=14; ++i) {
        t.detector.backlog(i == 3 ? 8 : 0);
        auto trace = t.step(p,100);
        if (i >= 3 && i <= 7) assert(!trace.source && !strcmp(trace.candidates[0].status,"paused"));
        if (i == 8) assert(trace.calls == 1 && !trace.source->score);
        if (i < 14) assert(!t.wake);
    }
    Work w = t.detector.work();
    assert(w.discovery == 14 && w.extra == 9 && w.guarded == 5 && w.starts == 2);
    assert(t.wake && t.wake->source_id == 42 && !strcmp(t.wake->path,"source"));
    assert(t.wake->sample == 11*BLOCK && t.wake->emitted == 14*BLOCK+LISTENER_HOP);
    assert(t.detector.trace().lockout == t.wake->sample+28000);

    /* Under pressure, resume with the newest block only. Do not bridge
     * the discarded audio with the previous model history. */
    for (int i=0; i<4; ++i) t.step(p,30);
    t.detector.backlog(4);
    auto resumed = t.step(p,100);
    assert(resumed.calls == 1 && resumed.skipped == 4 && !resumed.source->score);
}

static void conversation(bool priority)
{
    Stub model;
    Detector d(model,nullptr,priority);
    Listener p = single(42,90,1400);
    p.count = 2;
    p.id[1] = 43;
    p.angle[1] = 180;
    for (auto &x : p.pcm[1]) x = 200;
    for (auto &x : p.discovery) x = 1400;
    auto advance = [&](uint64_t end) {
        for (; p.sample <= end; p.sample += LISTENER_HOP)
            assert(!d.feed(p));
    };
    // A call interrupts a pending wake. Neither a centre nor a
    // directional session may leak its scores into the next turn.
    advance(5*BLOCK);
    assert(d.trace().decide);
    Work before = d.work();
    assert(before.discovery && before.extra);
    p.call = CALL_CENTER;
    advance(9*BLOCK);
    assert(d.trace().conversation && !d.trace().decide && !d.trace().scored);
    p.call = 18;
    advance(13*BLOCK+LISTENER_HOP);
    assert(d.work().discovery == before.discovery && d.work().extra == before.extra);
    p.call = CALL_IDLE;
    advance(14*BLOCK);
    assert(!d.trace().conversation && !d.trace().scored);
    advance(15*BLOCK);
    auto resumed = d.trace();
    assert(resumed.scored && !resumed.discovery.score && !resumed.discovery.support);
    assert(resumed.source && !resumed.source->score && !resumed.source->support);
    assert(d.work().discovery == before.discovery+1);
}

int main()
{
    conversation(false);
    conversation(true);
    activity();
    coverage();
    rotation();
    persistence();
    priority_overload();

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
