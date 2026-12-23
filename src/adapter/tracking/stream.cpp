#include "stream.h"
#include "capture.h"
#include "ears.h"
#ifdef LE_MIC_TRACKING
#include "tracking.h"
#include "echo.h"
#endif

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
#include <new>
#include <vector>

constexpr int PEERS = 12, RAW_BYTES = HOP * STRIDE, GAP_MS = 1200,
    /* Up to two lifecycle events per slot, one header and all PCM. */
    LEGACY_BYTES = TRACKS*(2*128 + 2*HOP) + 384 + RAW_BYTES,
    QUEUE_HOPS = 8;

int stream_listen(const char *path)
{
    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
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
        bind(fd,(sockaddr *)&addr,sizeof(addr))) {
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

enum Mode { REQUEST, HISTORY, LEGACY, RAW, LISTENER, SOURCE, DIRECTION, MONO, TURN, BUTTON, MONITOR, RENDER };

struct CallSettings {
    uint8_t wake = CALL_FOLLOW, action = CALL_MIDDLE;
    int64_t expires = 0;
};

// Optional, read-only USB lab subscription. One sample clock for all
// seven raw lanes, the actual live turn and the pre-delay speaker mix.
// The two call channels stay empty outside the marked call interval.
struct Monitor {
    Listener listener;
    uint64_t capture;
    uint32_t magic;
    int16_t delay_samples;
    uint8_t turn, render;
    float snr_db[SOURCES];
    uint8_t held[SOURCES], mode, reserved[3];
    int16_t raw[MICS][HOP], mic[HOP], speaker[HOP];
};
static_assert(offsetof(Monitor,raw) == 3168 && sizeof(Monitor) == 7776);
struct Peer {
    int fd = -1;
    Mode mode = REQUEST;
    int64_t deadline = 0;
    char request[160] = {};
    size_t received = 0;
    std::vector<uint8_t> data; /* one reply, or a queue of QUEUE_HOPS packets */
    size_t sent = 0, used = 0;
    std::unique_ptr<Spatial> focus;
    uint8_t call = CALL_IDLE;
    uint64_t first = 0;
    bool primed = false;
    int source = 0;
    /* Legacy clients have connection-relative clocks and lifecycle events. */
    uint64_t sample = 0;
    int ids[TRACKS] = {};
};

static int64_t now_ms()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (int64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
}

static void disconnect_peer(Peer *p)
{
    if (p->fd < 0) return;
    close(p->fd);
    *p = Peer{};
}

static void accept_peer(int listener, Peer *p)
{
    int fd = accept(listener,nullptr,nullptr);
    if (fd < 0) return;
    if (!p || fcntl(fd,F_SETFD,FD_CLOEXEC) || fcntl(fd,F_SETFL,O_NONBLOCK)) {
        close(fd);
        return;
    }
    *p = Peer{};
    p->fd = fd;
    p->deadline = now_ms()+500;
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
static int history(Peer *p, const Ears &ears, const char *args)
{
    uint64_t samples, end = ears.end(), angle;
    int azimuth = -1;
    if (!end || !take(&args,"\"samples\":") || !number(&args,&samples) ||
        !samples || samples > 3*RATE) return -1;
    if (take(&args,",\"azimuth\":")) {
        if (!number(&args,&angle) || angle >= 360) return -1;
        azimuth = (int)angle;
    }
    if (take(&args,",\"end\":")) {
        if (!number(&args,&end) || end < samples || end > ears.end()) return -1;
    } else if (samples > end) {
        samples = end;
    }
    if (strcmp(args,"}}\n")) return -1;
    p->mode = HISTORY;
    p->deadline = now_ms()+3000;
    p->used = samples*(azimuth < 0 ? STRIDE : sizeof(int16_t));
    p->data.resize(p->used);
    if (ears.history(end,(int)samples,azimuth,p->data.data()) != (int)samples) return -1;
    return 0;
}

static int source_slot(const Listener *block, int id)
{
    for (int i = 0; i < block->count; i++)
        if (block->id[i] == id) return i;
    return -1;
}

/* Queue [first,end) and live audio on one connection. A delayed wake
 * cannot open capture or claim samples on a replacement sample clock. */
static int turn(Peer *p, const Ears &ears, const char *args, const CallSettings &settings)
{
    uint64_t capture, first, angle = 0, end = ears.end();
    if (!end || !take(&args,"\"capture_id\":") || !number(&args,&capture) ||
        !capture || capture != ears.capture_id() ||
        !take(&args,",\"first\":") || !number(&args,&first) ||
        first > end || end-first > 3*RATE || first%HOP) return -1;
    bool button = take(&args,",\"button\":true");
    if (!button && (!take(&args,",\"azimuth\":") || !number(&args,&angle) || angle>=360))
        return -1;
    /* A history inspection or monitor subscription must not light the ring. */
    bool call = take(&args,",\"call\":true");
    if (strcmp(args,"}}\n")) return -1;
    p->first = first;
    int count = (int)(end-first);
    p->used = count*sizeof(int16_t);
    p->data.resize(p->used + QUEUE_HOPS*HOP*sizeof(int16_t));
    if (button) {
        p->mode = BUTTON;
        if (call) p->call = CALL_CENTER;
        if (call && settings.action==CALL_DISCOVERY && count) {
            // The last buffered hop is the next live Discovery output.
            p->used -= HOP*sizeof(int16_t);
            p->primed = true;
            return ears.discovery_history(first,p->data.data());
        }
        return ears.center_history(first,p->data.data());
    }
    p->focus = ears.focus((int)angle,true);
    if (!p->focus) return -1;
    if (call) p->call = 1 + ((angle+5)/10)%36;
    p->mode = TURN;
    if (call && settings.wake==CALL_MIDDLE) return ears.center_history(first,p->data.data());
    if (count && ears.history(end,count,(int)angle,p->data.data()) != count) return -1;
    return 0;
}

static int handshake(Peer *p, const Ears &ears, const Listener *latest, Beam &beam,
                     CallSettings &settings)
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
    } else if (take(&s,"subscribe_turn\",\"args\":{")) {
        if (settings.expires && now_ms()>=settings.expires) settings = {};
        return turn(p,ears,s,settings);
    } else if (take(&s,"subscribe_detector\",\"args\":{")) {
        if (!ears.capture_id()) return -1;
        p->mode = LISTENER;
        p->used = sizeof(uint64_t);
        bytes = sizeof(Listener);
    } else if (take(&s,"subscribe_listener\",\"args\":{")) {
        p->mode = LISTENER;
        bytes = sizeof(Listener);
    } else if (take(&s,"subscribe_monitor\",\"args\":{")) {
        if (!ears.end()) return -1; // Never start capture for diagnostics.
        p->mode = MONITOR;
        bytes = sizeof(Monitor);
    } else if (take(&s,"subscribe_render\",\"args\":{\"capture_id\":")) {
        if (!ears.end() || !number(&s,&value) || value != ears.capture_id() ||
            !take(&s,",\"first\":") || !number(&s,&p->first) ||
            p->first > ears.end() || p->first%HOP) return -1;
        p->mode = RENDER;
        bytes = sizeof(CallRender);
    } else if (take(&s,"call_settings\",\"args\":{")) {
        if (!ears.end() || strcmp(s,"}}\n")) return -1;
        if (settings.expires && now_ms()>=settings.expires) settings = {};
        p->mode = HISTORY;
        p->data = {uint8_t(settings.wake-CALL_FOLLOW),uint8_t(settings.action-CALL_MIDDLE)};
        p->used = 2;
        return 0;
    } else if (take(&s,"call_debug\",\"args\":{\"wake\":")) {
        uint64_t action;
        if (!ears.end() || !number(&s,&value) || value>2 ||
            !take(&s,",\"action\":") || !number(&s,&action) || action>1 ||
            strcmp(s,"}}\n")) return -1;
        // Renewed over USB. Browser, server or cable loss restores normal DSP.
        settings.wake = value==2 ? CALL_MIDDLE : value==1 ? CALL_HOLD : CALL_FOLLOW;
        settings.action = action ? CALL_DISCOVERY : CALL_MIDDLE;
        settings.expires = value || action ? now_ms()+12000 : 0;
        p->mode = HISTORY;
        p->data.assign(1,1);
        p->used = 1;
        return 0;
    } else if (take(&s,"subscribe_source\",\"args\":{\"id\":")) {
        if (!number(&s,&value) || !value || value > INT32_MAX ||
            source_slot(latest,(int)value) < 0) return -1;
        p->mode = SOURCE;
        p->source = (int)value;
    } else if (take(&s,"subscribe_direction\",\"args\":{\"azimuth\":")) {
        if (!number(&s,&value) || value >= 360) return -1;
        bool follow = take(&s,",\"follow\":true");
        if (!follow) (void)take(&s,",\"follow\":false");
        p->mode = DIRECTION;
        p->focus = ears.focus((int)value,follow);
        if (!p->focus) return -1;
    } else if (take(&s,"get_history\",\"args\":{")) {
        return history(p,ears,s);
    } else if (take(&s,"hold_source\",\"args\":{\"id\":")) {
        uint64_t ms;
        if (!number(&s,&value) || !value || value > INT32_MAX ||
            !take(&s,",\"ms\":") || !number(&s,&ms) || ms > 30000 ||
            strcmp(s,"}}\n") || source_slot(latest,(int)value) < 0) return -1;
        /* One-shot control requests never start or keep capture alive. */
        if (beam.hold((int)value,(unsigned)((ms+15)/16))) return -1;
        p->mode = HISTORY;
        p->data.assign(1,1);
        p->used = 1;
        return 0;
    } else {
        return -1;
    }
    if (strcmp(s,"}}\n")) return -1;
    /* A three-source legacy packet exceeds the default 8 KiB Unix socket
     * buffer on macOS. Let at least a complete packet fit in one write. */
    int buffer = (int)(bytes*QUEUE_HOPS);
    if (buffer > 8192)
        (void)setsockopt(p->fd,SOL_SOCKET,SO_SNDBUF,&buffer,sizeof(buffer));
    p->data.resize(p->used + bytes*QUEUE_HOPS);
    if (p->used) {
        uint64_t id = ears.capture_id();
        memcpy(p->data.data(),&id,sizeof(id));
    }
    return 0;
}

