#include "hybrid.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int id, angle, active;
    int16_t pcm[BLOCK];
    float background, rise;
} Source;

struct Hybrid {
    Source source[SOURCES];
    int selected, remaining, pause;
    Model *model;
    History history;
    pthread_t worker;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int busy, stop;
    Assist job;
};

static int distance(int a, int b)
{
    int delta = abs(a-b);
    return delta > 180 ? 360-delta : delta;
}

/* A stream can become a candidate only while two separated sources have
 * recent energy. Prefer an emerging voice to the loudest sustained sound. */
static int choose(Hybrid *h, const Listener *p)
{
    int best = -1, current = -1;
    float priority = 0;
    for (int i = 0; i < SOURCES; ++i) {
        Source *s = &h->source[i];
        if (!s->id) continue;
        if (s->id == h->selected) current = i;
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
        Source *s = &h->source[i];
        if (!s->active || s->rise < 1.5f) continue;
        int rival = 0;
        for (int j = 0; j < SOURCES; ++j)
            if (h->source[j].active && distance(s->angle,h->source[j].angle) >= 40)
                rival = 1;
        if (!rival) continue;
        float weight = s->rise;
        for (int k = 0; k < 3 && p->growth[k]; ++k)
            if (distance(s->angle,10*(p->growth[k]-1)) <= 20) {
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
    if (current >= 0 && h->remaining) {
        --h->remaining;
        return current;
    }
    if (best >= 0) h->remaining = 15;
    return best;
}

/* Sessions and immutable weights are shared with the discovery listener.
 * The assistant thread owns its own feature history and one input block. */
static void *score_source(void *arg)
{
    Hybrid *h = arg;
    pthread_mutex_lock(&h->lock);
    while (!h->stop) {
        if (!h->busy) {
            pthread_cond_wait(&h->changed,&h->lock);
            continue;
        }
        pthread_mutex_unlock(&h->lock);
        if (h->job.fresh) model_reset(h->model,&h->history);
        h->job.score = model_score(h->model,&h->history,h->job.pcm);
        pthread_mutex_lock(&h->lock);
        h->busy = 0;
        pthread_cond_signal(&h->changed);
    }
    pthread_mutex_unlock(&h->lock);
    return NULL;
}

Hybrid *hybrid_new(Model *model)
{
    Hybrid *h = calloc(1,sizeof(*h));
    if (!h) return NULL;
    h->model = model;
    if (pthread_mutex_init(&h->lock,NULL)) goto fail;
    if (pthread_cond_init(&h->changed,NULL)) goto mutex;
    if (!pthread_create(&h->worker,NULL,score_source,h)) return h;
    pthread_cond_destroy(&h->changed);
mutex:
    pthread_mutex_destroy(&h->lock);
fail:
    free(h);
    return NULL;
}

void hybrid_free(Hybrid *h)
{
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    h->stop = 1;
    pthread_cond_signal(&h->changed);
    pthread_mutex_unlock(&h->lock);
    pthread_join(h->worker,NULL);
    pthread_cond_destroy(&h->changed);
    pthread_mutex_destroy(&h->lock);
    free(h);
}

void hybrid_pause(Hybrid *h)
{
    h->pause = 5;
}

int hybrid_push(Hybrid *h, const Listener *p)
{
    /* Retire lost IDs before allocating slots, including mid-block swaps. */
    for (int i = 0; i < SOURCES; ++i) {
        Source *s = &h->source[i];
        if (!s->id) continue;
        int found = 0;
        for (int j = 0; j < p->count; ++j) found |= p->id[j] == s->id;
        if (!found) *s = (Source){0};
    }
    for (int i = 0; i < p->count; ++i) {
        Source *s = NULL;
        for (int j = 0; j < SOURCES; ++j) {
            if (h->source[j].id == p->id[i]) { s = &h->source[j]; break; }
            if (!h->source[j].id) s = &h->source[j];
        }
        s->id = p->id[i];
        s->angle = p->angle[i];
        memcpy(s->pcm+p->sample%BLOCK,p->pcm[i],sizeof(p->pcm[i]));
    }
    if ((p->sample+LISTENER_HOP)%BLOCK) return 0;
    int index = choose(h,p);
    /* Keep estimating competition during a pause. Force a cold start on
     * resume so a gap can never join evidence across missing blocks. */
    if (h->pause) {
        --h->pause;
        h->selected = h->remaining = 0;
        return -1;
    }
    if (index < 0) {
        h->selected = h->remaining = 0;
        return 0;
    }
    const Source *s = &h->source[index];
    h->job.fresh = s->id != h->selected;
    h->job.id = h->selected = s->id;
    h->job.angle = s->angle;
    memcpy(h->job.pcm,s->pcm,sizeof(h->job.pcm));
    pthread_mutex_lock(&h->lock);
    h->busy = 1;
    pthread_cond_signal(&h->changed);
    pthread_mutex_unlock(&h->lock);
    return 1;
}

const Assist *hybrid_finish(Hybrid *h)
{
    pthread_mutex_lock(&h->lock);
    while (h->busy) pthread_cond_wait(&h->changed,&h->lock);
    pthread_mutex_unlock(&h->lock);
    return &h->job;
}
