/* Tracking capture stays responsive even when WebRTC setup or playback stalls. */
#define _POSIX_C_SOURCE 200809L
#include "agent_session.h"
#include "agent_live.h"
#include "tracking/ring.h"
extern "C" {
#include "voice_pipeline.h"
#include "json.h"
}
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
#ifndef LE_AGENT_CONVERSATIONS
#define LE_AGENT_CONVERSATIONS "/data/libreecho/agentd/conversations.jsonl"
#endif
constexpr int PREROLL = 10*LISTENER_HOP;
constexpr int GAP_MS = 1200, LIMIT_MS = 120000;

// One capture thread owns the call. Readers copy the latest snapshot and
// release the lock before encoding JSON or touching the client socket.
struct Conversation {
    long long trigger = 0, started_ms = 0;
    int source = 0, angle = -1, elapsed = 0, ready = -1;
    int queue = 0, peak = 0, sent = 0, write_error = 0;
    const char *state = "idle", *reason = "";
    struct Change { int ms; char speaker; } changes[16]{};
    unsigned total = 0;

    void speaker(int ms, char who) {
        changes[total++%16] = {ms,who};
    }
};
pthread_mutex_t snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
Conversation latest;

// One atomic write after capture closes. Keep the newest 20 summaries.
// An unavailable or unsafe history file must never disable voice calls.
static bool save_conversation()
{
    constexpr char path[] = LE_AGENT_CONVERSATIONS;
    static char data[20*2048];
    if (le_agent_conversation(data,2048)) return false;
    size_t used = strlen(data);
    data[used++] = '\n';
    int fd = open(path,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if (fd>=0) {
        struct stat st{};
        bool ok = !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid==geteuid() &&
            (st.st_mode&07777)==0600 && st.st_nlink==1 && st.st_size<=(off_t)sizeof(data);
        ssize_t n = ok ? read(fd,data+used,sizeof(data)-used) : -1;
        close(fd);
        if (n<0) return false;
        size_t limit = used+(size_t)n;
        for (int i=1;i<20 && used<limit;++i) {
            auto end = static_cast<char *>(memchr(data+used,'\n',limit-used));
            if (!end || end-(data+used)>=2048) break;
            used = (size_t)(end-data)+1;
        }
    } else if (errno!=ENOENT) return false;
    char temp[] = LE_AGENT_CONVERSATIONS ".XXXXXX";
    fd = mkstemp(temp);
    if (fd<0) return false;
    bool ok = !fchmod(fd,0600) && write(fd,data,used)==(ssize_t)used && !fsync(fd);
    if (!close(fd) && ok && !rename(temp,path)) return true;
    unlink(temp);
    return false;
}

/* One disposable transport per wake. Only the parent touches the capture
 * and wake sockets. Keep the beginning intact through signalling, then
 * send paced 20 ms frames, catching up gradually rather than bursting. */
class Uplink {
    static constexpr size_t CAP = live::START_MS*16;
    int16_t *queue = nullptr;
    size_t head = 0, count = 0;
    int fd = -1;
    pid_t pid = -1;
    int64_t next = 0, blocked_since = 0;
    size_t sent_bytes = 0;
public:
    Conversation info;

    void publish(int64_t elapsed) {
        info.elapsed = (int)elapsed;
        info.queue = (int)count/16;
        if (info.queue>info.peak) info.peak = info.queue;
        pthread_mutex_lock(&snapshot_lock);
        latest = info;
        pthread_mutex_unlock(&snapshot_lock);
    }

    bool start(bool indicator, const char *curl_path)
    {
        struct stat st{};
        if (lstat(LE_AGENT_KEY,&st)) {
            if (errno!=ENOENT) return false;
            info.state = "local";
            return true;
        }
        if (!indicator || !S_ISREG(st.st_mode) || !curl_path || !*curl_path) return false;
        int pair[2];
        if (socketpair(AF_UNIX,SOCK_STREAM,0,pair)) return false;
        fd = pair[0];
        queue = static_cast<int16_t *>(calloc(CAP,sizeof(int16_t)));
        long limit = sysconf(_SC_OPEN_MAX);
        char ca[1024]{};
        const char *bundle = getenv("LE_AGENT_CA_BUNDLE");
        if (bundle && snprintf(ca,sizeof(ca),"LE_AGENT_CA_BUNDLE=%s",bundle)>=(int)sizeof(ca)) {
            close(pair[1]);
            return false;
        }
        if (queue && limit>0 && !fcntl(fd,F_SETFL,O_NONBLOCK)) {
            pid = fork();
            if (!pid) {
                // The worker and its signalling subprocess share a private
                // process group so a cancelled wake stops both immediately.
                if (setpgid(0,0) || dup2(pair[1],STDIN_FILENO)<0) _exit(126);
                for (long i=3;i<limit;++i) close((int)i);
                char app[] = LE_AGENT_RTC;
                char *argv[] = {app,const_cast<char *>(curl_path),nullptr};
                char *env[] = {bundle ? ca : nullptr,nullptr};
                execve(app,argv,env);
                _exit(127);
            }
        }
        close(pair[1]);
        return pid>0;
    }

    void stop()
    {
        if (pid>0) {
            // Before setpgid the worker cannot have started curl yet.
            if (kill(-pid,SIGKILL)<0) kill(pid,SIGKILL);
            while (waitpid(pid,nullptr,0)<0 && errno==EINTR) {}
        }
        if (fd>=0) close(fd);
        if (queue) {
            volatile int16_t *wipe = queue;
            for (size_t i=0;i<CAP;++i) wipe[i] = 0;
            free(queue);
        }
        *this = Uplink{};
    }

    bool push(const int16_t *pcm)
    {
        if (!queue) return true;
        if (CAP-count<LISTENER_HOP) return false;
        for (int i=0;i<LISTENER_HOP;++i) queue[(head+count++)%CAP] = pcm[i];
        return true;
    }

    const char *tick(int64_t now, int64_t started)
    {
        if (fd<0) return nullptr;
        char status;
        ssize_t n = recv(fd,&status,1,0);
        if (n==0 || (n<0 && errno!=EINTR && errno!=EAGAIN && errno!=EWOULDBLOCK))
            return "transport-ended";
        if (n==1) {
            if (status=='I') return "standby";
            if (status=='R' && !next) {
                next = now;
                info.ready = (int)(now-started);
                info.state = "connected";
            } else if (next && (status=='U' || status=='A')) {
                info.speaker((int)(now-started),status);
            } else return "transport-error";
        }
        if (!next) return now-started>=live::START_MS ? "connect-timeout" : nullptr;
        if (now>=next && count>=live::FRAME) {
            constexpr size_t bytes = live::FRAME*sizeof(int16_t);
            static_assert(CAP%live::FRAME==0);
            const auto *frame = reinterpret_cast<const char *>(queue+head);
            ssize_t written = send(fd,frame+sent_bytes,bytes-sent_bytes,0);
            const int error = written<0 ? errno : 0;
            if (written>0) sent_bytes += (size_t)written;
            if (sent_bytes<bytes) {
                if (!blocked_since) blocked_since = now;
                if ((written<0 && error!=EAGAIN && error!=EWOULDBLOCK && error!=EINTR) ||
                    now-blocked_since>=500) {
                    info.write_error = error;
                    return "transport-stalled";
                }
                // Keep polling Action/mute and capture while the socket drains.
                next = now+5;
                return nullptr;
            }
            sent_bytes = 0;
            blocked_since = 0;
            info.sent += 20;
            memset(queue+head,0,bytes);
            head = (head+live::FRAME)%CAP;
            count -= live::FRAME;
            next = now+15;
        }
        return nullptr;
    }
    int timeout() const {
        if (!next || count<live::FRAME) return 100;
        int64_t delay = next-ring_now();
        return delay>0 ? (int)delay : 0;
    }
};

class Session {
public:
    Session(const char *socket, const char *indicator, const char *curl, le_voice_pipeline *owner)
        : tracking(socket), led(indicator), curl_path(curl), pipeline(owner) {}
    ~Session() { finish("wake-disconnected"); }
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    int stream() const { return fd; }
    int timeout() const { return uplink.timeout(); }
    int wake(const char *line);
    void poll_audio(short events);
    void finish(const char *reason);

private:
    Uplink uplink;
    const char *tracking;
    const char *led;
    const char *curl_path;
    le_voice_pipeline *pipeline;
    int fd = -1;
    bool active = false;
    bool call_ring = false;
    int64_t started = 0, last_frame = 0;
    long long first = 0;
    uint64_t samples = 0;
    size_t used = 0;
    int16_t pcm[LISTENER_HOP]{};

    int audio();
};

/* Small requests to local sockets only. Fail on backpressure, including
 * partial writes. A busy LED service must never stall the microphone. */
static int request(const char *path, const char *line)
{
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    size_t size = strlen(line);
    if (!path || !*path || strlen(path) >= sizeof(addr.sun_path)) return -1;
    memcpy(addr.sun_path,path,strlen(path)+1);
    int fd = socket(AF_UNIX,SOCK_STREAM,0);
    if (fd < 0) return -1;
    if (fcntl(fd,F_SETFL,O_NONBLOCK) || connect(fd,(struct sockaddr *)&addr,sizeof(addr)) ||
        send(fd,line,size,0) != (ssize_t)size) {
        close(fd);
        return -1;
    }
    return fd;
}

static void feedback(const char *path, int active)
{
    if (!path) return;
    int fd = request(path,active ?
        "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"flash\","
        "\"r\":0,\"g\":180,\"b\":255,\"brightness\":60,\"repeats\":2,"
        "\"profile\":\"listening\",\"owner\":\"agent-session\"}}\n" :
        "{\"v\":1,\"id\":1,\"cmd\":\"pattern\",\"args\":{\"name\":\"stop\","
        "\"owner\":\"agent-session\"}}\n");
    if (fd >= 0) close(fd);
}

void Session::finish(const char *reason)
{
    if (fd<0) return;
    uplink.info.state = "ended";
    uplink.info.reason = reason;
    uplink.publish(ring_now()-started);
    uplink.stop();
    close(fd);
    fd = -1;
    memset(pcm,0,sizeof(pcm));
    used = 0;
    if (active) {
        active = false;
        le_voice_session_audio(pipeline,0);
        if (!call_ring) feedback(led,0);
    }
    printf("idle reason=%s samples=%" PRIu64 "\n",reason,samples);
    if (!save_conversation() && errno!=ENOENT)
        fputs("agentd: could not save conversation diagnostics\n",stderr);
    samples = 0;
}

/* Only accept the versioned capture clock from the hybrid listener.
 * A bearing is enough even when the detector could not assign an ID. */
int Session::wake(const char *line)
{
    char model[32], event[32], cmd[160];
    long long version, capture, sample, emitted, angle, source;
    if (!json_valid_object(line,strlen(line)) ||
        json_get_int64_top_level(line,"v",&version)!=1 || version!=1 ||
        json_get_string_top_level(line,"event",event,sizeof(event))!=1 ||
        strcmp(event,"wake_detected") ||
        json_get_string(line,"model",model,sizeof(model))!=1 ||
        json_get_int64(line,"capture_id",&capture)!=1 || capture<=0 ||
        json_get_int64(line,"detection_sample",&sample)!=1 || sample<0 || sample%LISTENER_HOP ||
        json_get_int64(line,"emitted_sample",&emitted)!=1 || emitted<sample ||
        emitted%LISTENER_HOP || emitted-sample>3*16000 ||
        json_get_int64(line,"source_id",&source)!=1 || source<0 || source>INT32_MAX ||
        json_get_int64(line,"azimuth_deg",&angle)!=1) return -1;

    const bool button = !strcmp(model,"button");
    if (button) {
        if (source || angle!=-1 || sample!=emitted) return -1;
    } else if (strcmp(model,"alexa_v0.1") || angle<0 || angle>=360) {
        return -1;
    }
    /* Another Action press stops listening. Ignore duplicate acoustic wakes. */
    if (fd>=0) {
        if (button) finish("button");
        return 0;
    }
    first = button ? sample : (sample>PREROLL ? sample-PREROLL : 0);
    int enabled = 0;
    call_ring = json_get_bool(line,"call_ring",&enabled)==1 && enabled;
    char target[32] = "\"button\":true";
    if (!button) snprintf(target,sizeof(target),"\"azimuth\":%d",(int)angle);
    int n = snprintf(cmd,sizeof(cmd),"{\"v\":1,\"id\":1,\"cmd\":\"subscribe_turn\","
        "\"args\":{\"capture_id\":%lld,\"first\":%lld,%s%s}}\n",capture,first,target,
        call_ring ? ",\"call\":true" : "");
    if (n<=0 || (size_t)n>=sizeof(cmd)) return -1;
    fd = request(tracking,cmd);
    if (fd<0) return -1;
    started = last_frame = ring_now();
    uplink.info.trigger = sample;
    timespec wall{};
    clock_gettime(CLOCK_REALTIME,&wall);
    uplink.info.started_ms = wall.tv_sec*1000LL+wall.tv_nsec/1000000;
    uplink.info.angle = (int)angle;
    uplink.info.source = (int)source;
    uplink.info.state = "connecting";
    uplink.publish(0);
    printf("connecting first=%lld trigger=%lld source=%lld angle=%lld\n",first,sample,source,angle);
    return 0;
}

/* Every complete 16 ms mono frame, including silence, proves capture is live. */
int Session::audio()
{
    ssize_t n = recv(fd,reinterpret_cast<char *>(pcm)+used,sizeof(pcm)-used,0);
    if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) return 0;
    if (n<=0) return -1;
    used += (size_t)n;
    if (used < sizeof(pcm)) return 0;
    last_frame = ring_now();
    samples += LISTENER_HOP;
    if (!active) {
        active = true;
        le_voice_session_audio(pipeline,1);
        if (!call_ring) feedback(led,1);
        printf("active first=%lld\n",first);
        if (!uplink.start(call_ring,curl_path)) {
            finish("transport-unavailable");
            return 0;
        }
    }
    if (!uplink.push(pcm)) finish("startup-overflow");
    memset(pcm,0,sizeof(pcm));
    used = 0;
    return 0;
}

