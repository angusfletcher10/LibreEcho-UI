/* Phase 1 conversation loop. Local PCM terminates here until the
 * conversation transport exists. No playback, recording or tools. */
#define _POSIX_C_SOURCE 200809L
#include "agent_session.h"
#include "tracking/ring.h"
extern "C" {
#include "voice_pipeline.h"
#include "json.h"
}
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
constexpr int PREROLL = 10*LISTENER_HOP;
constexpr int GAP_MS = 1200, IDLE_MS = 20000, LIMIT_MS = 120000;

class Session {
public:
    Session(const char *socket, const char *indicator, le_voice_pipeline *owner)
        : tracking(socket), led(indicator), pipeline(owner) {}
    ~Session() { finish("wake-disconnected"); }
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    int stream() const { return fd; }
    int wake(const char *line);
    void poll_audio(short events);
    void finish(const char *reason);

private:
    const char *tracking;
    const char *led;
    le_voice_pipeline *pipeline;
    int fd = -1;
    bool active = false;
    int64_t started = 0, last_audio = 0, activity = 0;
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
    close(fd);
    fd = -1;
    memset(pcm,0,sizeof(pcm));
    used = 0;
    if (active) {
        active = false;
        le_voice_session_audio(pipeline,0);
        feedback(led,0);
    }
    printf("idle reason=%s samples=%" PRIu64 "\n",reason,samples);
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
    char target[32] = "\"button\":true";
    if (!button) snprintf(target,sizeof(target),"\"azimuth\":%d",(int)angle);
    int n = snprintf(cmd,sizeof(cmd),"{\"v\":1,\"id\":1,\"cmd\":\"subscribe_turn\","
        "\"args\":{\"capture_id\":%lld,\"first\":%lld,%s}}\n",capture,first,target);
    if (n<=0 || (size_t)n>=sizeof(cmd)) return -1;
    fd = request(tracking,cmd);
    if (fd<0) return -1;
    started = last_audio = activity = ring_now();
    printf("connecting first=%lld trigger=%lld source=%lld angle=%lld\n",first,sample,source,angle);
    return 0;
}

/* Phase 1 sink. Consume whole 16 ms mono frames only. Energy is a local
 * inactivity heuristic, not voice identification or turn detection. */
int Session::audio()
{
    ssize_t n = recv(fd,reinterpret_cast<char *>(pcm)+used,sizeof(pcm)-used,0);
    if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) return 0;
    if (n<=0) return -1;
    used += (size_t)n;
    if (used < sizeof(pcm)) return 0;
    last_audio = ring_now();
    uint64_t power = 0;
    for (int i=0; i<LISTENER_HOP; i++) power += pcm[i]*pcm[i];
    if (power > 128*128*LISTENER_HOP) activity = last_audio;
    samples += LISTENER_HOP;
    memset(pcm,0,sizeof(pcm));
    used = 0;
    if (!active) {
        active = true;
        le_voice_session_audio(pipeline,1);
        feedback(led,1);
        printf("active first=%lld\n",first);
    }
    return 0;
}

void Session::poll_audio(short events)
{
    if (fd<0) return;
    int64_t now = ring_now();
    // Mute closes the turn. Discard even readable bytes on hangup.
    if (events & (POLLHUP|POLLERR|POLLNVAL)) finish("capture-ended");
    else if (now-last_audio>=GAP_MS) finish("gap");
    else if (now-activity>=IDLE_MS || now-started>=LIMIT_MS) finish("timeout");
    else if ((events&POLLIN) && audio()) finish("capture-ended");
}
} // namespace

void le_agent_session(int events, const char *tracking, const char *led,
                      le_voice_pipeline *pipeline)
{
    char line[512];
    size_t used = 0;
    Session session(tracking,led,pipeline);
    if (fcntl(events,F_SETFL,O_NONBLOCK)) return;
    puts("idle");
    while (le_voice_session_running(pipeline)) {
        pollfd fds[] = {{events,POLLIN,0},{session.stream(),POLLIN,0}};
        int rc = poll(fds,2,100);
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
