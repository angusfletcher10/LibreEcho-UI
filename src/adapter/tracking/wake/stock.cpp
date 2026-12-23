/* Optional v1 wakeword.sock endpoint for the installed LibreEcho agent.
 * Every operation on the inference path is nonblocking. Never evict a
 * socket already owned by a service or send PCM to an unconfirmed peer. */
#include "stock.h"
#include "../ring.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void drop(int &fd)
{
    close(fd);
    fd = -1;
}

std::unique_ptr<Stock> Stock::open(const char *path, const char *tracking, bool call_ring)
{
    sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    if (!*path || strlen(path) >= sizeof(a.sun_path)) { errno=EINVAL; return nullptr; }
    /* The tracking socket is embedded in the subscription's JSON reply. */
    if (!*tracking || strlen(tracking) >= sizeof(a.sun_path)) { errno=EINVAL; return nullptr; }
    for (const char *p = tracking; *p; ++p)
        if ((unsigned char)*p < 32 || *p == '"' || *p == '\\') { errno=EINVAL; return nullptr; }
    strcpy(a.sun_path,path);
    std::unique_ptr<Stock> s(new Stock(path,tracking,call_ring));
    s->fd = socket(AF_UNIX,SOCK_STREAM,0);
    if (s->fd<0 || fcntl(s->fd,F_SETFL,O_NONBLOCK) ||
        bind(s->fd,(sockaddr *)&a,sizeof(a))) {
        /* The path is not ours. Leave it alone. */
        int error = errno;
        if (s->fd>=0) drop(s->fd);
        s.reset();
        errno = error;
        return nullptr;
    }
    if (lstat(path,&s->node) || chmod(path,0660) || listen(s->fd,CLIENTS)) {
        int error = errno;
        s.reset();
        errno = error;
        return nullptr;
    }
    return s;
}

Stock::~Stock()
{
    if (fd<0) return;
    struct stat now;
    if (!lstat(path,&now) && now.st_dev==node.st_dev && now.st_ino==node.st_ino)
        unlink(path);
    for (Client &c : clients) if (c.fd>=0) drop(c.fd);
    close(fd);
}

void Stock::broadcast(Mode mode, const void *buf, size_t size)
{
    for (Client &c : clients)
        if (c.fd>=0 && c.mode==mode && send(c.fd,buf,size,0)!=(ssize_t)size) drop(c.fd);
}

void Stock::notify(const Detection &hit, const char *model)
{
    char line[384];
    int n = snprintf(line,sizeof(line),
        "{\"v\":1,\"event\":\"wake_detected\",\"data\":{\"detection_sample\":%" PRIu64
        ",\"score\":%.6f,\"model\":\"%s\",\"source_id\":%d,\"azimuth_deg\":%d,"
        "\"capture_id\":%" PRIu64 ",\"emitted_sample\":%" PRIu64 ",\"call_ring\":%s}}\n",
        hit.sample,hit.confidence,model,hit.source_id,hit.angle,capture_id,next,
        call_ring ? "true" : "false");
    if (n<=0 || (size_t)n>=sizeof(line)) return;
    detections++;
    focus = wake_focus(hit.source_id, next);
    broadcast(EVENTS,line,(size_t)n);
}

void Stock::processed(const Detection *wake)
{
    inference = ring_now();
    frames++;
    if (wake) notify(*wake,"alexa_v0.1");
}

/* Optional read-only subscription. Emit a row only after both workers have
 * finished, on the same sample clock as subscribe_listener. No audio. */
