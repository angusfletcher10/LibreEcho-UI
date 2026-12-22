/* Optional v1 wakeword.sock endpoint for the installed LibreEcho agent.
 * Every operation on the inference path is nonblocking. Never evict a
 * socket already owned by a service or send PCM to an unconfirmed peer. */
#define _POSIX_C_SOURCE 200809L
#include "stock.h"
#include "../ring.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum { CLIENTS=12, REQUEST, EVENTS, AUDIO };
typedef struct {
    int fd, mode;
    int64_t deadline;
    size_t used;
    char line[256];
} Client;

struct Stock {
    int fd;
    const char *path;
    struct stat node;
    Client clients[CLIENTS];
    uint64_t next, frames, detections;
    Focus focus;
    int sources;
    int64_t capture, inference;
};

static void drop(Client *c)
{
    close(c->fd);
    c->fd = -1;
}

Stock *stock_open(const char *path)
{
    struct sockaddr_un a = {.sun_family=AF_UNIX};
    if (!*path || strlen(path) >= sizeof(a.sun_path)) { errno=EINVAL; return NULL; }
    strcpy(a.sun_path,path);
    Stock *s = calloc(1,sizeof(*s));
    if (!s) return NULL;
    s->path = path;
    for (int i=0; i<CLIENTS; i++) s->clients[i].fd = -1;
    s->fd = socket(AF_UNIX,SOCK_STREAM,0);
    if (s->fd<0 || fcntl(s->fd,F_SETFL,O_NONBLOCK) ||
        bind(s->fd,(struct sockaddr *)&a,sizeof(a))) {
        if (s->fd>=0) close(s->fd);
        free(s);
        return NULL;
    }
    if (lstat(path,&s->node) || chmod(path,0660) || listen(s->fd,CLIENTS)) {
        stock_close(s);
        return NULL;
    }
    return s;
}

void stock_close(Stock *s)
{
    if (!s) return;
    struct stat node;
    if (!lstat(s->path,&node) && node.st_dev==s->node.st_dev && node.st_ino==s->node.st_ino)
        unlink(s->path);
    for (int i=0; i<CLIENTS; i++) if (s->clients[i].fd>=0) drop(&s->clients[i]);
    close(s->fd);
    free(s);
}

static void broadcast(Stock *s, int mode, const void *buf, size_t size)
{
    for (int i=0; i<CLIENTS; i++) {
        Client *c = &s->clients[i];
        if (c->fd>=0 && c->mode==mode && send(c->fd,buf,size,0)!=(ssize_t)size) drop(c);
    }
}

static void notify(Stock *s, Detection hit, const char *model)
{
    char line[384];
    int n = snprintf(line,sizeof(line),
        "{\"v\":1,\"event\":\"wake_detected\",\"data\":{\"detection_sample\":%" PRIu64
        ",\"score\":%.6f,\"model\":\"%s\",\"source_id\":%d,\"azimuth_deg\":%d}}\n",
        hit.sample,hit.confidence,model,hit.source_id,hit.angle);
    if (n<=0 || (size_t)n>=sizeof(line)) return;
    s->detections++;
    s->focus = wake_focus(hit.source_id, s->next);
    broadcast(s,EVENTS,line,(size_t)n);
}

void stock_processed(Stock *s, const Detection *wake)
{
    s->inference = ring_now();
    s->frames++;
    if (wake) notify(s,*wake,"alexa_v0.1");
}

static void status(const Stock *s, char out[768])
{
    int events=0, audio=0;
    for (int i=0; i<CLIENTS; ++i) {
        if (s->clients[i].fd<0) continue;
        events += s->clients[i].mode==EVENTS;
        audio += s->clients[i].mode==AUDIO;
    }
    int64_t now=ring_now(), capture=s->capture ? now-s->capture : -1;
    int64_t inference=s->inference ? now-s->inference : -1;
    snprintf(out,768,
        "{\"enabled\":true,\"wake_word\":\"Alexa\",\"model_status\":\"loaded\","
        "\"model_loaded\":true,\"model\":\"alexa_v0.1\",\"listener\":\"micd-hybrid\","
        "\"detected_count\":%" PRIu64 ",\"processed_frames\":%" PRIu64 ","
        "\"capture_active\":%s,\"capture_age_ms\":%" PRId64 ","
        "\"inference_active\":%s,\"inference_age_ms\":%" PRId64 ","
        "\"aec_active\":false,\"clap_enabled\":false,\"smoke_alarm_enabled\":false,"
        "\"event_clients\":%d,\"audio_clients\":%d,\"sources\":%d}",
        s->detections,s->frames,capture>=0 && capture<1000 ? "true":"false",capture,
        inference>=0 && inference<1000 ? "true":"false",inference,events,audio,s->sources);
}

