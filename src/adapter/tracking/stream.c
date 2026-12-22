#define _POSIX_C_SOURCE 200809L
#include "stream.h"
#include "capture.h"
#include "ears.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum {
    PEERS = 12, RAW_BYTES = HOP * STRIDE, GAP_MS = 1200,
    /* Up to two lifecycle events per slot, one header and all PCM. */
    LEGACY_BYTES = TRACKS*(2*128 + 2*HOP) + 384 + RAW_BYTES,
    QUEUE_HOPS = 8
};

int stream_listen(const char *path)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    size_t len = strlen(path);
    if (len >= sizeof(addr.sun_path)) { errno = ENAMETOOLONG; return -1; }
    memcpy(addr.sun_path,path,len+1);
    char *slash = strrchr(addr.sun_path,'/');
    if (!slash || slash == addr.sun_path || !slash[1]) { errno = EINVAL; return -1; }
    *slash = 0;
    struct stat dir;
    if (lstat(addr.sun_path,&dir)) return -1;
    if (!S_ISDIR(dir.st_mode) || dir.st_uid != geteuid() || (dir.st_mode & 077)) {
        errno = EACCES;
        return -1;
    }
    *slash = '/';
    int fd = socket(AF_UNIX,SOCK_STREAM,0);
    if (fd < 0) return -1;
    if (fcntl(fd,F_SETFD,FD_CLOEXEC) || fcntl(fd,F_SETFL,O_NONBLOCK) ||
        bind(fd,(struct sockaddr *)&addr,sizeof(addr))) {
        close(fd);
        return -1; /* Never unlink a pre-existing socket. */
    }
    if (chmod(path,0600) || listen(fd,PEERS)) {
        close(fd);
        unlink(path);
        return -1;
    }
    fprintf(stderr,"Listening on %s. Capture starts on a live subscription.\n",path);
    return fd;
}

#ifdef LE_MIC_TRACKING
/* The installed adapter supplies calibration, live mix settings and the
 * shared /mic.sock beam snapshot. Only one capture session runs at a time. */
static int16_t calibrated[HOP];
#endif

enum Mode { REQUEST, HISTORY, LEGACY, RAW, LISTENER, SOURCE, DIRECTION, MONO };
typedef struct {
    int fd;
    enum Mode mode;
    int64_t deadline;
    char request[160];
    size_t received;
    uint8_t *data;
    size_t capacity, sent, used;
    Focus *focus;
    int source;
    /* Legacy clients have connection-relative clocks and lifecycle events. */
    uint64_t sample;
    int ids[TRACKS];
} Peer;

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (int64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
}

static void disconnect_peer(Peer *p)
{
    if (p->fd < 0) return;
    close(p->fd);
    if (p->focus) ears_unfocus(p->focus);
    free(p->data);
    *p = (Peer){.fd=-1};
}

static void accept_peer(int listener, Peer *p)
{
    int fd = accept(listener,NULL,NULL);
    if (fd < 0) return;
    if (!p || fcntl(fd,F_SETFD,FD_CLOEXEC) || fcntl(fd,F_SETFL,O_NONBLOCK)) {
        close(fd);
        return;
    }
    *p = (Peer){.fd=fd,.deadline=now_ms()+500};
}

/* Parse only the compact v1 request grammar. In particular, never send
 * microphone bytes in response to an unsupported or partial command. */
static int take(const char **s, const char *prefix)
{
    size_t len = strlen(prefix);
    if (strncmp(*s,prefix,len)) return 0;
    *s += len;
    return 1;
}

static int number(const char **s, uint64_t *value)
{
    if (**s < '0' || **s > '9') return 0;
    char *end;
    errno = 0;
    *value = strtoull(*s,&end,10);
    if (errno || (**s == '0' && end != *s+1)) return 0;
    *s = end;
    return 1;
}

/* Snapshot the interval once. The ring can wrap while the client reads. */
static int history(Peer *p, const Ears *ears, const char *args)
{
    uint64_t samples, end = ears_end(ears), angle;
    int azimuth = -1;
    if (!end || !take(&args,"\"samples\":") || !number(&args,&samples) ||
        !samples || samples > 3*RATE) return -1;
    if (take(&args,",\"azimuth\":")) {
        if (!number(&args,&angle) || angle >= 360) return -1;
        azimuth = (int)angle;
    }
    if (take(&args,",\"end\":")) {
        if (!number(&args,&end) || end < samples || end > ears_end(ears)) return -1;
    } else if (samples > end) {
        samples = end;
    }
    if (strcmp(args,"}}\n")) return -1;
    p->mode = HISTORY;
    p->deadline = now_ms()+3000;
    p->used = samples*(azimuth < 0 ? STRIDE : sizeof(int16_t));
    p->data = malloc(p->used);
    if (!p->data || ears_history(ears,end,(int)samples,azimuth,p->data) != (int)samples)
        return -1;
    return 0;
}