void Stock::trace(const Detector &detector, const Detection *wake)
{
    bool subscribed = false;
    for (const Client &c : clients) subscribed |= c.fd>=0 && c.mode==TRACE;
    if (!subscribed) return;

    const auto t = detector.trace();
    char line[1792];
    size_t used = 0;
    auto append = [&](const char *fmt, auto... args) {
        if (used >= sizeof(line)) return;
        int n = snprintf(line+used,sizeof(line)-used,fmt,args...);
        used = n<0 ? sizeof(line) : used+n;
    };
    auto window = [&](const ScoreWindow &s) {
        append("{\"id\":%d,\"score\":%.6f,\"peak\":%.6f,\"speech\":%d,\"support\":%d,"
               "\"calls\":%d,\"skipped\":%d,\"hold\":%d}",
               s.id,s.score,s.peak,s.speech,s.support,s.calls,s.skipped,s.hold);
    };
    append("{\"sample\":%" PRIu64 ",\"policy\":\"%s\",\"discovery\":",
           t.sample,t.priority ? "priority" : "hybrid");
    if (t.scored) window(t.discovery);
    else append("null,\"conversation\":%s",t.conversation ? "true" : "false");
    append(",\"source\":%s",t.source ? "" : "null");
    if (t.source) window(*t.source);
    append(",\"second\":%s",t.second ? "" : "null");
    if (t.second) window(*t.second);
    append(",\"decide\":%" PRIu64 ",\"lockout\":%" PRIu64 ",\"calls\":%d,"
           "\"skipped\":%d,\"hold\":%d,\"guarded\":%s,\"candidates\":[",
           t.decide,t.lockout,t.calls,t.skipped,t.hold,t.guarded ? "true" : "false");
    for (int i=0; i<t.count; ++i) {
        const auto &s = t.candidates[i];
        append("%s{\"id\":%d,\"gap\":%d,\"active\":%d,\"penalty\":%.3f,\"status\":\"%s\"}",
               i ? "," : "",s.id,s.gap,s.active,s.penalty,s.status);
    }
    auto event = wake ? detection_json(*wake) : std::string("null");
    if (event.ends_with('\n')) event.pop_back();
    append("],\"hit\":%s}\n",event.c_str());
    if (used < sizeof(line)) broadcast(TRACE,line,used);
}

void Stock::status(char out[768]) const
{
    int events=0, audio=0;
    for (const Client &c : clients) {
        if (c.fd<0) continue;
        events += c.mode==EVENTS;
        audio += c.mode==AUDIO;
    }
    int64_t now=ring_now(), capture_age=capture ? now-capture : -1;
    int64_t inference_age=inference ? now-inference : -1;
    snprintf(out,768,
        "{\"enabled\":true,\"wake_word\":\"Alexa\",\"model_status\":\"loaded\","
        "\"model_loaded\":true,\"model\":\"alexa_v0.1\",\"listener\":\"micd-hybrid\","
        "\"detected_count\":%" PRIu64 ",\"processed_frames\":%" PRIu64 ","
        "\"capture_active\":%s,\"capture_age_ms\":%" PRId64 ","
        "\"inference_active\":%s,\"inference_age_ms\":%" PRId64 ",\"conversation\":%s,"
        "\"aec_active\":false,\"clap_enabled\":false,\"smoke_alarm_enabled\":false,"
        "\"event_clients\":%d,\"audio_clients\":%d,\"sources\":%d}",
        detections,frames,capture_age>=0 && capture_age<1000 ? "true":"false",capture_age,
        !conversation && inference_age>=0 && inference_age<1000 ? "true":"false",inference_age,
        conversation ? "true":"false",
        events,audio,sources);
}

/* Accept only the compact, empty-args commands used by the v1 clients.
 * Match the entire line before granting either subscription. */