void Session::poll_audio(short events)
{
    if (fd<0) return;
    int64_t now = ring_now();
    // Mute closes the turn. Discard even readable bytes on hangup.
    if (events & (POLLHUP|POLLERR|POLLNVAL)) finish("capture-ended");
    else if (now-last_frame>=GAP_MS) finish("gap");
    else if (now-started>=LIMIT_MS) finish("timeout");
    else if ((events&POLLIN) && audio()) finish("capture-ended");
    if (fd>=0) {
        if (auto reason = uplink.tick(now,started)) finish(reason);
        else uplink.publish(now-started);
    }
}
} // namespace

int le_agent_conversation(char *out, size_t size)
{
    pthread_mutex_lock(&snapshot_lock);
    const Conversation c = latest;
    pthread_mutex_unlock(&snapshot_lock);
    int n = snprintf(out,size,
        "{\"state\":\"%s\",\"started_ms\":%lld,\"trigger_sample\":%lld,\"source_id\":%d,\"azimuth_deg\":%d,"
        "\"elapsed_ms\":%d,\"ready_ms\":%d,\"queue_ms\":%d,\"peak_ms\":%d,"
        "\"sent_ms\":%d,\"write_errno\":%d,\"reason\":\"%s\",\"changes\":%u,\"speakers\":[",
        c.state,c.started_ms,c.trigger,c.source,c.angle,c.elapsed,c.ready,c.queue,c.peak,
        c.sent,c.write_error,c.reason,c.total);
    if (n<0 || (size_t)n>=size) return -1;
    unsigned first = c.total>16 ? c.total-16 : 0;
    for (unsigned i=first;i<c.total;++i) {
        auto change = c.changes[i%16];
        int written = snprintf(out+n,size-n,"%s[%d,\"%c\"]",i==first?"":",",
                               change.ms,change.speaker);
        if (written<0 || (size_t)written>=size-n) return -1;
        n += written;
    }
    if (size-n<3) return -1;
    memcpy(out+n,"]}",3);
    return 0;
}

