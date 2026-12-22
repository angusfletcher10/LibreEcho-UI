/* Host-only observer. Compile the actual detector here so we can inspect its
 * private windows without adding a telemetry path to the device. No hold,
 * history, agent or LED callbacks. stdin is the original Listener stream. */
#include "wake/detect.c"

static void window(const Stream *s, uint64_t end)
{
    if (s->last[2].sample != end) {
        fputs("null", stdout);
        return;
    }
    int support = 0;
    Hit peak = {0};
    for (int i = 0; i < 3; ++i) {
        support += s->last[i].score >= .20f;
        if (s->last[i].score > peak.score) peak = s->last[i];
    }
    printf("{\"id\":%d,\"score\":%.6f,\"peak\":%.6f,\"speech\":%d,\"support\":%d}",
           s->id, s->last[2].score, peak.score, peak.speech, support);
}

/* Mac comparison only. A second detector handles Discovery and arbitration.
 * Feed its isolated candidates through the same consider() gate, with the
 * original audio timestamps. The uninterrupted reference never votes. */
enum { QUEUE = 6, PERSIST = 375, COVERED = 20 };
typedef struct {
    int16_t pcm[BLOCK];
    int angle, eligible;
} AudioBlock;

typedef struct {
    int id, active, waiting, gap;
    float background, rise, reference_score, penalty;
    History reference;
    Stream stream;
    AudioBlock queue[QUEUE];
    int queued, overflow;
} Candidate;

typedef struct {
    Candidate tracks[SOURCES];
    int age[360], selected, hold, calls, skipped;
} Priority;

/* A stationary TV may be rediscovered under another ID. Remember energy
 * around its direction, but never transfer PCM or classifier state. */
static Candidate *select_track(Priority *q, Detector *d, const Listener *p)
{
    /* −80 dBFS in PCM16 mean-square units. Keep the rise boost independent. */
    const double activity_power = 32768.0 * 32768.0 * 1e-8;
    int busy[360] = {0};
    uint64_t tick = p->sample/BLOCK;
    for (int i=0; i<SOURCES; ++i) {
        Candidate *s = &q->tracks[i];
        if (!s->id) continue;
        AudioBlock *b = &s->queue[(tick-1)%QUEUE];
        double power = 0;
        for (int j=0; j<BLOCK; ++j) power += (double)b->pcm[j]*b->pcm[j];
        power /= BLOCK;
        if (power >= activity_power) {
            for (int j=-10; j<=10; ++j) busy[(b->angle+j+360)%360] = 1;
            s->active = 5;
        } else if (s->active) --s->active;
        s->rise = power/(32*32+s->background);
        s->background += .08f*(power-s->background);
        s->gap = (int)fabs(remainder(b->angle-p->bearing,360));
        b->eligible = s->gap > COVERED && s->active;
        s->reference_score = model_score(d->model,&s->reference,b->pcm);
        if (s->queued < QUEUE) ++s->queued;
        else ++s->overflow;
    }
    for (int i=0; i<360; ++i) {
        if (busy[i]) q->age[i] += q->age[i] < PERSIST;
        else if (q->age[i]) --q->age[i];
    }
    Candidate *best = NULL, *held = NULL;
    float highest = 0;
    for (int i=0; i<SOURCES; ++i) {
        Candidate *s = &q->tracks[i];
        if (!s->id) continue;
        const AudioBlock *b = &s->queue[(tick-1)%QUEUE];
        float weight = 1.f/(1.f+9.f*q->age[b->angle]/PERSIST);
        s->penalty = 1-weight;
        if (!b->eligible) {
            s->waiting = 0;
            continue;
        }
        if (q->hold && s->id == q->selected) held = s;
        /* Waiting earns another turn. Rising energy gives up to a 2x
         * boost, with no minimum rise and no requirement for a rival. */
        if (s->waiting < 60) ++s->waiting;
        float boost = fminf(1.f,fmaxf(0.f,s->rise-1.f));
        float priority = s->waiting*weight*(1+boost);
        if (priority > highest) { highest = priority; best = s; }
    }
    if (held) { --q->hold; return held; }
    q->hold = 0;
    return best;
}

