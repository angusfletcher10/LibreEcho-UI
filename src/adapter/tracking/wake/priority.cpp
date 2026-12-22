#include "priority.h"
#include "hybrid.h"
#include <algorithm>
#include <string.h>

void Priority::reset()
{
    // Keep the long-running direction penalty, never audio across a call.
    for (auto &s : tracks) s = Track{};
    latest = {};
    paused = remaining = 0;
}

void Priority::retire(const Listener &p)
{
    for (Track &s : tracks) {
        if (!s.id || std::find(p.id,p.id+p.count,s.id) != p.id+p.count) continue;
        if (s.id == latest.id) latest.hold = 0;
        s = Track{};
    }
}

void Priority::append(const Listener &p)
{
    for (int i=0; i<p.count; ++i) {
        Track *s = nullptr;
        for (Track &candidate : tracks) {
            if (candidate.id == p.id[i]) { s = &candidate; break; }
            if (!candidate.id) s = &candidate;
        }
        s->id = p.id[i];
        Audio &b = s->queue[p.sample/BLOCK%QUEUE];
        b.angle = p.angle[i];
        memcpy(b.pcm+p.sample%BLOCK,p.pcm[i],sizeof(p.pcm[i]));
    }
}

/* Discovery arrives one hop later. Use its reported bearing for the block
 * just completed, before putting the next hop into the circular buffer. */
int Priority::prepare(const Listener &p)
{
    constexpr double activity = 32768.0 * 32768.0 * 1e-8; // -80 dBFS
    tick = p.sample/BLOCK;
    bool busy[360] = {};
    for (Track &s : tracks) {
        if (!s.id) continue;
        Audio &b = s.queue[(tick-1)%QUEUE];
        double power = 0;
        for (int16_t x : b.pcm) power += x*x;
        power /= BLOCK;
        if (power >= activity) {
            for (int j=-10; j<=10; ++j) busy[(b.angle+j+360)%360] = true;
            s.active = 5;
        } else if (s.active) --s.active;
        s.rise = power/(32*32+s.background);
        s.background += .08f*(power-s.background);
        if (s.queued < QUEUE) ++s.queued;
        else ++s.overflow;
    }
    /* Retain directional activity across ID churn, never acoustic history. */
    for (int i=0; i<360; ++i)
        age[i] = std::clamp(age[i]+(busy[i] ? 1 : -1),0,PERSIST);

    int previous = latest.id, hold = latest.hold;
    latest = {};
    int best = -1, current = -1, rising = -1;
    float highest = 0, onset = 0;
    for (int i=0; i<SOURCES; ++i) {
        Track &s = tracks[i];
        if (!s.id) continue;
        Audio &b = s.queue[(tick-1)%QUEUE];
        float weight = 1.f/(1.f+9.f*age[b.angle]/PERSIST);
        int gap = bearing_gap(b.angle,p.bearing);
        const char *status = gap <= COVERED ? "covered" : !s.active ? "quiet" :
                             paused ? "paused" : "waiting";
        latest.candidates[latest.count++] = {s.id,gap,s.active>0,1-weight,status};
        b.eligible = gap > COVERED && s.active;
        if (paused) {
            /* Shed work under load. Do not replay the skipped audio in
             * another burst or bridge evidence across the missing blocks. */
            s.queued = s.overflow = s.waiting = 0;
            s.started = false;
            continue;
        }
        if (!b.eligible) { s.waiting = 0; continue; }
        if (s.id == previous) current = i;
        s.waiting = std::min(s.waiting+1,60);
        float priority = s.waiting*weight*std::clamp(s.rise,1.f,2.f);
        if (s.rise >= 4 && priority > onset) { onset = priority; rising = i; }
        if (priority > highest) { highest = priority; best = i; }
    }
    if (paused) { --paused; return -1; }
    if (hold && current >= 0) {
        best = current;
        latest.hold = hold-1;
    } else {
        // Alternating cold histories never get through the five-block
        // warm-up on the Dot. Give a source a word-length turn, allowing
        // a new onset to interrupt a steady background.
        if (current >= 0 && remaining) best = current;
        if (rising >= 0 && (current < 0 || tracks[current].rise < 4)) best = rising;
    }
    if (best < 0) return 0;
    if (best != current || (!remaining && !hold)) remaining = 12;
    if (remaining) --remaining;
    Track &s = tracks[best];
    // Avoid a catch-up burst when inference is already behind.
    // Keep the most recent contiguous suffix and restart after a gap.
    if (s.queued > limit) {
        s.overflow += s.queued-limit;
        s.queued = limit;
    }
    latest.slot = best;
    latest.id = s.id;
    for (int i=0; i<latest.count; ++i)
        if (latest.candidates[i].id == s.id) latest.candidates[i].status = "selected";
    latest.fresh = !s.started || s.overflow;
    latest.skipped = s.overflow;
    latest.calls = s.queued;
    s.waiting = s.queued = s.overflow = 0;
    s.started = true;
    return latest.calls;
}

void Priority::score(Model &model)
{
    Track &s = tracks[latest.slot];
    if (latest.fresh) model.reset(s.history);
    for (int i=0; i<latest.calls; ++i) {
        Audio &b = s.queue[(tick-latest.calls+i)%QUEUE];
        b.score = model.score(s.history,b.pcm);
        /* Only eligible blocks vote. Account for subsequent blocks already
         * in this batch when reserving the next two turns. */
        if (!b.eligible) b.score = 0;
        int remaining = latest.calls-i-1;
        if (b.score >= .20f && remaining < 2) latest.hold = 2-remaining;
    }
}

const Priority::Audio &Priority::result(int index) const
{
    return tracks[latest.slot].queue[(tick-latest.calls+index)%QUEUE];
}
