#include "session.h"
#include "viewer.h"

#include <errno.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static void encode(FILE *f, const void *buf, int n)
{
    static const char alpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const unsigned char *p = (const unsigned char *)buf;
    for (int i = 0; i < n; i += 3) {
        unsigned q = (unsigned)p[i]<<16;
        if (i+1 < n) q |= (unsigned)p[i+1]<<8;
        if (i+2 < n) q |= p[i+2];
        putc(alpha[q>>18],f);
        putc(alpha[(q>>12)&63],f);
        putc(i+1<n ? alpha[(q>>6)&63] : '=',f);
        putc(i+2<n ? alpha[q&63] : '=',f);
    }
}

static void metadata(FILE *f, const Session &s)
{
    fprintf(f,"{\"rate\":%d,\"samples\":%d,\"hop\":%d,\"live\":%s,"
            "\"threshold\":%.4f,\"keyword\":%s,\"array\":[",RATE,s.samples,HOP,
            s.live ? "true" : "false",s.threshold,s.enrollment ? "true" : "false");
    for (int i = 0; i < s.count; i++) {
        Mic m = s.mics[i];
        fprintf(f,"%s[%d,%.5f,%.5f,%.6f]",i ? "," : "",m.lane,m.x,m.y,m.gain);
    }
    fputs("],\"bands\":[500,1000,2000,3000,4000],\"frames\":[\n",f);
    for (int i = 0; i < s.frames; i++) {
        const Frame *p = &s.events[i];
        fprintf(f,"%s{\"lock\":%d,\"wake\":%d,\"tracks\":[",i ? ",":"",p->target,p->wake);
        for (int a = 0; a < TRACKS; a++) {
            fprintf(f,"%s{\"id\":%d,\"deg\":%d,\"power\":%.4f,\"score\":%.4f,\"snr_db\":%.1f}",
                a ? "," : "",p->id[a],p->bearing[a] < 0 ? -1 : p->bearing[a]*5,
                p->strength[a],p->similarity[a],p->snr_db[a]);
        }
        fputs("],\"votes\":\"",f);
        encode(f,p->votes,sizeof(p->votes));
        fputs("\",\"gain\":\"",f);
        encode(f,p->gain,sizeof(p->gain));
        fputs("\"}\n",f);
    }
    fputs("]}",f);
}

static int finish(FILE *f)
{
    int failed = ferror(f);
    return fclose(f) || failed;
}

static int wav(const char *path, const int16_t *pcm, int samples)
{
    FILE *f = fopen(path,"wbx");
    if (!f) return -1;
    unsigned bytes = 2*samples, riff = 36+bytes;
    fwrite("RIFF",1,4,f);
    fwrite(&riff,4,1,f);
    static const char fmt[] = "WAVEfmt \x10\0\0\0\1\0\1\0\x80\x3e\0\0\0\x7d\0\0\2\0\x10\0data";
    fwrite(fmt,1,sizeof(fmt)-1,f);
    fwrite(&bytes,4,1,f);
    fwrite(pcm,2,samples,f);
    return finish(f);
}

static int16_t sample(const Session &s, int track, int i)
{
    const Audio *a = &s.audio[i/HOP];
    int t = i%HOP;
    if (track == 0) return a->sum[t];
    if (track == 1) return a->focus[t];
    if (track == 2) return a->baseline[t];
    if (track < 6) return a->source[track-3][t];
    if (track == 6) return a->linear[t];
    return decode(&s.raw[(size_t)i*STRIDE],s.mics[track-7].lane);
}

static int write_files(const Session &s)
{
    FILE *f = fopen("capture.raw","wbx");
    if (!f) return -1;
    fwrite(s.raw.data(),STRIDE,s.samples,f);
    if (finish(f)) return -1;
    f = fopen("array.txt","wx");
    if (!f) return -1;
    for (int i = 0; i < s.count; i++) {
        Mic m = s.mics[i];
        fprintf(f,"%d %.9g %.9g %.9g\n",m.lane,m.x,m.y,m.gain);
    }
    if (finish(f)) return -1;
    f = fopen("analysis.json","wx");
    if (!f) return -1;
    metadata(f,s);
    if (finish(f)) return -1;
    std::vector<int16_t> pcm(s.samples);
    f = fopen("index.html","wx");
    if (!f) return -1;
    fwrite(viewer,1,sizeof(viewer),f);
    fputs("\n<script>\nconst session=",f);
    metadata(f,s);
    fputs(";\nconst audioData=[",f);
    static const char *names[] = {
        "mix.wav","target.wav","delay-sum.wav","source-1.wav","source-2.wav","source-3.wav","beam.wav"
    };
    for (int t = 0; t < 7+s.count; t++) {
        for (int i = 0; i < s.samples; i++) pcm[i] = sample(s,t,i);
        if (t < 7 && wav(names[t],pcm.data(),s.samples)) {
            fclose(f);
            return -1;
        }
        fputs(t ? ",\"" : "\"",f);
        encode(f,pcm.data(),2*s.samples);
        putc('"',f);
    }
    fputs("];\nstart(session,audioData);\n</script></body></html>\n",f);
    return finish(f);
}

int save_session(const Session &s, const char *directory)
{
    /* No persistent state until the explicit bounded recording succeeds.
       Always create a fresh, owner-only directory. */
    if (mkdir(directory,0700) || chdir(directory)) return -1;
    try {
        if (!write_files(s)) return 0;
    } catch (const std::bad_alloc &) {
        errno = ENOMEM;
    }
    int error = errno ? errno : EIO;
    const char *files[] = {"capture.raw","analysis.json","array.txt","index.html",
        "mix.wav","target.wav","delay-sum.wav","source-1.wav","source-2.wav","source-3.wav","beam.wav"};
    for (size_t i = 0; i < sizeof(files)/sizeof(files[0]); i++) unlink(files[i]);
    errno = error;
    return -1;
}