/* Accept only the compact, empty-args commands used by the v1 clients.
 * Match the entire line before granting either subscription. */
static void command(Stock *s, Client *c)
{
    char cmd[32], data[768], line[896];
    unsigned long id=0;
    int end=0;
    if (sscanf(c->line,"{\"v\":1,\"id\":%9lu,\"cmd\":\"%31[a-z_]\",\"args\":{}}%n",
               &id,cmd,&end)!=2 || end<=0 || (size_t)end+1!=c->used || c->line[end]!='\n') {
        drop(c);
        return;
    }
    int ok=1;
    if (!strcmp(cmd,"status")) {
        status(s,data);
    } else if (!strcmp(cmd,"subscribe")) {
        strcpy(data,"{\"subscribed\":true}");
        c->mode=EVENTS;
    } else if (!strcmp(cmd,"stream_audio")) {
        strcpy(data,"{\"streaming\":true,\"format\":\"pcm_s16_le\",\"sample_rate\":16000,"
                    "\"channels\":1,\"frame_header_bytes\":24,\"sample_indexed\":true}");
        c->mode=AUDIO;
    } else if (!strcmp(cmd,"listen") && s->capture) {
        notify(s,(Detection){.sample=s->next,.angle=-1,.confidence=1},"button");
        strcpy(data,"{\"listening\":true}");
    } else {
        ok=0;
        strcpy(data,"\"unsupported command or inactive microphone\"");
    }
    int n=snprintf(line,sizeof(line),"{\"v\":1,\"id\":%lu,\"ok\":%s,\"%s\":%s}\n",
                   id,ok?"true":"false",ok?"data":"error",data);
    if (n<=0 || (size_t)n>=sizeof(line) || send(c->fd,line,n,0)!=n || c->mode==REQUEST)
        drop(c);
}

int stock_service(Stock *s, const Listener *p)
{
    int64_t now=ring_now();
    if (p) {
        s->capture=now;
        s->sources=p->count;
        s->next=p->sample+LISTENER_HOP;
    }
    int accepting=1;
    for (int i=0; i<CLIENTS; ++i) {
        Client *c=&s->clients[i];
        if (c->fd<0) {
            if (!accepting) continue;
            int fd=accept(s->fd,NULL,NULL);
            if (fd<0) { accepting=0; continue; }
            if (fcntl(fd,F_SETFL,O_NONBLOCK)) { close(fd); continue; }
            *c=(Client){.fd=fd,.mode=REQUEST,.deadline=now+500};
        }
        if (c->mode==REQUEST && now>=c->deadline) { drop(c); continue; }
        ssize_t n=recv(c->fd,c->line+c->used,sizeof(c->line)-1-c->used,0);
        if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) continue;
        if (n<=0 || c->mode!=REQUEST) { drop(c); continue; }
        c->used+=(size_t)n;
        c->line[c->used]=0;
        if (memchr(c->line,'\n',c->used)) command(s,c);
    }
    if (!p) return 0;

    /* Same sample clock as the detector. The agent buffers the pre-decision
     * audio. Use the held ID once known, falling back to aligned center PCM
     * if it vanishes. Never jump to a different speaker in the same slot. */
    int slot=focus_slot(s->focus,p);
    const int16_t *pcm=slot ? p->pcm[slot-1] : p->center;
    struct {
        uint32_t magic;
        uint16_t version, flags;
        uint64_t first;
        uint32_t count, reserved;
        int16_t samples[LISTENER_HOP];
    } frame={0x3153564c,1,0,p->sample,LISTENER_HOP,0,{0}};
    _Static_assert(sizeof(frame)==24+2*LISTENER_HOP,"LVS1 frame size");
    memcpy(frame.samples,pcm,sizeof(frame.samples));
    broadcast(s,AUDIO,&frame,sizeof(frame));
    return slot;
}

void stock_disconnect(Stock *s)
{
    /* A new capture starts at sample zero. Disconnect the audio client
     * so no turn can bridge a privacy break. */
    s->capture=s->inference=0;
    s->sources=0;
    s->focus=(Focus){0};
    for (int i=0; i<CLIENTS; i++) {
        Client *c=&s->clients[i];
        if (c->fd>=0 && c->mode==AUDIO) drop(c);
    }
}