static int source_slot(const Listener *block, int id)
{
    for (int i = 0; i < block->count; i++)
        if (block->id[i] == id) return i;
    return -1;
}

static int handshake(Peer *p, Ears *ears, const Listener *latest, Beam *beam)
{
    size_t left = sizeof(p->request)-1-p->received;
    ssize_t got = read(p->fd,p->request+p->received,left);
    if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (got <= 0 || memchr(p->request+p->received,0,got)) return -1;
    p->received += got;
    p->request[p->received] = 0;
    const char *s = p->request;
    if (!strchr(s,'\n')) return (size_t)got < left ? 0 : -1;
    if (!take(&s,"{\"v\":1,\"id\":1,\"cmd\":\"")) return -1;
    uint64_t value;
    size_t bytes = sizeof(int16_t)*HOP;
    if (take(&s,"stream_sources\",\"args\":{")) {
        p->mode = LEGACY;
        bytes = LEGACY_BYTES;
    } else if (take(&s,"subscribe_raw\",\"args\":{")) {
        p->mode = RAW;
        bytes = RAW_BYTES;
#ifdef LE_MIC_TRACKING
    } else if (take(&s,"subscribe_mono\",\"args\":{")) {
        p->mode = MONO;
#endif
    } else if (take(&s,"subscribe_listener\",\"args\":{")) {
        p->mode = LISTENER;
        bytes = sizeof(Listener);
    } else if (take(&s,"subscribe_source\",\"args\":{\"id\":")) {
        if (!number(&s,&value) || !value || value > INT32_MAX ||
            source_slot(latest,(int)value) < 0) return -1;
        p->mode = SOURCE;
        p->source = (int)value;
    } else if (take(&s,"subscribe_direction\",\"args\":{\"azimuth\":")) {
        if (!number(&s,&value) || value >= 360) return -1;
        int follow = take(&s,",\"follow\":true");
        if (!follow) (void)take(&s,",\"follow\":false");
        p->mode = DIRECTION;
        p->focus = follow ? ears_focus_follow(ears,(int)value) : ears_focus(ears,(int)value);
        if (!p->focus) return -1;
    } else if (take(&s,"get_history\",\"args\":{")) {
        return history(p,ears,s);
    } else if (take(&s,"hold_source\",\"args\":{\"id\":")) {
        uint64_t ms;
        if (!number(&s,&value) || !value || value > INT32_MAX ||
            !take(&s,",\"ms\":") || !number(&s,&ms) || ms > 30000 ||
            strcmp(s,"}}\n") || source_slot(latest,(int)value) < 0) return -1;
        /* One-shot control requests never start or keep capture alive. */
        p->data = malloc(1);
        if (!p->data || beam_hold(beam,(int)value,(unsigned)((ms+15)/16))) return -1;
        p->mode = HISTORY;
        p->data[0] = 1;
        p->used = 1;
        return 0;
    } else {
        return -1;
    }
    if (strcmp(s,"}}\n")) return -1;
    p->capacity = bytes*QUEUE_HOPS;
    /* A three-source legacy packet exceeds the default 8 KiB Unix socket
     * buffer on macOS. Let at least a complete packet fit in one write. */
    int buffer = (int)p->capacity;
    if (buffer > 8192)
        (void)setsockopt(p->fd,SOL_SOCKET,SO_SNDBUF,&buffer,sizeof(buffer));
    p->data = malloc(p->capacity);
    return p->data ? 0 : -1;
}

/* One nonblocking write per poll turn. A slow reader can lose its own
 * connection but can never hold up the microphone or another subscriber. */
static int flush(Peer *p)
{
    size_t left = p->used-p->sent;
    ssize_t n = write(p->fd,p->data+p->sent,left > 65536 ? 65536 : left);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n <= 0) return -1;
    p->sent += n;
    if (p->sent == p->used) {
        p->sent = p->used = 0;
        if (p->mode == HISTORY) return -1;
    }
    return 0;
}

static int append(Peer *p, const void *data, size_t size)
{
    if (size > p->capacity-p->used) return -1;
    memcpy(p->data+p->used,data,size);
    p->used += size;
    return 0;
}

