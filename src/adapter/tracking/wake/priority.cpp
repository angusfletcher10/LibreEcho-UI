#include "priority.h"
#include <algorithm>
#include <string.h>

Priority::Priority(Model &model)
    : workers{InferenceWorker([this,&model] { score(model,0); },2),
              InferenceWorker([this,&model] { score(model,1); },3)} {}

void Priority::reset()
{
    // Keep the long-running direction penalty, never audio across a call.
    for (auto &s : tracks) s = Track{};
    latest = {};
    paused = 0;
}

void Priority::retire(const Listener &p)
{
    for (Track &s : tracks) {
        if (!s.id || std::find(p.id,p.id+p.count,s.id) != p.id+p.count) continue;
        for (auto &job : latest.jobs) if (s.id == job.id) job = {};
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

    const Turn previous = latest;
    latest = {};
    float rank[SOURCES] = {};
    int chosen[LANES] = {-1,-1};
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
        s.waiting = std::min(s.waiting+1,60);
        rank[i] = s.waiting*weight*std::clamp(s.rise,1.f,2.f);
    }
    if (paused) { --paused; return -1; }

    // Preserve both IDs across slot reordering. Fill a free lane before
    // displacing either listener, and rotate at most one per block.
    for (int j=0; j<LANES; ++j) {
        const auto &old = previous.jobs[j];
        if (old.id && rank[old.slot] && tracks[old.slot].id == old.id)
            chosen[j] = old.slot;
    }
    auto waiting = [&](bool onset) {
        int best = -1;
        for (int i=0; i<SOURCES; ++i) {
            if (!rank[i] || chosen[0]==i || chosen[1]==i) continue;
            if (onset && tracks[i].rise < 4) continue;
            if (best<0 || rank[i]>rank[best]) best = i;
        }
        return best;
    };
    if (chosen[0]<0 || chosen[1]<0) {
        for (int &i : chosen) if (i<0) i = waiting(false);
    } else {
        int next = waiting(true);
        bool onset = next>=0;
        if (!onset) next = waiting(false);
        if (next>=0) {
            int replace = -1;
            for (int j=0; j<LANES; ++j) {
                const auto &old = previous.jobs[j];
                if (old.hold) continue;
                if (old.remaining && !(onset && tracks[old.slot].rise<4)) continue;
                if (replace<0 || rank[chosen[j]]<rank[chosen[replace]]) replace = j;
            }
            if (replace>=0 && (onset || rank[next]>rank[chosen[replace]]))
                chosen[replace] = next;
        }
    }

    int calls = 0;
    for (int lane=0; lane<LANES; ++lane) {
        int i = chosen[lane];
        if (i<0) continue;
        Track &s = tracks[i];
        const auto &old = previous.jobs[lane];
        Selection &job = latest.jobs[lane];
        job.slot = i;
        job.id = s.id;
        job.remaining = old.id==s.id ? std::max(0,old.remaining-1) : 11;
        if (old.id==s.id && old.hold) job.hold = old.hold-1;
        for (int j=0; j<latest.count; ++j)
            if (latest.candidates[j].id==s.id) latest.candidates[j].status = "selected";
        job.calls = std::min(s.queued,limit);
        job.skipped = s.overflow+s.queued-job.calls;
        job.fresh = !s.started || job.skipped;
        calls += job.calls;
        s.waiting = s.queued = s.overflow = 0;
        s.started = true;
    }
    // Each worker owns a distinct track until both have finished.
    for (int j=0; j<LANES; ++j)
        if (latest.jobs[j].calls) workers[j].submit();
    return calls;
}

void Priority::finish()
{
    for (auto &worker : workers) worker.finish();
}

void Priority::score(Model &model, int lane)
{
    Selection &job = latest.jobs[lane];
    Track &s = tracks[job.slot];
    if (job.fresh) model.reset(s.history);
    for (int i=0; i<job.calls; ++i) {
        Audio &b = s.queue[(tick-job.calls+i)%QUEUE];
        b.score = model.score(s.history,b.pcm);
        /* Only eligible blocks vote. Account for subsequent blocks already
         * in this batch when reserving the next two turns. */
        if (!b.eligible) b.score = 0;
        int remaining = job.calls-i-1;
        if (b.score >= .20f && remaining < 2) job.hold = 2-remaining;
    }
}

const Priority::Audio &Priority::result(int lane, int index) const
{
    const auto &job = latest.jobs[lane];
    return tracks[job.slot].queue[(tick-job.calls+index)%QUEUE];
}
