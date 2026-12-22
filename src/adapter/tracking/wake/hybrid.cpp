#include "hybrid.h"
#include "priority.h"
#include <string.h>

/* A stream can become a candidate only while two separated sources have
 * recent energy. Prefer an emerging voice to the loudest sustained sound. */
int Hybrid::choose(const Listener &p)
{
    int best = -1, current = -1;
    float priority = 0;
    for (int i = 0; i < SOURCES; ++i) {
        Source *s = &source[i];
        if (!s->id) continue;
        if (s->id == selected) current = i;
        float power = 0;
        for (int j = 0; j < BLOCK; ++j) {
            float x = s->pcm[j];
            power += x*x;
        }
        power /= BLOCK;
        if (power >= 32*32) s->active = 3;
        else if (s->active) --s->active;
        s->rise = power/(32*32+s->background);
        s->background += .08f*(power-s->background);
    }
    for (int i = 0; i < SOURCES; ++i) {
        Source *s = &source[i];
        if (!s->active || s->rise < 1.5f) continue;
        bool rival = false;
        for (int j = 0; j < SOURCES; ++j)
            if (source[j].active && bearing_gap(s->angle,source[j].angle) >= 40)
                rival = true;
        if (!rival) continue;
        float weight = s->rise;
        for (int k = 0; k < 3 && p.growth[k]; ++k)
            if (bearing_gap(s->angle,10*(p.growth[k]-1)) <= 20) {
                weight *= 4-k;
                break;
            }
        if (weight > priority) {
            priority = weight;
            best = i;
        }
    }
    /* Keep a contiguous 1.28 s window through pauses and classifier lag.
     * Never splice audio from another ID into a running classifier. */
    if (current >= 0 && remaining) {
        --remaining;
        return current;
    }
    if (best >= 0) remaining = 15;
    return best;
}

/* Sessions and immutable weights are shared with the discovery listener.
 * The assistant thread owns its own feature history and one input block. */
void Hybrid::score_source()
{
    std::unique_lock guard(lock);
    while (!stop) {
        if (!busy) {
            changed.wait(guard);
            continue;
        }
        guard.unlock();
        if (batch) batch->score(model);
        else {
            if (job.fresh) model.reset(history);
            job.score = model.score(history,job.pcm);
        }
        guard.lock();
        busy = false;
        changed.notify_one();
    }
}

Hybrid::Hybrid(Model &model) : model(model), worker(&Hybrid::score_source,this) {}

Hybrid::~Hybrid()
{
    {
        std::lock_guard guard(lock);
        stop = true;
        changed.notify_one();
    }
    worker.join();
}

int Hybrid::push(const Listener &p)
{
    /* Retire lost IDs before allocating slots, including mid-block swaps. */
    for (int i = 0; i < SOURCES; ++i) {
        Source *s = &source[i];
        if (!s->id) continue;
        bool found = false;
        for (int j = 0; j < p.count; ++j) found |= p.id[j] == s->id;
        if (!found) *s = Source{};
    }
    for (int i = 0; i < p.count; ++i) {
        Source *s = nullptr;
        for (int j = 0; j < SOURCES; ++j) {
            if (source[j].id == p.id[i]) { s = &source[j]; break; }
            if (!source[j].id) s = &source[j];
        }
        s->id = p.id[i];
        s->angle = p.angle[i];
        memcpy(s->pcm+p.sample%BLOCK,p.pcm[i],sizeof(p.pcm[i]));
    }
    if ((p.sample+LISTENER_HOP)%BLOCK) return 0;
    int index = choose(p);
    /* Keep estimating competition during a pause. Force a cold start on
     * resume so a gap can never join evidence across missing blocks. */
    if (paused) {
        --paused;
        selected = remaining = 0;
        return -1;
    }
    if (index < 0) {
        selected = remaining = 0;
        return 0;
    }
    const Source *s = &source[index];
    job.fresh = s->id != selected;
    job.id = selected = s->id;
    job.angle = s->angle;
    memcpy(job.pcm,s->pcm,sizeof(job.pcm));
    submit(nullptr);
    return 1;
}

void Hybrid::reset()
{
    finish();
    selected = remaining = paused = 0;
    for (auto &s : source) s = Source{};
    // The next submission starts a fresh model history.
}

void Hybrid::submit(Priority *work)
{
    std::lock_guard guard(lock);
    batch = work;
    busy = true;
    changed.notify_one();
}

const Assist &Hybrid::finish()
{
    std::unique_lock guard(lock);
    changed.wait(guard,[this] { return !busy; });
    return job;
}