static int event(Peer *out, int id, const char *type)
{
    char line[128];
    int n = snprintf(line,sizeof(line),
        "{\"type\":\"%s\",\"sample\":%" PRIu64 ",\"id\":%d}\n",type,out->sample,id);
    if (n < 0 || (size_t)n >= sizeof(line)) return -1;
    return append(out,line,n);
}

/* A slot stays with one track until expiry. Only publish confirmed tracks.
 * A NULL frame retires all remaining IDs at the next sample boundary. */
static int changes(Peer *out, const Frame *frame)
{
    for (int s = 0; s < TRACKS; s++) {
        int id = frame && frame->bearing[s] >= 0 ? frame->id[s] : 0;
        if (id == out->ids[s]) continue;
        if (out->ids[s] && event(out,out->ids[s],"source_removed")) return -1;
        if (id && event(out,id,"source_added")) return -1;
        out->ids[s] = id;
    }
    return 0;
}

static int legacy(Peer *out, const uint8_t *raw, const Frame *frame, const Audio *audio,
                  const Listener *listener)
{
    if (changes(out,frame)) return -1;
    char header[384];
    int n = snprintf(header,sizeof(header),
        "{\"type\":\"audio\",\"sample\":%" PRIu64 ",\"samples\":%d,"
        "\"raw_bytes\":%d,\"growth_deg\":[",out->sample,HOP,RAW_BYTES);
    if (n < 0 || (size_t)n >= sizeof(header)) return -1;
    for (int k = 0; k < 3 && listener->growth[k]; k++) {
        int len = snprintf(header+n,sizeof(header)-n,"%s%d", k ? "," : "",
                           10*(listener->growth[k]-1));
        if (len < 0 || (size_t)len >= sizeof(header)-n) return -1;
        n += len;
    }
    const char middle[] = "],\"sources\":[";
    if (sizeof(header)-n < sizeof(middle)) return -1;
    memcpy(header+n,middle,sizeof(middle)-1);
    n += sizeof(middle)-1;
    int count = 0;
    for (int s = 0; s < TRACKS; s++) {
        if (!out->ids[s]) continue;
        int len = snprintf(header+n,sizeof(header)-n,
            "%s{\"id\":%d,\"azimuth_deg\":%d,\"snr_db\":%.1f,\"held\":%s}",
            count++ ? "," : "",out->ids[s],frame->bearing[s]*5,
            frame->snr_db[s],frame->held[s] ? "true" : "false");
        if (len < 0 || (size_t)len >= sizeof(header)-n) return -1;
        n += len;
    }
    if (sizeof(header)-n < 3) return -1;
    memcpy(header+n,"]}\n",3);
    if (append(out,header,n+3) || append(out,raw,RAW_BYTES)) return -1;
    for (int s = 0; s < TRACKS; s++) {
        if (out->ids[s] && append(out,audio->source[s],sizeof(audio->source[s]))) return -1;
    }
    out->sample += HOP;
    return 0;
}

static int publish(Peer *p, const uint8_t *raw, const Frame *frame, const Audio *audio,
                   const Listener *listener)
{
    if (p->sent) {
        p->used -= p->sent;
        memmove(p->data,p->data+p->sent,p->used);
        p->sent = 0;
    }
    switch (p->mode) {
    case LEGACY:
        return legacy(p,raw,frame,audio,listener);
    case RAW:
        return append(p,raw,RAW_BYTES);
#ifdef LE_MIC_TRACKING
    case MONO:
        return append(p,calibrated,sizeof(calibrated));
#endif
    case LISTENER:
        return append(p,listener,sizeof(*listener));
    case SOURCE: {
        int slot = source_slot(listener,p->source);
        if (slot < 0) return -1; /* Never follow a new occupant of the slot. */
        return append(p,listener->pcm[slot],sizeof(listener->pcm[slot]));
    }
    case DIRECTION: {
        int16_t mono[HOP];
        if (ears_render(p->focus,raw,mono)) return -1;
        return append(p,mono,sizeof(mono));
    }
    default:
        return -1;
    }
}

static int subscribed(const Peer *peers)
{
    for (int i = 0; i < PEERS; i++)
        if (peers[i].mode != REQUEST && peers[i].mode != HISTORY) return 1;
    return 0;
}

