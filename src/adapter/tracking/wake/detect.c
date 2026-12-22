#include "detect.h"
#include "hybrid.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { HOP = LISTENER_HOP, MERGE = 2*BLOCK, RECENT = 5*BLOCK, COOLDOWN = 28000 };
_Static_assert(BLOCK % HOP == 0, "a model block holds whole hops");

typedef struct {
    float score;
    int speech, id, angle;
    uint64_t sample;
} Hit;

/* Wake evidence for one stream: its speech gate and last three blocks.
 * Model history is kept apart, by whichever thread scores the stream. */
typedef struct {
    int id, speech_run, hang;
    uint64_t noise;
    Hit last[3];
} Evidence;

struct Detector {
    Model *model;
    Hybrid *hybrid;
    HoldRequest hold;
    void *ctx;
    History history;      /* discovery only */
    int16_t block[BLOCK]; /* discovery audio up to the next block boundary */
    Evidence discovery, source;
    Hit discovered, isolated; /* best accepted hit per stream since the last wake */
    uint64_t decide, lockout;
    uint8_t growth[3];
    int pending;
    Work work;
};

Work detector_work(const Detector *d)
{
    return d->work;
}

void detector_backlog(Detector *d, unsigned queued_hops)
{
    /* One normal 80 ms inference can queue five packets. At eight
     * waiting hops (128 ms) reserve the next 400 ms for discovery. */
    if (queued_hops >= 8) hybrid_pause(d->hybrid);
}

Detector *detector_new(Model *model, HoldRequest hold, void *ctx)
{
    Detector *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->model = model;
    d->hold = hold;
    d->ctx = ctx;
    model_reset(model, &d->history);
    if (!(d->hybrid = hybrid_new(model))) {
        free(d);
        return NULL;
    }
    return d;
}

void detector_free(Detector *d)
{
    if (d) hybrid_free(d->hybrid);
    free(d);
}

/* Ten millisecond energy gate with 20 ms attack and 200 ms release.
 * Start at the measured idle floor even when a track opens mid-syllable. */
static int voice(Evidence *e, const int16_t pcm[BLOCK])
{
    int active = 0;
    for (int i = 0; i < BLOCK; i += 160) {
        uint64_t power = 0;
        for (int j = i; j < i+160; j++) {
            int x = pcm[j];
            power += x*x;
        }
        power /= 160;
        if (e->noise < 16*16) e->noise = 16*16;
        if (power > 6*e->noise) {
            if (e->speech_run < 2) ++e->speech_run;
            if (e->speech_run == 2) e->hang = 21;
        } else {
            e->speech_run = 0;
            if (e->hang) --e->hang;
            if (!e->hang) e->noise = (e->noise*31+power)/32;
        }
        active |= e->hang > 0;
    }
    return active;
}

/* Both streams follow the same absolute 80 ms grid. Never let a single
 * high classifier score, or support on the other stream, trigger. */
static void consider(Detector *d, Evidence *e, const int16_t pcm[BLOCK], uint64_t end,
                     int angle, float score, uint64_t now, Hit *best)
{
    e->last[0] = e->last[1];
    e->last[1] = e->last[2];
    e->last[2] = (Hit){score, voice(e, pcm), e->id, angle, end};
    int support = 0;
    Hit peak = {0};
    for (int i = 0; i < 3; i++) {
        support += e->last[i].score >= .20f;
        if (e->last[i].score > peak.score) peak = e->last[i];
    }
    if (peak.score >= .55f && support >= 2 && peak.speech &&
        peak.sample >= d->lockout && now-peak.sample <= RECENT && peak.score > best->score)
        *best = peak;
}

static int contains(const Listener *p, int id)
{
    for (int i = 0; i < p->count; i++) if (p->id[i] == id) return 1;
    return 0;
}

static void decide(Detector *d, const Listener *p, uint64_t now, Detection *wake)
{
    /* Discovery wins coincident hits. It never fabricates an ID: take
     * one only when exactly one tracked source lies within 20 degrees. */
    Hit hit = d->isolated;
    const char *path = "source";
    if (d->discovered.score) {
        hit = d->discovered;
        path = "spatial";
        for (int i = 0; i < p->count; i++) {
            if (bearing_gap(hit.angle, p->angle[i]) > 20) continue;
            if (hit.id) { hit.id = 0; break; }
            hit.id = p->id[i];
        }
    }
    /* Growth can never wake or change the winner here. Report the rank
     * of the rising direction that agrees with it. */
    int rank = 0;
    for (int j = 0; j < 3 && d->growth[j]; j++) {
        if (bearing_gap(hit.angle, 10*(d->growth[j]-1)) > 20) continue;
        rank = j+1;
        break;
    }
    int held = hit.id && d->hold && d->hold(d->ctx, hit.id, 5000) == 0;
    *wake = (Detection){.sample=hit.sample, .emitted=now, .path=path, .source_id=hit.id,
                        .angle=hit.angle, .growth_rank=rank, .held=held,
                        .confidence=hit.score};
    d->lockout = hit.sample+COOLDOWN;
    d->decide = 0;
    d->isolated = d->discovered = (Hit){0};
}

int detector_feed(Detector *d, const Listener *p, Detection *wake)
{
    uint64_t now = p->sample+HOP;
    /* Discovery has one extra hop of lookahead, so this packet carries
     * the hop before its sample clock. */
    if (p->sample) {
        memcpy(d->block+(p->sample-HOP)%BLOCK, p->discovery, sizeof(p->discovery));
        if (p->sample%BLOCK == 0) {
            ++d->work.discovery;
            float score = model_score(d->model, &d->history, d->block);
            consider(d, &d->discovery, d->block, p->sample, p->bearing, score, now,
                     &d->discovered);
        }
    }
    /* The packet's complete ID list is authoritative, including removals.
     * Slot order can change while a track lives. */
    if (d->isolated.id && !contains(p, d->isolated.id)) d->isolated.id = 0;
    if (!contains(p, d->source.id)) d->source.id = 0;
    /* The selected source was scored concurrently. Collect it on the
     * matching discovery block, then submit the block that just ended. */
    if (d->pending) {
        const Assist *a = hybrid_finish(d->hybrid);
        if (a->fresh || d->source.id != a->id) {
            d->source = (Evidence){.id=a->id};
            ++d->work.starts;
        }
        if (contains(p, a->id))
            consider(d, &d->source, a->pcm, p->sample, a->angle, a->score, now,
                     &d->isolated);
    }
    int submission = hybrid_push(d->hybrid, p);
    d->pending = submission > 0;
    d->work.guarded += submission < 0;
    d->work.extra += d->pending;
    /* Wait 160 ms after the first accepted hit so both streams can report. */
    if (!d->decide && (d->isolated.score || d->discovered.score)) {
        memcpy(d->growth, p->growth, sizeof(d->growth));
        d->decide = now+MERGE;
    }
    if (!d->decide || now < d->decide) return 0;
    decide(d, p, now, wake);
    return 1;
}

void detection_json(const Detection *wake, char line[256])
{
    char id[16] = "null";
    if (wake->source_id) snprintf(id, sizeof(id), "%d", wake->source_id);
    snprintf(line, 256, "{\"type\":\"wake\",\"sample\":%" PRIu64
        ",\"emitted_sample\":%" PRIu64 ",\"path\":\"%s\",\"source_id\":%s,"
        "\"azimuth_deg\":%d,\"confidence\":%.6f,\"growth_rank\":%d,\"held\":%s}\n",
        wake->sample, wake->emitted, wake->path, id, wake->angle, wake->confidence,
        wake->growth_rank, wake->held ? "true" : "false");
}
