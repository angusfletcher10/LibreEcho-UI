#define _POSIX_C_SOURCE 200809L
#include "array.h"
#include "capture.h"
#include "session.h"
#include "stream.h"

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t interrupted;
static void stop(int sig) { interrupted = sig; }

static void usage(void)
{
    fputs("micd record --seconds 1..30 --out NEW_DIR [--tinycap /sbin/tinycap]\n"
          "micd replay --raw capture.raw --out NEW_DIR\n"
          "micd serve --socket PRIVATE_DIR/sources.sock [--tinycap /sbin/tinycap]\n"
          "Serve: stream_sources sends source_added/source_removed and raw + per-source audio.\n"
          "All: [--array array.txt]\n"
          "Record/replay: [--keyword word.wav [--threshold 0.82]]\n"
          "Record/replay: [--wake seconds[:degrees]] (repeatable, in increasing order)\n"
          "Raw input: 16 kHz, 9 lanes, S24_3LE, 16 significant high bits.\n"
          "Keyword: one isolated 16 kHz mono PCM16 WAV, up to 2 seconds.\n",
          stderr);
}

static double number(const char *arg, double low, double high)
{
    char *end;
    double v = strtod(arg,&end);
    if (!*arg || *end || !isfinite(v) || v < low || v > high) {
        fprintf(stderr,"Invalid number: %s\n",arg);
        exit(2);
    }
    return v;
}

/* Replace each gain with the device's Q14 factory calibration, if present. */
static void array_calibrate(Mic *mics, int count)
{
    for (int i = 0; i < count; i++) {
        char path[64];
        snprintf(path,sizeof(path),"/proc/idme/miccal.%d",mics[i].lane);
        FILE *fp = fopen(path,"r");
        int q;
        if (fp && fscanf(fp,"%d",&q) == 1 && q > 0 && q < 65536)
            mics[i].gain = q/16384.f;
        if (fp) fclose(fp);
    }
}

/* Read 3-7 distinct rows of "lane x_mm y_mm gain". Returns the count,
 * zero for an unreadable file (see errno) or -1 for an invalid profile. */
static int array_load(const char *path, Mic mics[MICS])
{
    FILE *fp = fopen(path,"r");
    if (!fp) return 0;
    int count = 0, valid = 1;
    char line[192];
    while (valid && fgets(line,sizeof(line),fp)) {
        Mic m;
        char tail;
        if (line[0] == '#' || line[0] == '\n') continue;
        valid = count < MICS &&
            sscanf(line,"%d%f%f%f %c",&m.lane,&m.x,&m.y,&m.gain,&tail) == 4 &&
            m.lane >= 0 && m.lane < LANES && fabsf(m.x) <= 100 &&
            fabsf(m.y) <= 100 && m.gain > 0 && m.gain <= 4;
        for (int i = 0; valid && i < count; i++)
            valid = m.lane != mics[i].lane && (m.x != mics[i].x || m.y != mics[i].y);
        if (valid) mics[count++] = m;
    }
    valid = valid && count >= 3 && !ferror(fp);
    fclose(fp);
    return valid ? count : -1;
}

static void array(Session *s, const char *file)
{
    if (!file) {
        fputs("Using provisional Radar geometry. Check the Dot lane map before interpreting angles.\n",stderr);
        s->count = array_default(s->mics);
        if (s->live) array_calibrate(s->mics,s->count);
        return;
    }
    s->count = array_load(file,s->mics);
    if (!s->count) perror(file);
    if (s->count < 0)
        fputs("Invalid array: supply 3-7 distinct rows of lane x_mm y_mm gain.\n",stderr);
    if (s->count <= 0) exit(2);
}

static unsigned u32(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1]<<8 | (unsigned)p[2]<<16 | (unsigned)p[3]<<24;
}

