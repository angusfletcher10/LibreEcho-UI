/* Test-only replay of the hybrid listener without sockets or pacing.
 * --raw runs a packed capture through the same native code as the two
 * live processes. --stdin takes a recorded stream_sources session, whose
 * tracks and source audio a test can supply directly. */
#include "array.h"
#include "ears.h"
#include "wake/detect.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

struct Packet {
    uint64_t sample;
    int count, id[SOURCES], angle[SOURCES];
    uint8_t growth[3];
    int ranked;
    uint8_t raw[HOP*STRIDE];
    int16_t pcm[SOURCES][HOP];
};

static int report(Detector &d, const Listener &p)
{
    std::optional<Detection> wake = d.feed(p);
    if (!wake) return 0;
    d.retain(*wake);
    return fputs(detection_json(*wake).c_str(),stdout) == EOF ? -1 : 0;
}

/* Replay the complete capture, including the effect of a wake hold on
 * subsequent tracking. No clean stems or timestamps enter this path. */
static int raw_capture(Detector &d, Ears &ears, Beam &beam)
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
        beam.process(raw,HOP,nullptr,&frame,&audio);
        if (hops++) {
            Listener p;
            ears.push(buffer[hops%2],&frame,&audio,&p);
            ranked += p.growth[0] != 0;
            for (int k=0; k<TRACKS; k++) held += frame.held[k];
            if (report(d,p)) return -1;
        }
    }
    fprintf(stderr,"hops=%u ranked=%u held=%u\n",hops,ranked,held);
    return hops < 2 ? -1 : 0;
}

/* Accept the compact stream.cpp v1 grammar only. Never continue a model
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

static int offline(Detector &d, Ears &ears)
{
    Packet p;
    for (uint64_t sample = 0;; sample += HOP) {
        int rc = read_packet(stdin, &p, sample);
        if (rc <= 0) return rc;
        Listener listener;
        ears.push(p.raw, nullptr, nullptr, &listener);
        if (p.ranked) memcpy(listener.growth,p.growth,sizeof(p.growth));
        listener.count = p.count;
        for (int i = 0; i < p.count; i++) {
            listener.id[i] = p.id[i];
            listener.angle[i] = p.angle[i];
            memcpy(listener.pcm[i], p.pcm[i], sizeof(p.pcm[i]));
        }
        if (report(d, listener)) return -1;
    }
}

int main(int argc, char **argv)
{
    if (argc != 6 || strcmp(argv[1], "--models") || strcmp(argv[3], "--runtime")) return 2;
    bool raw = !strcmp(argv[5],"--raw");
    if (!raw && strcmp(argv[5],"--stdin")) return 2;
    std::unique_ptr<Model> model = model_open(argv[4], argv[2]);
    if (!model) return 1;
    Mic mics[MICS];
    int count = array_default(mics);
    std::unique_ptr<Beam> beam;
    Ears ears(mics,count);
    /* A wake holds its source in the tracker, as hold_source does live. */
    Detector::Hold hold;
    if (raw) {
        beam = std::make_unique<Beam>(mics,count);
        hold = [&beam](int id, unsigned ms) { return beam->hold(id,(ms+15)/16) == 0; };
    }
    Detector d(*model, hold);
    int rc = raw ? raw_capture(d,ears,*beam) : offline(d,ears);
    Work w = d.work();
    fprintf(stderr,"discovery=%" PRIu64 " extra=%" PRIu64 " starts=%" PRIu64 "\n",
            w.discovery,w.extra,w.starts);
    return rc ? 1 : 0;
}