static void score_turn(Priority *q, Detector *d, const Listener *p)
{
    Candidate *s = select_track(q,d,p);
    q->selected = s ? s->id : 0;
    q->calls = q->skipped = 0;
    if (!s) return;
    s->waiting = 0;
    if (s->overflow) {
        /* A gap invalidates both model and speech/support history. */
        s->stream = (Stream){.id=s->id};
        model_reset(d->model,&s->stream.history);
        q->skipped = s->overflow;
        s->overflow = 0;
    }
    q->calls = s->queued;
    while (s->queued) {
        uint64_t tick = p->sample/BLOCK-s->queued;
        --s->queued;
        AudioBlock *b = &s->queue[tick%QUEUE];
        float score = model_score(d->model,&s->stream.history,b->pcm);
        memcpy(s->stream.pending,b->pcm,sizeof(b->pcm));
        /* Covered or quiet blocks are context only. They cannot supply
         * a vote even when the source moves away from Discovery later. */
        consider(d,&s->stream,(tick+1)*BLOCK,b->angle,b->eligible ? score : 0,
                 p->sample+HOP,&d->beam);
        if (b->eligible && score >= .20f && s->queued < 2)
            q->hold = 2-s->queued;
    }
}

static void priority_feed(Priority *q, Detector *d, const Listener *p, char event[256])
{
    for (int i=0; i<SOURCES; ++i) {
        Candidate *s = &q->tracks[i];
        if (s->id && !contains(p,s->id)) {
            if (q->selected == s->id) q->hold = q->selected = 0;
            *s = (Candidate){0};
        }
    }
    /* The last source hop is already buffered when the corresponding
     * Discovery bearing arrives. Score before reusing a queue slot. */
    if (p->sample && p->sample%BLOCK == 0) score_turn(q,d,p);
    detector_feed(d,p,event);
    for (int i=0; i<p->count; ++i) {
        Candidate *s = NULL;
        for (int j=0; j<SOURCES; ++j) {
            if (q->tracks[j].id == p->id[i]) { s = &q->tracks[j]; break; }
            if (!q->tracks[j].id) s = &q->tracks[j];
        }
        if (!s->id) {
            s->id = s->stream.id = p->id[i];
            model_reset(d->model,&s->stream.history);
            model_reset(d->model,&s->reference);
        }
        AudioBlock *b = &s->queue[p->sample/BLOCK%QUEUE];
        b->angle = p->angle[i];
        memcpy(b->pcm+p->sample%BLOCK,p->pcm[i],sizeof(p->pcm[i]));
    }
}

static void decision(const Detector *d, char event[256])
{
    printf(",\"decide\":%" PRIu64 ",\"lockout\":%" PRIu64 ",\"hit\":",
           d->decide, d->lockout);
    if (*event) {
        event[strcspn(event, "\n")] = 0;
        fputs(event, stdout);
    } else fputs("null", stdout);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    Model *model = model_open(argv[1], argv[2]);
    if (!model) return 1;
    Detector *d = detector_new(model, HYBRID, NULL, NULL);
    if (!d) { model_close(model); return 1; }
    Detector *trial = detector_new(model, SPATIAL, NULL, NULL);
    static Priority q;
    if (!trial) { detector_free(d); model_close(model); return 1; }
    puts("ready");
    fflush(stdout);
    Listener p;
    char event[256], alternate[256];
    while (fread(&p, sizeof(p), 1, stdin) == 1) {
        if (p.version != LISTENER_V1 || p.count < 0 || p.count > SOURCES || p.sample%HOP)
            break;
        if (p.bearing < 0 || p.bearing >= 360) break;
        for (int i=0; i<p.count; ++i)
            if (p.id[i] <= 0 || p.angle[i] < 0 || p.angle[i] >= 360) return 1;
        detector_feed(d, &p, event);
        priority_feed(&q,trial,&p,alternate);
        /* Both scores refer to the block ending at p.sample. Discovery
         * arrives one hop late and the source worker finishes here too. */
        if (!p.sample || p.sample%BLOCK) continue;
        printf("{\"sample\":%" PRIu64 ",\"discovery\":", p.sample);
        window(&d->discovery, p.sample);
        fputs(",\"source\":", stdout);
        window(&d->tracks[0], p.sample);
        decision(d,event);
        printf(",\"trial\":{\"calls\":%d,\"skipped\":%d,\"hold\":%d,\"candidates\":[",
               q.calls,q.skipped,q.hold);
        const Stream *selected = NULL;
        int count = 0;
        for (int i=0; i<SOURCES; ++i) {
            Candidate *s = &q.tracks[i];
            if (!s->id || (!s->active && !s->queued)) continue;
            if (s->id == q.selected) selected = &s->stream;
            printf("%s{\"id\":%d,\"gap\":%d,\"active\":%d,\"penalty\":%.3f,\"score\":%.6f}",
                   count++ ? "," : "",s->id,s->gap,!!s->active,s->penalty,s->reference_score);
        }
        fputs("],\"source\":",stdout);
        if (selected) window(selected,p.sample);
        else fputs("null",stdout);
        decision(trial,alternate);
        puts("}}");
        fflush(stdout);
    }
    detector_free(trial);
    detector_free(d);
    model_close(model);
    return 0;
}