void le_agent_session(int events, const char *tracking, const char *led,
                      const char *curl_path, le_voice_pipeline *pipeline)
{
    char line[512];
    size_t used = 0;
    Session session(tracking,led,curl_path,pipeline);
    if (fcntl(events,F_SETFL,O_NONBLOCK)) return;
    puts("idle");
    while (le_voice_session_running(pipeline)) {
        pollfd fds[] = {{events,POLLIN,0},{session.stream(),POLLIN,0}};
        int rc = poll(fds,2,session.timeout());
        if (rc<0 && errno==EINTR) continue;
        if (rc<0 || (fds[0].revents & (POLLHUP|POLLERR|POLLNVAL))) return;
        session.poll_audio(fds[1].revents);
        if (!(fds[0].revents&POLLIN)) continue;
        ssize_t n = recv(events,line+used,sizeof(line)-used,0);
        if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) continue;
        if (n<=0 || memchr(line+used,0,n)) return;
        used += (size_t)n;
        while (auto end = static_cast<char *>(memchr(line,'\n',used))) {
            *end = 0;
            if (session.wake(line)) puts("wake rejected");
            size_t consumed = (size_t)(end-line)+1;
            used -= consumed;
            memmove(line,line+consumed,used);
        }
        if (used==sizeof(line)) return;
    }
    session.finish("stop");
}