/* Accept a small PCM WAV, including extra chunks from desktop editors. */
static int enroll(Beam *beam, const char *path, float threshold)
{
    uint8_t file[2*RATE*2+4096];
    FILE *fp = fopen(path,"rb");
    if (!fp) return -1;
    size_t len = fread(file,1,sizeof(file),fp);
    int valid = feof(fp) && !ferror(fp);
    fclose(fp);
    if (!valid || len < 44 || memcmp(file,"RIFF",4) || memcmp(file+8,"WAVE",4))
        return -1;
    int mono = 0;
    for (size_t i = 12; i+8 <= len;) {
        const uint8_t *data = file+i+8;
        unsigned n = u32(file+i+4);
        if (n > len-i-8) return -1;
        if (!memcmp(file+i,"fmt ",4) && n >= 16)
            mono = u32(data) == 65537 && u32(data+4) == RATE &&
                   data[14] == 16 && !data[15];
        if (mono && !memcmp(file+i,"data",4) && n <= 4*RATE && !(n%2)) {
            int16_t word[RATE*2];
            memcpy(word,data,n);
            return beam_enroll(beam,word,(int)n/2,threshold);
        }
        i += 8+n+(n%2);
    }
    return -1;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (long long)ts.tv_sec*1000 + ts.tv_nsec/1000000;
}

static int run(Session *s, Beam *beam, const char *tinycap, const Wake *events, int count)
{
    Capture c = {-1,-1};
    int loaded = 0, next = 0;
    long long deadline = now_ms()+s->samples/16+3000;
    if (s->live) {
        if (capture_start(&c,tinycap)) return -1;
        fprintf(stderr,"Recording %.2f seconds. Press Ctrl-C to discard.\n",s->samples/(double)RATE);
    }
    /* Sine windows overlap by one hop. Flush the final half-window, then
     * align processed samples and raw microphone lanes in the exported clip. */
    for (int i = 0; i <= s->frames; i++) {
        int pos = i*HOP;
        int n = s->samples-pos;
        if (n < 0) n = 0;
        if (n > HOP) n = HOP;
        while (s->live && loaded < (pos+n)*STRIDE && n) {
            int left = s->samples*STRIDE - loaded;
            int amount = capture_read(&c,s->raw+loaded,left < 640*STRIDE ? left : 640*STRIDE);
            if (amount <= 0 || interrupted || now_ms() > deadline) goto fail;
            loaded += amount;
            if (loaded >= 4 && !memcmp(s->raw,"RIFF",4)) {
                fputs("Expected raw tinycap stdout, received a WAV header.\n",stderr);
                goto fail;
            }
        }
        if (interrupted) goto fail;
        const Wake *event = NULL;
        if (next < count && events[next].frame <= pos-HOP) event = &events[next++];
        Frame frame;
        Audio audio;
        beam_process(beam,n ? s->raw+STRIDE*pos : NULL,n,event,&frame,&audio);
        memcpy(s->audio[i].sum,audio.sum,sizeof(audio.sum));
        if (!i) continue;
        s->events[i-1] = frame;
        Audio *aligned = &s->audio[i-1];
        memcpy(aligned->source,audio.source,sizeof(audio.source));
        memcpy(aligned->focus,audio.focus,sizeof(audio.focus));
        memcpy(aligned->baseline,audio.baseline,sizeof(audio.baseline));
        memcpy(aligned->linear,audio.linear,sizeof(audio.linear));
        if (frame.wake)
            fprintf(stderr,"%.3fs %s: %s (%d degrees)\n",(pos-HOP)/(double)RATE,
                    frame.wake == 2 ? "template" : "marker",
                    frame.target < 0 ? "ambiguous" : "target acquired",
                    frame.target < 0 ? -1 : frame.bearing[frame.target]*5);
    }
    if (s->live) {
        capture_stop(&c);
        if (!capture_permitted()) return -1;
    }
    return next == count ? 0 : -1;
fail:
    if (s->live) capture_stop(&c);
    return -1;
}

