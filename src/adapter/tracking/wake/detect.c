#include "detect.h"
#include "hybrid.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    HOP = LISTENER_HOP, REPLAY = BLOCK*30, MERGE = 2*BLOCK,
    RECENT = 5*BLOCK, COOLDOWN = 28000
};
_Static_assert(BLOCK % HOP == 0 && REPLAY+BLOCK < 48000, "invalid history size");

typedef struct {
    float score;
    int speech, id, angle;
    uint64_t sample;
} Hit;

typedef struct {
    History history;
    int16_t pending[BLOCK];
    int id, speech_run, hang;
    uint64_t noise;
    Hit last[3];
    Hit candidate;
} Stream;

struct Detector {
    Model *model;
    Mode mode;
    Stream center, tracks[SOURCES], discovery;
    HistoryRequest request;
    HoldRequest hold;
    void *ctx;
    int16_t history[REPLAY+BLOCK];
    uint64_t decide, lockout;
    Hit beam, global, discovered;
    uint8_t growth[3];
    Hybrid *hybrid;
    int pending;
    Work work;
    Detection last;
};

Detection detector_last(const Detector *d)
{
    return d->last;
}

Work detector_work(const Detector *d)
{
    return d->work;
}

void detector_backlog(Detector *d, unsigned queued_hops)
{
    /* One normal 80 ms inference can queue five packets. At eight
     * waiting hops (128 ms) reserve the next 400 ms for discovery. */
    if (d->hybrid && queued_hops >= 8) hybrid_pause(d->hybrid);
}

void detector_set_hold(Detector *d, HoldRequest hold)
{
    d->hold = hold;
}

int parse_mode(const char *name, Mode *mode)
{
    const char *names[] = {"full", "tracks", "replay", "center", "spatial", "combined", "hybrid"};
    for (int i = 0; i <= HYBRID; i++) {
        if (strcmp(name, names[i])) continue;
        *mode = (Mode)i;
        return 1;
    }
    return 0;
}