void Stock::command(Client &c)
{
    char cmd[32], data[768], line[896];
    unsigned long id=0;
    int end=0;
    if (sscanf(c.line,"{\"v\":1,\"id\":%9lu,\"cmd\":\"%31[a-z_]\",\"args\":{}}%n",
               &id,cmd,&end)!=2 || end<=0 || (size_t)end+1!=c.used || c.line[end]!='\n') {
        drop(c.fd);
        return;
    }
    bool ok=true;
    if (!strcmp(cmd,"status")) {
        status(data);
    } else if (!strcmp(cmd,"subscribe")) {
        snprintf(data,sizeof(data),"{\"subscribed\":true,\"tracking_socket\":\"%s\"}",tracking);
        c.mode=EVENTS;
    } else if (!strcmp(cmd,"subscribe_trace")) {
        strcpy(data,"{\"subscribed\":true}");
        c.mode=TRACE;
    } else if (!strcmp(cmd,"stream_audio")) {
        strcpy(data,"{\"streaming\":true,\"format\":\"pcm_s16_le\",\"sample_rate\":16000,"
                    "\"channels\":1,\"frame_header_bytes\":24,\"sample_indexed\":true}");
        c.mode=AUDIO;
    } else if (!strcmp(cmd,"listen") && capture) {
        Detection button = {};
        button.sample = next;
        button.angle = -1;
        button.confidence = 1;
        notify(button,"button");
        strcpy(data,"{\"listening\":true}");
    } else {
        ok=false;
        strcpy(data,"\"unsupported command or inactive microphone\"");
    }
    int n=snprintf(line,sizeof(line),"{\"v\":1,\"id\":%lu,\"ok\":%s,\"%s\":%s}\n",
                   id,ok?"true":"false",ok?"data":"error",data);
    if (n<=0 || (size_t)n>=sizeof(line) || send(c.fd,line,n,0)!=n || c.mode==REQUEST)
        drop(c.fd);
}

int Stock::service(const Listener *p)
{
    int64_t now=ring_now();
    if (p) {
        conversation=p->call != CALL_IDLE;
        capture=now;
        sources=p->count;
        next=p->sample+LISTENER_HOP;
    }
    bool accepting=true;
    for (Client &c : clients) {
        if (c.fd<0) {
            if (!accepting) continue;
            int peer=accept(fd,nullptr,nullptr);
            if (peer<0) { accepting=false; continue; }
            if (fcntl(peer,F_SETFL,O_NONBLOCK)) { close(peer); continue; }
            c=Client{};
            c.fd=peer;
            c.deadline=now+500;
        }
        if (c.mode==REQUEST && now>=c.deadline) { drop(c.fd); continue; }
        ssize_t n=recv(c.fd,c.line+c.used,sizeof(c.line)-1-c.used,0);
        if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) continue;
        if (n<=0 || c.mode!=REQUEST) { drop(c.fd); continue; }
        c.used+=(size_t)n;
        c.line[c.used]=0;
        if (memchr(c.line,'\n',c.used)) command(c);
    }
    if (!p) return 0;

    /* Same sample clock as the detector. The agent buffers the pre-decision
     * audio. Use the held ID once known, falling back to aligned center PCM
     * if it vanishes. Never jump to a different speaker in the same slot. */
    int slot=focus_slot(focus,p);
    const int16_t *pcm=slot ? p->pcm[slot-1] : p->center;
    struct Lvs1 {
        uint32_t magic;
        uint16_t version, flags;
        uint64_t first;
        uint32_t count, reserved;
        int16_t samples[LISTENER_HOP];
    } frame={0x3153564c,1,0,p->sample,LISTENER_HOP,0,{0}};
    static_assert(sizeof(Lvs1)==24+2*LISTENER_HOP,"LVS1 frame size");
    memcpy(frame.samples,pcm,sizeof(frame.samples));
    broadcast(AUDIO,&frame,sizeof(frame));
    return slot;
}

void Stock::disconnect()
{
    /* A new capture starts at sample zero. Disconnect the audio client
     * so no turn can bridge a privacy break. */
    capture=inference=0;
    capture_id=0;
    sources=0;
    conversation=false;
    focus=Focus{};
    for (Client &c : clients)
        if (c.fd>=0 && (c.mode==AUDIO || c.mode==TRACE)) drop(c.fd);
}