/* One nonblocking write per poll turn. A slow reader can lose its own
 * connection but can never hold up the microphone or another subscriber. */
static int flush(Peer *p)
{
    size_t left = p->used-p->sent;
    ssize_t n = write(p->fd,p->data.data()+p->sent,left > 65536 ? 65536 : left);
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
    if (size > p->data.size()-p->used) return -1;
    memcpy(p->data.data()+p->used,data,size);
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
 * A null frame retires all remaining IDs at the next sample boundary. */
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

// Every mode, including the centre microphone, uses the same sample clock.
// Keep the following beam warm during a comparison. A switch must neither
// repeat nor lose the 16 ms of lookahead used by the array.
static uint8_t call_audio(Peer &p, const Ears &ears, const Listener &listener,
                          const CallSettings &settings, const int16_t *previous_center,
                          int16_t *mono)
{
    bool button = p.mode == BUTTON;
    uint8_t mode = button ? settings.action : settings.wake;
    if (button) {
        p.call = 1 + ears.discovery_angle()/10;
        memcpy(mono,listener.discovery,sizeof(listener.discovery));
    } else {
        p.focus->follow(mode != CALL_HOLD);
        p.call = 1 + ears.render(*p.focus,mono)/10;
    }
    if (mode == CALL_MIDDLE) {
        p.call = CALL_CENTER;
        memcpy(mono,previous_center,sizeof(listener.center));
    }
    return mode;
}

static int publish(Peer *p, const uint8_t *raw, const Ears &ears,
                   const Frame *frame, const Audio *audio,
                   const Listener *listener, const int16_t *call_pcm = nullptr,
                   const Monitor *monitor = nullptr, const CallRender *render = nullptr)
{
    if (p->sent) {
        p->used -= p->sent;
        memmove(p->data.data(),p->data.data()+p->sent,p->used);
        p->sent = 0;
    }
    if (call_pcm) {
        if (!p->primed) { p->primed = true; return 0; }
        return append(p,call_pcm,sizeof(listener->center));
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
    case MONITOR:
        return append(p,monitor,sizeof(*monitor));
    case RENDER:
        return append(p,render,sizeof(*render));
    case BUTTON:
        return append(p,listener->center,sizeof(listener->center));
    case SOURCE: {
        int slot = source_slot(listener,p->source);
        if (slot < 0) return -1; /* Never follow a new occupant of the slot. */
        return append(p,listener->pcm[slot],sizeof(listener->pcm[slot]));
    }
    case TURN:
    case DIRECTION: {
        int16_t mono[HOP];
        int bearing = ears.render(*p->focus,mono);
        if (p->call) p->call = 1 + bearing/10;
        /* Spatial output lags input by one hop. The first output is
         * already in history, and still contains discovery overlap. */
        if (p->mode == TURN) { p->mode = DIRECTION; return 0; }
        return append(p,mono,sizeof(mono));
    }
    default:
        return -1;
    }
}

static bool subscribed(const Peer *peers)
{
    for (int i = 0; i < PEERS; i++)
        if (peers[i].mode != REQUEST && peers[i].mode != HISTORY &&
            peers[i].mode != MONITOR && peers[i].mode != RENDER) return true;
    return false;
}

int stream_one(int listener, const Mic *mics, int count, const char *binary,
               volatile sig_atomic_t *stop)
{
    Peer peers[PEERS];
    std::unique_ptr<Beam> beam;
    std::unique_ptr<Ears> ears;
    try {
        beam = std::make_unique<Beam>(mics,count,Beam::Output::Streams);
        ears = std::make_unique<Ears>(mics,count);
    } catch (const std::bad_alloc &) {
        fputs("Failed to initialise beamformer.\n",stderr);
        return 1;
    }
    Capture cap;
    Listener latest = {};
    CallSettings settings;
    uint8_t raw[RAW_BYTES], previous[RAW_BYTES];
#ifdef LE_MIC_TRACKING
    Echo echo;
    uint8_t filtered[RAW_BYTES], previous_clean[RAW_BYTES];
    bool previous_aec = false;
    int16_t previous_render[HOP];
    int previous_delay = -1;
#else
    const uint8_t *previous_clean = previous;
#endif
    int pending = 0, filled = 0, result = 0;
    int64_t expires = 0;

    while (!*stop) {
        pollfd fds[PEERS+2] = {};
        fds[0].fd = listener;
        fds[1].fd = cap.descriptor();
        fds[0].events = fds[1].events = POLLIN;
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
        if (*stop || (cap.running() && now >= expires)) break;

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
        if (cap.running() && (!subscribed(peers) || (writing && !capture_permitted()))) break;
        Peer *available = nullptr;
        for (int i = 0; i < PEERS; i++) {
            Peer *p = &peers[i];
            short re = fds[i+2].revents;
            if (p->fd >= 0 && (re & POLLIN) && handshake(p,*ears,&latest,*beam,settings)) disconnect_peer(p);
            if (p->fd >= 0 && (re & POLLOUT) && flush(p)) disconnect_peer(p);
            if (p->fd < 0) available = p;
        }
        if (cap.running() && !subscribed(peers)) break;
        if (fds[0].revents & POLLIN) accept_peer(listener,available);
        if (!cap.running()) {
            if (!subscribed(peers)) continue;
#ifdef LE_MIC_TRACKING
            if (*stop || !capture_permitted() || mic_tracking_prepare()) break;
            echo.start();
#endif
            if (*stop || cap.start(binary)) break;
            expires = now_ms()+GAP_MS;
            continue;
        }
        if (!(fds[1].revents & POLLIN)) {
            if (fds[1].revents & (POLLERR|POLLHUP|POLLNVAL)) break;
            continue;
        }
        int got = cap.read(raw+filled,RAW_BYTES-filled);
        if (got <= 0 || *stop) break;
        filled += got;
        if (filled < RAW_BYTES) continue;
        expires = now_ms()+GAP_MS;
        filled = 0;
        if (!pending && !memcmp(raw,"RIFF",4)) break;
        Frame frame;
        Audio audio;
#ifdef LE_MIC_TRACKING
        memcpy(filtered,raw,RAW_BYTES);
        bool aec = echo.process(filtered);
        const uint8_t *clean = filtered;
#else
        const uint8_t *clean = raw;
#endif
        beam->process(clean,HOP,nullptr,&frame,&audio);
        /* The overlap-add outputs belong to the previous raw hop. Commit
         * only aligned, privacy-checked audio to both the ring and streams. */
        if (pending && !*stop) {
#ifdef LE_MIC_TRACKING
            mic_tracking_samples(previous_clean,HOP,calibrated,previous_aec);
#endif
            if (settings.expires && now >= settings.expires) settings = {};
            int16_t previous_center[HOP], mono[HOP];
            memcpy(previous_center,latest.center,sizeof(previous_center));
            ears->push(previous_clean,&frame,&audio,&latest,previous);
            /* Publish the same selected beam to the turn, ring and monitor. */
            Peer *call = nullptr;
            Monitor block, *monitor = nullptr;
            for (Peer &p : peers) {
                if (p.call && !call) call = &p;
                if (p.mode == MONITOR) monitor = &block;
            }
            uint8_t mode = 0;
            if (call) {
                mode = call_audio(*call,*ears,latest,settings,previous_center,mono);
                latest.call = call->call;
            }
            if (monitor) {
                block = {};
                block.listener = latest;
                block.mode = mode;
                if (call && call->primed) {
                    block.turn = call->call;
                    memcpy(block.mic,mono,sizeof(mono));
                }
                block.capture = ears->capture_id();
                block.magic = 0x314d454c; // LEM1, little endian
                block.delay_samples = -1;
                for (int m = 0; m < MICS; ++m)
                    for (int i = 0; i < HOP; ++i)
                        block.raw[m][i] = decode(previous+i*STRIDE,m);
                for (int i = 0, s = 0; i < TRACKS; ++i) {
                    if (frame.bearing[i] < 0) continue;
                    block.snr_db[s] = frame.snr_db[i];
                    block.held[s++] = frame.held[i];
                }
#ifdef LE_MIC_TRACKING
                if (call && previous_aec) {
                    block.render = 1;
                    block.delay_samples = (int16_t)previous_delay;
                    memcpy(block.speaker,previous_render,sizeof(previous_render));
                }
#endif
            }
            for (int i = 0; i < PEERS; i++) {
                Peer *p = &peers[i];
                if (p->mode == REQUEST || p->mode == HISTORY) continue;
                CallRender render;
                if (p->mode == RENDER) {
                    if (!call || p->first != call->first) {
                        disconnect_peer(p);
                        continue;
                    }
                    render = {};
                    render.magic = CALL_RENDER_MAGIC;
                    render.capture = ears->capture_id();
                    render.sample = latest.sample;
                    render.call = call->call;
                    render.mode = mode;
#ifdef LE_MIC_TRACKING
                    if (previous_aec) {
                        render.render = 1;
                        memcpy(render.speaker,previous_render,sizeof(render.speaker));
                    }
#endif
                }
                if (publish(p,previous,*ears,&frame,&audio,&latest,p==call ? mono : nullptr,
                            monitor,&render) ||
                    (p->used && flush(p)))
                    disconnect_peer(p);
            }
            if (!subscribed(peers)) break;
        }
#ifdef LE_MIC_TRACKING
        memcpy(previous_clean,clean,RAW_BYTES);
        previous_aec = aec;
        if (aec) {
            memcpy(previous_render,echo.render(),sizeof(previous_render));
            previous_delay = echo.delay_samples();
        }
#endif
        memcpy(previous,raw,RAW_BYTES);
        pending = 1;
    }

    /* Drop pending audio on every exit, including mute or a capture gap.
     * Legacy removals may only follow a complete, already delivered hop. */
#ifdef LE_MIC_TRACKING
    mic_tracking_stop();
    memset(calibrated,0,sizeof(calibrated));
#endif
    cap.stop();
    for (int i = 0; i < PEERS; i++) {
        Peer *p = &peers[i];
        if (p->mode == LEGACY && !p->used && !changes(p,nullptr) && p->used)
            (void)flush(p);
        disconnect_peer(p);
    }
    return result;
}