Detector *detector_new(Model *model, Mode mode, HistoryRequest request, void *ctx)
{
    Detector *d = calloc(1, sizeof(*d));
    if (d) {
        d->mode = mode;
        d->model = model;
        model_reset(model, &d->center.history);
        d->request = request;
        d->ctx = ctx;
        model_reset(model, &d->discovery.history);
        if (mode == HYBRID && !(d->hybrid = hybrid_new(model))) {
            free(d);
            return NULL;
        }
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
static int voice(Stream *s)
{
    int active = 0;
    for (int i = 0; i < BLOCK; i += 160) {
        uint64_t power = 0;
        for (int j = i; j < i+160; j++) {
            int x = s->pending[j];
            power += x*x;
        }
        power /= 160;
        if (s->noise < 16*16) s->noise = 16*16;
        if (power > 6*s->noise) {
            if (s->speech_run < 2) ++s->speech_run;
            if (s->speech_run == 2) s->hang = 21;
        } else {
            s->speech_run = 0;
            if (s->hang) --s->hang;
            if (!s->hang) s->noise = (s->noise*31+power)/32;
        }
        active |= s->hang > 0;
    }
    return active;
}

/* All streams follow the same absolute 80 ms grid. Never let a single
 * high classifier score, or support on a different stream, trigger. */
static void consider(Detector *d, Stream *s, uint64_t end, int angle,
                     float score, uint64_t now, Hit *best)
{
    s->last[0] = s->last[1];
    s->last[1] = s->last[2];
    s->last[2] = (Hit){score, voice(s), s->id, angle, end};
    int support = 0;
    Hit peak = {0};
    for (int i = 0; i < 3; i++) {
        support += s->last[i].score >= .20f;
        if (s->last[i].score > peak.score) peak = s->last[i];
    }
    if (peak.score >= .55f && support >= 2 && peak.speech &&
        peak.sample >= d->lockout && now-peak.sample <= RECENT && peak.score > best->score)
        *best = peak;
}

static void feed(Detector *d, Stream *s, uint64_t start, int angle,
                 const int16_t pcm[HOP], uint64_t now, Hit *best)
{
    memcpy(s->pending+start%BLOCK, pcm, HOP*sizeof(int16_t));
    uint64_t end = start+HOP;
    if (end%BLOCK) return;
    if (s == &d->discovery) ++d->work.discovery;
    else ++d->work.extra;
    float score = model_score(d->model, &s->history, s->pending);
    consider(d,s,end,angle,score,now,best);
}

/* Request a mono prefix aligned to the same 80 ms grid as live input.
 * A missed history deadline leaves a cold detector, never stale samples. */
static void replay(Detector *d, Stream *s, int angle, uint64_t stop, Hit *best)
{
    if (!stop) return;
    uint64_t first = stop > REPLAY ? (stop-REPLAY)/BLOCK*BLOCK : 0;
    int samples = (int)(stop-first);
    if (d->request(d->ctx, stop, samples, angle, d->history) != samples) return;
    for (int i = 0; i < samples; i += HOP)
        feed(d, s, first+i, angle, d->history+i, stop, best);
}

static int contains(const Listener *p, int id)
{
    for (int i = 0; i < p->count; i++) if (p->id[i] == id) return 1;
    return 0;
}

static int emit(Detector *d, const Listener *p, uint64_t now, char event[256])
{
    Hit hit = d->beam.score ? d->beam : d->global;
    const char *path = d->beam.score ? "source" : "center";
    if (d->discovered.score) {
        hit = d->discovered;
        path = "spatial";
        for (int i = 0; i < p->count; i++) {
            if (fabsf(remainderf(hit.angle-p->angle[i], 360)) > 20) continue;
            if (hit.id) { hit.id = 0; break; }
            hit.id = p->id[i];
        }
    } else if (!d->beam.score && (d->mode == FULL || d->mode == COMBINED)) {
        Hit best = {0};
        for (int angle = 0; angle < 360; angle += 30) {
            Stream scan = {0};
            model_reset(d->model, &scan.history);
            replay(d, &scan, angle, now, &best);
        }
        if (best.score) {
            hit = best;
            path = "scan";
        }
    }
    /* Break a close call only with another independently confirmed Alexa.
     * Growth alone can never wake, assign an unheard track or defeat a
     * substantially stronger detection. Preserve discovery when it agrees. */
    int rank = -1;
    if ((d->mode == COMBINED || d->mode == SPATIAL || d->hybrid) && hit.angle >= 0) {
        float minimum = hit.score-.10f;
        for (int j = 0; j < 3 && d->growth[j]; j++) {
            int direction = 10*(d->growth[j]-1);
            if (fabsf(remainderf(hit.angle-direction,360)) <= 20) { rank = j; break; }
            if (d->mode != COMBINED) continue;
            Hit alternate = {0};
            for (int k = 0; k < SOURCES; k++) {
                Hit h = d->tracks[k].candidate;
                if (h.id && contains(p,h.id) && h.score >= minimum && h.score > alternate.score &&
                    fabsf(remainderf(h.angle-direction,360)) <= 20) alternate = h;
            }
            if (alternate.id) {
                hit = alternate;
                path = "source";
                rank = j;
                break;
            }
        }
    }
    for (int k = 0; k < SOURCES; k++) d->tracks[k].candidate = (Hit){0};
    int held = hit.id && d->hold && d->hold(d->ctx,hit.id,5000) == 0;
    char id[16] = "null", angle[16] = "null";
    if (hit.id) snprintf(id, sizeof(id), "%d", hit.id);
    if (hit.angle >= 0) snprintf(angle, sizeof(angle), "%d", hit.angle);
    snprintf(event, 256, "{\"type\":\"wake\",\"sample\":%" PRIu64
        ",\"emitted_sample\":%" PRIu64 ",\"path\":\"%s\",\"source_id\":%s,"
        "\"azimuth_deg\":%s,\"confidence\":%.6f,\"growth_rank\":%d,\"held\":%s}\n",
        hit.sample, now, path, id, angle, hit.score,rank+1,held ? "true" : "false");
    d->last = (Detection){hit.sample,hit.id,hit.angle,hit.score};
    d->lockout = hit.sample+COOLDOWN;
    d->decide = 0;
    d->beam = d->global = d->discovered = (Hit){0};
    return hit.angle;
}

int detector_feed(Detector *d, const Listener *p, char event[256])
{
    event[0] = 0;
    uint64_t now = p->sample+HOP;
    if (p->sample && (d->mode == COMBINED || d->mode == SPATIAL || d->hybrid))
        feed(d, &d->discovery, p->sample-HOP, p->bearing, p->discovery, now, &d->discovered);
    if (d->mode == FULL || d->mode == CENTER_ONLY || d->mode == COMBINED)
        feed(d, &d->center, p->sample, -1, p->center, now, &d->global);
    /* The packet's complete ID list is authoritative, including removals.
     * Slot order can change while a track lives. */
    if (d->beam.id && !contains(p, d->beam.id)) d->beam.id = 0;
    for (int k = 0; k < SOURCES; k++)
        if (!contains(p, d->tracks[k].id)) d->tracks[k].id = 0;
    /* Discovery has one extra hop of lookahead. Score the selected source
     * concurrently and collect on the matching discovery block. */
    if (d->hybrid) {
        if (d->pending) {
            const Assist *a = hybrid_finish(d->hybrid);
            Stream *s = &d->tracks[0];
            if (a->fresh || s->id != a->id) {
                *s = (Stream){.id=a->id};
                ++d->work.starts;
            }
            if (contains(p,a->id)) {
                memcpy(s->pending,a->pcm,sizeof(a->pcm));
                consider(d,s,p->sample,a->angle,a->score,now,&d->beam);
            }
        }
        int submission = hybrid_push(d->hybrid,p);
        d->pending = submission > 0;
        d->work.guarded += submission < 0;
        d->work.extra += d->pending;
    }
    for (int i = 0; !d->hybrid && d->mode != CENTER_ONLY && d->mode != SPATIAL && i < p->count; i++) {
        Stream *s = NULL;
        for (int k = 0; k < SOURCES; k++) {
            if (d->tracks[k].id == p->id[i]) { s = &d->tracks[k]; break; }
            if (!d->tracks[k].id) s = &d->tracks[k];
        }
        if (!s->id) {
            *s = (Stream){.id = p->id[i]};
            model_reset(d->model, &s->history);
            if (d->mode != TRACKS_ONLY)
                replay(d, s, p->angle[i], p->sample, &s->candidate);
        }
        feed(d, s, p->sample, p->angle[i], p->pcm[i], now, &s->candidate);
        if (s->candidate.score > d->beam.score) d->beam = s->candidate;
    }
    if (!d->decide && (d->beam.score || d->global.score || d->discovered.score)) {
        memcpy(d->growth,p->growth,sizeof(d->growth));
        d->decide = now+MERGE;
    }
    if (d->decide && now >= d->decide) return emit(d, p, now, event);
    return -1;
}
