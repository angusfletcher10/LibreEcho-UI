/* Test-only adapter for recorded stream_sources and arrayd's fourth slot.
 * Both sides call the same native code as the two live processes. */
#include "ears.h"
#include "wake/detect.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { Ears *ears; Beam *beam; } Session;

typedef struct {
    uint64_t sample;
    int count, id[SOURCES], angle[SOURCES];
    uint8_t growth[3];
    int ranked;
    uint8_t raw[HOP*STRIDE];
    int16_t pcm[SOURCES][HOP];
} Packet;

static int history(void *ctx, uint64_t end, int n, int angle, int16_t *mono)
{
    return ears_history(((Session *)ctx)->ears, end, n, angle, mono);
}

static int hold(void *ctx, int id, unsigned ms)
{
    return beam_hold(((Session *)ctx)->beam, id, (ms+15)/16);
}

/* Replay the complete capture, including the effect of a wake hold on
 * subsequent tracking. No clean stems or timestamps enter this path. */
static int raw_capture(Detector *d, Session *s)
{
    uint8_t buffer[2][HOP*STRIDE];
    unsigned hops = 0, held = 0, ranked = 0;
    for (;;) {
        uint8_t *raw = buffer[hops%2];
        size_t got = fread(raw,1,HOP*STRIDE,stdin);
        if (!got && feof(stdin)) break;
        if (got != HOP*STRIDE) return -1;
        Frame frame;
        Audio audio;
        beam_process(s->beam,raw,HOP,NULL,&frame,&audio);
        if (hops++) {
            Listener p;
            char event[256];
            ears_push(s->ears,buffer[hops%2],&frame,&audio,&p);
            ranked += p.growth[0] != 0;
            for (int k=0; k<TRACKS; k++) held += frame.held[k];
            detector_feed(d,&p,event);
            if (*event && fputs(event,stdout) == EOF) return -1;
        }
    }
    fprintf(stderr,"hops=%u ranked=%u held=%u\n",hops,ranked,held);
    return hops < 2 ? -1 : 0;
}

/* Accept the compact stream.c v1 grammar only. Never continue a model
 * history across a gap, an invalid length, or a truncated payload. */
static int read_packet(FILE *in, Packet *p, uint64_t expected)
{
    char line[512];
    int used;
    for (;;) {
        if (!fgets(line, sizeof(line), in)) return feof(in) ? 0 : -1;
        used = 0;
        sscanf(line, "{\"type\":\"audio\",\"sample\":%19" SCNu64
               ",\"samples\":256,\"raw_bytes\":6912,%n", &p->sample, &used);
        if (used) break;
        char action[16];
        int id;
        sscanf(line, "{\"type\":\"%15[a-z_]\",\"sample\":%19" SCNu64 ",\"id\":%9d}%n",
               action, &p->sample, &id, &used);
        if (!used || strcmp(line+used, "\n") || p->sample != expected || id <= 0 ||
            (strcmp(action, "source_added") && strcmp(action, "source_removed"))) return -1;
    }
    if (p->sample != expected) return -1;
    p->count = 0;
    const char *s = line+used;
    /* Older recordings omit both growth and per-source diagnostics. */
    const char growth[] = "\"growth_deg\":[", sources[] = "\"sources\":[";
    p->ranked = !strncmp(s,growth,sizeof(growth)-1);
    if (p->ranked) {
        s += sizeof(growth)-1;
        memset(p->growth,0,sizeof(p->growth));
        for (int i = 0; *s != ']'; i++) {
            if (i == 3 || (i && *s++ != ',')) return -1;
            int angle;
            used = 0;
            sscanf(s,"%3d%n",&angle,&used);
            if (!used || angle < 0 || angle >= 360 || angle%10) return -1;
            p->growth[i] = angle/10+1;
            s += used;
        }
        if (*++s != ',') return -1;
        ++s;
    }
    if (strncmp(s,sources,sizeof(sources)-1)) return -1;
    s += sizeof(sources)-1;
    while (*s != ']') {
        int i = p->count;
        if (i == SOURCES || (i && *s++ != ',')) return -1;
        used = 0;
        sscanf(s, "{\"id\":%9d,\"azimuth_deg\":%3d%n", &p->id[i], &p->angle[i], &used);
        if (!used || p->id[i] <= 0 || p->angle[i] < 0 || p->angle[i] >= 360) return -1;
        s += used;
        if (p->ranked) {
            float snr;
            char flag[6];
            used = 0;
            sscanf(s,",\"snr_db\":%8f,\"held\":%5[a-z]%n",&snr,flag,&used);
            if (!used || !isfinite(snr) || fabsf(snr) > 40 ||
                (strcmp(flag,"true") && strcmp(flag,"false"))) return -1;
            s += used;
        }
        if (*s++ != '}') return -1;
        for (int j = 0; j < i; j++) if (p->id[i] == p->id[j]) return -1;
        p->count++;
    }
    if (strcmp(s, "]}\n") || fread(p->raw, 1, sizeof(p->raw), in) != sizeof(p->raw) ||
        fread(p->pcm, sizeof(p->pcm[0]), p->count, in) != (size_t)p->count) return -1;
    return 1;
}

static int offline(Detector *d, Ears *ears)
{
    Packet p;
    char event[256];
    for (uint64_t sample = 0;; sample += HOP) {
        int rc = read_packet(stdin, &p, sample);
        if (rc <= 0) return rc;
        Listener listener;
        ears_push(ears, p.raw, NULL, NULL, &listener);
        if (p.ranked) memcpy(listener.growth,p.growth,sizeof(p.growth));
        listener.count = p.count;
        for (int i = 0; i < p.count; i++) {
            listener.id[i] = p.id[i];
            listener.angle[i] = p.angle[i];
            memcpy(listener.pcm[i], p.pcm[i], sizeof(p.pcm[i]));
        }
        detector_feed(d, &listener, event);
        if (*event && fputs(event, stdout) == EOF) return -1;
    }
}

int main(int argc, char **argv)
{
    if (argc != 8 || strcmp(argv[1], "--models") || strcmp(argv[3], "--runtime") ||
        strcmp(argv[5], "--mode")) return 2;
    int raw = !strcmp(argv[7],"--raw");
    if (!raw && strcmp(argv[7],"--stdin")) return 2;
    Mode mode;
    if (!parse_mode(argv[6], &mode)) return 2;
    Model *model = model_open(argv[4], argv[2]);
    if (!model) return 1;
    Mic mics[MICS];
    for (int m=0; m<MICS; m++) {
        double a = (150+60*m)*3.141592653589793/180;
        float r = m == 6 ? 0 : 36;
        mics[m] = (Mic){m,r*sinf(a),r*cosf(a),1};
    }
    Beam *beam = raw ? beam_init(mics,MICS) : NULL;
    if (raw && !beam) return 1;
    Ears *ears = ears_new(beam);
    if (!ears) return 1;
    if (mode != SPATIAL && mode != COMBINED && mode != HYBRID) ears_disable_discovery(ears);
    Session s = {ears,beam};
    Detector *d = detector_new(model, mode, history, &s);
    if (!d) return 1;
    if (raw) detector_set_hold(d,hold);
    int rc = raw ? raw_capture(d,&s) : offline(d, ears);
    Work w = detector_work(d);
    fprintf(stderr,"discovery=%" PRIu64 " extra=%" PRIu64 " starts=%" PRIu64 "\n",
            w.discovery,w.extra,w.starts);
    detector_free(d);
    ears_free(ears);
    free(beam);
    model_close(model);
    return rc ? 1 : 0;
}