int main(int argc, char **argv)
{
    Session s = {.threshold=.82f};
    Wake events[64];
    int count = 0;
    const char *out = NULL, *raw = NULL, *map = NULL, *word = NULL, *binary = NULL, *socket = NULL;
    if (argc == 2 && !strcmp(argv[1],"--help")) { usage(); return 0; }
    if (argc < 2 || argc%2) goto bad;
    int server = !strcmp(argv[1],"serve");
    s.live = server || !strcmp(argv[1],"record");
    if (!s.live && strcmp(argv[1],"replay")) goto bad;
    for (int i = 2; i+1 < argc; i += 2) {
        char *k = argv[i], *v = argv[i+1];
        if (!strcmp(k,"--seconds")) s.samples = (int)lrint(number(v,1,MAX_SECONDS)*RATE);
        else if (!strcmp(k,"--out")) out = v;
        else if (!strcmp(k,"--array")) map = v;
        else if (!strcmp(k,"--raw")) raw = v;
        else if (!strcmp(k,"--tinycap")) binary = v;
        else if (!strcmp(k,"--socket")) socket = v;
        else if (!strcmp(k,"--threshold")) s.threshold = number(v,.5,.999);
        else if (!strcmp(k,"--keyword")) word = v;
        else if (!strcmp(k,"--wake") && count < 64) {
            char *colon = strchr(v,':');
            if (colon) *colon++ = 0;
            Wake w = {(int)lrint(number(v,.016,MAX_SECONDS)*RATE),
                      colon ? (int)number(colon,0,359) : -1};
            if (count && w.frame < events[count-1].frame+HOP) goto bad;
            events[count++] = w;
        } else goto bad;
    }
    umask(077);
    signal(SIGPIPE,SIG_IGN);
    signal(SIGINT,stop);
    signal(SIGTERM,stop);
    if (server) {
        if (!socket || s.samples || raw || out || count) goto bad;
        if (word) fputs("serve ignores --keyword. Run waked for Alexa detection.\n",stderr);
        array(&s,map);
        return serve_array(socket,binary,s.mics,s.count,&interrupted);
    }
    if (socket || !out || !*out || (s.live ? (!s.samples || raw) : (!raw || binary || s.samples)))
        goto bad;
    struct stat info;
    if (lstat(out,&info) == 0 || errno != ENOENT) {
        fputs("Use a new output directory. No files will be overwritten.\n",stderr);
        return 2;
    }
    if (raw) {
        if (stat(raw,&info) || !S_ISREG(info.st_mode) || info.st_size < HOP*STRIDE ||
            info.st_size > MAX_SECONDS*RATE*STRIDE || info.st_size % STRIDE) {
            fputs("Invalid raw file size or incomplete nine-lane frame.\n",stderr);
            return 2;
        }
        s.samples = (int)(info.st_size/STRIDE);
    }
    s.frames = (s.samples+HOP-1)/HOP;
    if (count && events[count-1].frame > (s.frames-1)*HOP) goto bad;
    array(&s,map);
    Beam *beam = beam_init(s.mics,s.count);
    s.raw = malloc((size_t)s.samples*STRIDE);
    s.audio = calloc(s.frames+1,sizeof(Audio));
    s.events = calloc(s.frames,sizeof(Frame));
    if (!beam || !s.raw || !s.audio || !s.events) {
        fputs("Insufficient memory. Try a shorter clip.\n",stderr);
        return 1;
    }
    if (raw) {
        FILE *fp = fopen(raw,"rb");
        if (!fp || fread(s.raw,STRIDE,s.samples,fp) != (size_t)s.samples ||
            getc(fp) != EOF || ferror(fp)) {
            fputs("Failed to read the complete raw recording.\n",stderr);
            return 2;
        }
        fclose(fp);
    }
    if (word && enroll(beam,word,s.threshold)) {
        fputs("Expected 0.2-2 s of audible 16 kHz mono PCM16 WAV for enrollment.\n",stderr);
        return 2;
    }
    s.enrollment = word != NULL;
    int result = run(&s,beam,binary ? binary : "/sbin/tinycap",events,count);
    if (result || interrupted) {
        fputs("Incomplete capture discarded. Check microphone ownership and profile.\n",stderr);
        result = 1;
    } else if (save_session(&s,out)) {
        perror("Saving session");
        result = 1;
    } else {
        fprintf(stderr,"Open %s/index.html (%.3f s, %d frames).\n",out,s.samples/(double)RATE,s.frames);
    }
    free(beam);
    free(s.raw);
    free(s.audio);
    free(s.events);
    return result;
bad:
    usage();
    return 2;
}