int stream_one(int listener, const Mic *mics, int count, const char *binary,
               volatile sig_atomic_t *stop)
{
    Peer peers[PEERS] = {0};
    for (int i = 0; i < PEERS; i++) peers[i].fd = -1;
    Beam *beam = beam_init(mics,count);
    Ears *ears = beam ? ears_new(mics,count) : NULL;
    if (!ears) {
        fputs("Failed to initialise beamformer.\n",stderr);
        free(beam);
        return 1;
    }
    Capture cap = {.fd=-1,.pid=-1};
    Listener latest = {0};
    uint8_t raw[RAW_BYTES], previous[RAW_BYTES];
    int pending = 0, filled = 0, result = 0;
    int64_t expires = 0;

    while (!*stop) {
        struct pollfd fds[PEERS+2] = {
            {.fd=listener,.events=POLLIN}, {.fd=cap.fd,.events=POLLIN}
        };
        for (int i = 0; i < PEERS; i++) {
            fds[i+2].fd = peers[i].fd;
            fds[i+2].events = POLLIN | (peers[i].used ? POLLOUT : 0);
        }
        int ready = poll(fds,PEERS+2,100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (fds[0].revents & (POLLERR|POLLHUP|POLLNVAL))) {
            result = 1;
            break;
        }
        int64_t now = now_ms();
        if (*stop || (cap.fd >= 0 && now >= expires)) break;

        /* Retire disconnected peers before considering new requests. A
         * history read or a pending handshake never keeps a capture alive. */
        int writing = 0;
        for (int i = 0; i < PEERS; i++) {
            Peer *p = &peers[i];
            if (p->fd < 0) continue;
            short re = fds[i+2].revents;
            if ((re & (POLLERR|POLLHUP|POLLNVAL)) ||
                (p->mode != REQUEST && (re & POLLIN)) ||
                ((p->mode == REQUEST || p->mode == HISTORY) && now >= p->deadline)) {
                disconnect_peer(p);
            } else if (re & POLLOUT) {
                writing = 1;
            }
        }
        if (cap.fd >= 0 && (!subscribed(peers) || (writing && !capture_permitted()))) break;
        Peer *available = NULL;
        for (int i = 0; i < PEERS; i++) {
            Peer *p = &peers[i];
            short re = fds[i+2].revents;
            if (p->fd >= 0 && (re & POLLIN) && handshake(p,ears,&latest,beam)) disconnect_peer(p);
            if (p->fd >= 0 && (re & POLLOUT) && flush(p)) disconnect_peer(p);
            if (p->fd < 0) available = p;
        }
        if (cap.fd >= 0 && !subscribed(peers)) break;
        if (fds[0].revents & POLLIN) accept_peer(listener,available);
        if (cap.fd < 0) {
            if (!subscribed(peers)) continue;
#ifdef LE_MIC_TRACKING
            if (*stop || !capture_permitted() || mic_tracking_prepare()) break;
#endif
            if (*stop || capture_start(&cap,binary)) break;
            expires = now_ms()+GAP_MS;
            continue;
        }
        if (!(fds[1].revents & POLLIN)) {
            if (fds[1].revents & (POLLERR|POLLHUP|POLLNVAL)) break;
            continue;
        }
        int got = capture_read(&cap,raw+filled,RAW_BYTES-filled);
        if (got <= 0 || *stop) break;
        filled += got;
        if (filled < RAW_BYTES) continue;
        expires = now_ms()+GAP_MS;
        filled = 0;
        if (!pending && !memcmp(raw,"RIFF",4)) break;
        Frame frame;
        Audio audio;
        beam_process(beam,raw,HOP,NULL,&frame,&audio);
        /* The overlap-add outputs belong to the previous raw hop. Commit
         * only aligned, privacy-checked audio to both the ring and streams. */
        if (pending && !*stop) {
#ifdef LE_MIC_TRACKING
            mic_tracking_samples(previous,HOP,calibrated);
#endif
            ears_push(ears,previous,&frame,&audio,&latest);
            for (int i = 0; i < PEERS; i++) {
                Peer *p = &peers[i];
                if (p->mode == REQUEST || p->mode == HISTORY) continue;
                if (publish(p,previous,&frame,&audio,&latest) || flush(p))
                    disconnect_peer(p);
            }
            if (!subscribed(peers)) break;
        }
        memcpy(previous,raw,RAW_BYTES);
        pending = 1;
    }

    /* Drop pending audio on every exit, including mute or a capture gap.
     * Legacy removals may only follow a complete, already delivered hop. */
#ifdef LE_MIC_TRACKING
    mic_tracking_stop();
    memset(calibrated,0,sizeof(calibrated));
#endif
    if (cap.fd >= 0) capture_stop(&cap);
    for (int i = 0; i < PEERS; i++) {
        Peer *p = &peers[i];
        if (p->mode == LEGACY && !p->used && !changes(p,NULL) && p->used)
            (void)flush(p);
        disconnect_peer(p);
    }
    ears_free(ears);
    free(beam);
    return result;
}
