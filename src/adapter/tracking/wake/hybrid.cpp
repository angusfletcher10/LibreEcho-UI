#include "hybrid.h"
#if defined(__linux__)
#include <sched.h>
#include <stdio.h>
#endif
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

void pin_inference(int cpu)
{
#if defined(__linux__)
    if (!cpu) return;
    cpu_set_t allowed, target;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0,sizeof(allowed),&allowed) ||
        !CPU_ISSET(1,&allowed) || !CPU_ISSET(2,&allowed) || !CPU_ISSET(3,&allowed)) return;
    CPU_ZERO(&target);
    CPU_SET(cpu,&target);
    if (sched_setaffinity(0,sizeof(target),&target)) perror("waked: CPU affinity");
#else
    (void)cpu;
#endif
}

InferenceWorker::InferenceWorker(std::function<void()> score, int cpu)
    : score(std::move(score)), worker(&InferenceWorker::run,this,cpu) {}

void InferenceWorker::run(int cpu)
{
    pin_inference(cpu);
    std::unique_lock guard(lock);
    for (;;) {
        changed.wait(guard,[this] { return busy || stop; });
        if (stop) return;
        guard.unlock();
        score();
        guard.lock();
        busy = false;
        changed.notify_one();
    }
}

InferenceWorker::~InferenceWorker()
{
    {
        std::lock_guard guard(lock);
        stop = true;
        changed.notify_one();
    }
    worker.join();
}

void InferenceWorker::submit()
{
    std::lock_guard guard(lock);
    busy = true;
    changed.notify_one();
}

void InferenceWorker::finish()
{
    std::unique_lock guard(lock);
    changed.wait(guard,[this] { return !busy; });
}

Hybrid::Hybrid(Model &model) : worker([this,&model] {
    if (job.fresh) model.reset(history);
    job.score = model.score(history,job.pcm);
}) {}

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
    worker.submit();
    return 1;
}

void Hybrid::reset()
{
    finish();
    selected = remaining = paused = 0;
    for (auto &s : source) s = Source{};
    // The next submission starts a fresh model history.
}

const Assist &Hybrid::finish()
{
    worker.finish();
    return job;
}
