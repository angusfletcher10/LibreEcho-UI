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

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    Model *model = model_open(argv[1], argv[2]);
    if (!model) return 1;
    Detector *d = detector_new(model, HYBRID, NULL, NULL);
    if (!d) { model_close(model); return 1; }
    puts("ready");
    fflush(stdout);
    Listener p;
    char event[256];
    while (fread(&p, sizeof(p), 1, stdin) == 1) {
        if (p.version != LISTENER_V1 || p.count < 0 || p.count > SOURCES || p.sample%HOP)
            break;
        detector_feed(d, &p, event);
        /* Both scores refer to the block ending at p.sample. Discovery
         * arrives one hop late and the source worker finishes here too. */
        if (!p.sample || p.sample%BLOCK) continue;
        printf("{\"sample\":%" PRIu64 ",\"discovery\":", p.sample);
        window(&d->discovery, p.sample);
        fputs(",\"source\":", stdout);
        window(&d->tracks[0], p.sample);
        printf(",\"decide\":%" PRIu64 ",\"lockout\":%" PRIu64 ",\"hit\":",
               d->decide, d->lockout);
        if (*event) {
            event[strcspn(event, "\n")] = 0;
            fputs(event, stdout);
        } else fputs("null", stdout);
        puts("}");
        fflush(stdout);
    }
    detector_free(d);
    model_close(model);
    return 0;
}
