/* Tracking capture stays responsive even when WebRTC setup or playback stalls. */
#define _POSIX_C_SOURCE 200809L
#include "agent_session.h"
#include "agent_live.h"
#include "agent_archive.h"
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
constexpr int PREROLL = 10*LISTENER_HOP;
constexpr int GAP_MS = 1200, LIMIT_MS = 120000;

// One capture thread owns the call. Readers copy the latest snapshot and
// release the lock before encoding JSON or touching the client socket.
struct Conversation {
    long long trigger = 0, started_ms = 0;
    long long capture = 0, emitted = 0;
    int source = 0, angle = -1, elapsed = 0, ready = -1;
    int queue = 0, peak = 0, sent = 0, write_error = 0;
    const char *state = "idle", *reason = "";
    struct Change { int ms; char speaker; } changes[16]{};
    unsigned total = 0;
    unsigned fragments = 0, dropped = 0, events = 0, event_drops = 0;
    bool measured = false;
    live::Media media;

    void speaker(int ms, char who) {
        changes[total++%16] = {ms,who};
    }
};
pthread_mutex_t snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
Conversation latest;
char owner_env[5][512]{};

// Keep the last four calls in RAM. Store immutable, already escaped rows
// and byte offsets so even a long conversation takes one bounded copy per
// page. The private JSONL history contains counters only.
struct Page {
    static constexpr unsigned LIMIT = 1536;
    uint16_t offsets[LIMIT+1];
    unsigned count;
    char rows[60*1024];
    static_assert(sizeof(rows)<UINT16_MAX);

    bool append(const char *row, size_t bytes) {
        size_t at = offsets[count];
        if (count>=LIMIT || bytes>sizeof(rows)-at) return false;
        memcpy(rows+at,row,bytes);
        offsets[++count] = (uint16_t)(at+bytes);
        return true;
    }
};
struct Transcript {
    long long started, capture, trigger;
    Page deltas, events;
    unsigned dropped;
};
Transcript transcripts[4]{};
unsigned current = 0;

static void start_transcript(const Conversation &c)
{
    pthread_mutex_lock(&snapshot_lock);
    current = (current+1)%4;
    Transcript &t = transcripts[current];
    memset(&t,0,sizeof(t));
    t.started = c.started_ms;
    t.capture = c.capture;
    t.trigger = c.trigger;
    pthread_mutex_unlock(&snapshot_lock);
}

static void mark(int elapsed, const char *name, int value = -1)
{
    char row[96];
    int n = snprintf(row,sizeof(row),"[%d,\"%s\",%d],",elapsed,name,value);
    pthread_mutex_lock(&snapshot_lock);
    auto &t = transcripts[current];
    if (n<=0 || (size_t)n>=sizeof(row) || !t.events.append(row,(size_t)n)) ++t.dropped;
    pthread_mutex_unlock(&snapshot_lock);
}

static const char *event_name(live::Signal code)
{
    using live::Signal;
    switch (code) {
    case Signal::Started: return "session.started";
    case Signal::Resumed: return "session.resumed";
    case Signal::Paused: return "session.paused";
    case Signal::Closed: return "session.closed";
    case Signal::Error: return "error";
    case Signal::Intent: return "action.proposed";
    case Signal::BadArguments: return "action.needs_clarification";
    case Signal::Waiting: return "action.waiting";
    case Signal::Recorded: return "action.recorded";
    case Signal::Dispatched: return "action.dispatched";
    case Signal::Reconciled: return "action.reconciled";
    case Signal::Uncertain: return "action.uncertain";
    case Signal::Replay: return "action.duplicate";
    case Signal::StartTimer: return "timer.start";
    case Signal::CancelTimer: return "timer.cancel";
    case Signal::StartAlarm: return "alarm.set";
    case Signal::CancelAlarm: return "alarm.cancel";
    case Signal::PauseRadio: return "radio.pause";
    case Signal::ResumeRadio: return "radio.resume";
    case Signal::StopRadio: return "radio.stop";
    case Signal::LightOn: return "home.light_on";
    case Signal::LightOff: return "home.light_off";
    case Signal::Deciding: return "decision.started";
    case Signal::ConfirmLookup: return "decision.check_lookup";
    case Signal::Decided: return "decision.completed";
    case Signal::Undecided: return "decision.unresolved";
    case Signal::Denied: return "tool.denied";
    case Signal::ReadTimers: return "timer.read";
    case Signal::ReadAlarms: return "alarm.read";
    case Signal::ReadVolume: return "volume.read";
    case Signal::ReadRadio: return "radio.read";
    case Signal::Verified: return "tool.verified";
    case Signal::Unavailable: return "tool.unavailable";
    case Signal::Acknowledged: return "delegation.acknowledged";
    case Signal::Delegation: return "delegation.created";
    case Signal::Superseded: return "delegation.superseded";
    case Signal::Duplicate: return "delegation.duplicate";
    case Signal::Rejected: return "delegation.rejected";
    case Signal::Submitted: return "delegation.submitted";
    case Signal::SubmitFailed: return "delegation.send_failed";
    case Signal::ModelStarted: return "model.started";
    case Signal::ModelFinished: return "model.completed";
    case Signal::ModelFailed: return "model.failed";
    default: return nullptr;
    }
}

static bool append_delta(const live::Delta &delta, int elapsed)
{
    if ((delta.role!='U' && delta.role!='A') || !delta.text[0] ||
        !memchr(delta.text,0,sizeof(delta.text))) return false;
    // The decoder accepts only LF, CR and tab among the JSON control
    // characters. Reject any other control even from a malformed worker.
    for (auto p = delta.text; *p; ++p)
        if ((unsigned char)*p<32 && *p!='\t' && *p!='\r' && *p!='\n') return false;
    char escaped[sizeof(delta.text)*2+1], row[sizeof(escaped)+96];
    json_escape(escaped,sizeof(escaped),delta.text);
    int bytes = snprintf(row,sizeof(row),"[\"%c\",%d,%d,%d,\"%s\"],",
        (char)delta.role,delta.start_ms,delta.end_ms,elapsed,escaped);
    if (bytes<=0 || (size_t)bytes>=sizeof(row)) return false;
    pthread_mutex_lock(&snapshot_lock);
    bool ok = transcripts[current].deltas.append(row,(size_t)bytes);
    pthread_mutex_unlock(&snapshot_lock);
    return ok;
}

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
 * and wake sockets. Keep the beginning intact through signalling. Drain
 * queued whole frames immediately, then follow the capture clock. */
class Uplink {
    static constexpr size_t CAP = live::START_MS*16;
    int16_t *queue = nullptr;
    size_t head = 0, count = 0;
    int fd = -1;
    int reports = -1;
    unsigned refused = 0, missed = 0;
    pid_t pid = -1;
    int64_t next = 0, blocked_since = 0;
    size_t sent_bytes = 0;
    size_t writable_frames() const {
        if (!next) return 0;
        size_t frames = (count<CAP-head ? count : CAP-head)/live::FRAME;
        if (info.ready<0) {
            // The worker stops reading at its preparation limit. Leave
            // further speech here until R instead of filling the socket
            // and treating a valid handshake as a stalled transport.
            size_t left = live::PREPARE_LIMIT-(size_t)info.sent/20;
            if (frames>left) frames = left;
        }
        return frames;
    }
public:
    Conversation info;
    int socket_fd() const { return fd; }

    void collect(int elapsed) {
        if (reports<0) return;
        for (int i=0;i<32;++i) {
            unsigned char packet[sizeof(live::Delta)+1];
            ssize_t n = recv(reports,packet,sizeof(packet),MSG_DONTWAIT);
            if (n<=0) break;
            // Older workers sent the same fixed prefix.
            if (n==(ssize_t)sizeof(live::Media) ||
                n==(ssize_t)offsetof(live::Media,events_dropped) ||
                n==(ssize_t)offsetof(live::Media,padded_ms) ||
                n==(ssize_t)offsetof(live::Media,prepared_ms)) {
                live::Media m;
                memcpy(&m,packet,(size_t)n);
                if (m.tag!='M') continue;
                info.media = m;
                info.measured = true;
                info.dropped = m.dropped+refused;
                missed = m.events_dropped;
            } else if (n==(ssize_t)sizeof(live::Notice)) {
                live::Notice e;
                memcpy(&e,packet,sizeof(e));
                if (e.tag!='E') continue;
                missed = e.dropped;
                if (auto name = event_name(e.type)) mark(elapsed,name,e.value);
            } else if (n==(ssize_t)sizeof(live::Delta)) {
                live::Delta delta;
                memcpy(&delta,packet,sizeof(delta));
                if (append_delta(delta,elapsed)) ++info.fragments;
                else ++refused;
                info.dropped = delta.dropped+refused;
            }
        }
    }

    void publish(int64_t elapsed) {
        info.elapsed = (int)elapsed;
        info.queue = (int)count/16;
        if (info.queue>info.peak) info.peak = info.queue;
        pthread_mutex_lock(&snapshot_lock);
        info.events = transcripts[current].events.count;
        info.event_drops = transcripts[current].dropped+missed;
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
        char ca[1024]{}, call[104];
        snprintf(call,sizeof(call),"LE_AGENT_CALL=%lld-%lld-%lld",info.started_ms,info.capture,info.trigger);
        const char *bundle = getenv("LE_AGENT_CA_BUNDLE");
        if (bundle && snprintf(ca,sizeof(ca),"LE_AGENT_CA_BUNDLE=%s",bundle)>=(int)sizeof(ca)) {
            close(pair[1]);
            return false;
        }
        if (queue && limit>0 && !fcntl(fd,F_SETFL,O_NONBLOCK)) {
            int report[2];
            bool diagnostic = socketpair(AF_UNIX,SOCK_DGRAM,0,report)==0;
            if (diagnostic) {
                reports = report[0];
                // Events can arrive together between two capture bursts.
                // On Darwin the default queue holds only a few reports.
                int capacity = 64*1024;
                (void)setsockopt(reports,SOL_SOCKET,SO_RCVBUF,&capacity,sizeof(capacity));
                (void)setsockopt(report[1],SOL_SOCKET,SO_SNDBUF,&capacity,sizeof(capacity));
            }
            pid = fork();
            if (!pid) {
                // The worker and its signalling subprocess share a private
                // process group so a cancelled wake stops both immediately.
                if (setpgid(0,0) || dup2(pair[1],STDIN_FILENO)<0) _exit(126);
                if (diagnostic && dup2(report[1],live::REPORT_FD)<0) _exit(126);
                for (long i=diagnostic ? live::REPORT_FD+1 : 3;i<limit;++i) close((int)i);
                char app[] = LE_AGENT_RTC;
                char *argv[] = {app,const_cast<char *>(curl_path),nullptr};
                char extra[] = "LE_AGENT_REPORTS=3";
                char prepare[] = "LE_AGENT_PREPARE=1";
                char *env[10]{};
                int count = 0;
                env[count++] = call;
                for (auto &entry : owner_env) if (*entry) env[count++] = entry;
                if (diagnostic) {
                    env[count++] = extra;
                    env[count++] = prepare;
                }
                if (bundle) env[count] = ca;
                execve(app,argv,env);
                _exit(127);
            }
            if (diagnostic) close(report[1]);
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
        if (reports>=0) close(reports);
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
        size_t prepared = info.ready<0 ? (size_t)info.sent*16 : 0;
        if (prepared+count+LISTENER_HOP>CAP) return false;
        for (int i=0;i<LISTENER_HOP;++i) queue[(head+count++)%CAP] = pcm[i];
        return true;
    }

    const char *tick(int64_t now, int64_t started, short worker_events)
    {
        if (fd<0) return nullptr;
        if (info.ready<0 && now-started>=live::START_MS) return "connect-timeout";
        collect((int)(now-started));
        // Use one poll snapshot for all three sockets. Reading a new R
        // during a capture-only pass could overtake a pending Action stop.
        if (worker_events) {
            char status;
            ssize_t n = recv(fd,&status,1,0);
            if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) return nullptr;
            if (n!=1) return "transport-ended";
            if (status=='I') return "standby";
            if (status=='P' && reports>=0 && !next) {
                // The answer arrived. Encode locally in parallel with ICE
                // and DTLS, keeping the original setup deadline in force.
                next = now;
                mark((int)(now-started),"webrtc.preparing");
            } else if (status=='R' && info.ready<0) {
                // A preparing worker requires a second, explicit go-ahead.
                // Older workers just send R and wait for their first PCM.
                if (next) {
                    live::Grant grant{'G',(uint32_t)(info.sent/20+count/live::FRAME)};
                    if (send(reports,&grant,sizeof(grant),MSG_DONTWAIT)!=(ssize_t)sizeof(grant))
                        return "transport-error";
                }
                next = now;
                info.ready = (int)(now-started);
                info.state = "connected";
                mark(info.ready,"webrtc.connected");
            } else if (info.ready>=0 && (status=='U' || status=='A')) {
                info.speaker((int)(now-started),status);
                mark((int)(now-started),status=='U' ? "speaker.user" : "speaker.dot");
            } else return "transport-error";
        }
        size_t frames = writable_frames();
        if (frames && (now>=next || (!blocked_since && count>=2*live::FRAME))) {
            constexpr size_t bytes = live::FRAME*sizeof(int16_t);
            static_assert(CAP%live::FRAME==0);
            // A single nonblocking write normally hands off the entire
            // pre-roll and setup queue. Never cross the ring boundary or
            // end a batch with part of a frame. A short write resumes at
            // the exact byte on the next event loop pass.
            // Finish a split frame before appending any newer one.
            if (sent_bytes) frames = 1;
            const auto *frame = reinterpret_cast<const char *>(queue+head);
            ssize_t written = send(fd,frame+sent_bytes,frames*bytes-sent_bytes,0);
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
            const size_t complete = sent_bytes/bytes;
            sent_bytes %= bytes;
            blocked_since = 0;
            info.sent += (int)complete*20;
            memset(queue+head,0,complete*bytes);
            head = (head+complete*live::FRAME)%CAP;
            count -= complete*live::FRAME;
            // Rebase wall time after a batch, never the RTP timestamp.
            // The partial tail is the start of the next live frame.
            if (count>=live::FRAME) next = now;
            else if (complete>1 || now-next>20) next = now+20-(int)(count/16);
            else next += 20;
        }
        return nullptr;
    }
    int timeout() const {
        if (!writable_frames()) return 100;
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
    int worker() const { return uplink.socket_fd(); }
    int timeout() const { return uplink.timeout(); }
    int wake(const char *line);
    void poll_audio(short events, short worker_events);
    void finish(const char *reason);

private:
    Uplink uplink;
    archive::Recording recording;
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
    // An Action stop can share a poll cycle with a privacy disconnect.
    // Check the capture socket before committing either outcome. Never
    // drain its pending bytes just to find the end of the stream.
    pollfd check{fd,POLLIN,0};
    if (poll(&check,1,0)<0 || check.revents&(POLLHUP|POLLERR|POLLNVAL))
        reason = "capture-ended";
    int elapsed = (int)(ring_now()-started);
    uplink.collect(elapsed);
    mark(elapsed,"call.ended");
    uplink.info.state = "ended";
    uplink.info.reason = reason;
    uplink.publish(elapsed);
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
    // Save only a marked call. Mute or a broken capture discards the
    // entire recording. Neither case drains pending microphone bytes.
    const auto &t = transcripts[current];
    if (call_ring && latest.started_ms>0) {
        bool interrupted = !le_voice_session_running(pipeline) || !strcmp(reason,"gap") ||
            !strcmp(reason,"capture-ended") || !strcmp(reason,"wake-disconnected");
        const char *omit = interrupted ? "interrupted" : latest.ready<0 ? "unconnected" : nullptr;
        char summary[2048];
        unsigned d = t.deltas.offsets[t.deltas.count], e = t.events.offsets[t.events.count];
        if (le_agent_conversation(summary,sizeof(summary)) ||
            !archive::save({t.started,t.capture,t.trigger,summary,t.deltas.rows,t.events.rows,
                            d ? d-1 : 0,e ? e-1 : 0,latest.event_drops,omit},recording))
            fputs("agentd: could not save call archive\n",stderr);
    }
    recording.stop();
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
    uplink.info.capture = capture;
    uplink.info.emitted = emitted;
    timespec wall{};
    clock_gettime(CLOCK_REALTIME,&wall);
    uplink.info.started_ms = wall.tv_sec*1000LL+wall.tv_nsec/1000000;
    uplink.info.angle = (int)angle;
    uplink.info.source = (int)source;
    uplink.info.state = "connecting";
    start_transcript(uplink.info);
    mark(0,"call.started",uplink.info.angle);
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
        mark((int)(last_frame-started),"mic.started");
        if (!uplink.start(call_ring,curl_path)) {
            finish("transport-unavailable");
            return 0;
        }
        if (call_ring && uplink.socket_fd()>=0) {
            char cmd[160];
            snprintf(cmd,sizeof(cmd),"{\"v\":1,\"id\":1,\"cmd\":\"subscribe_render\","
                "\"args\":{\"capture_id\":%lld,\"first\":%lld}}\n",uplink.info.capture,first);
            recording.start(request(tracking,cmd),uplink.info.capture,uplink.info.emitted);
        }
    }
    recording.mic(first+samples-LISTENER_HOP,pcm);
    recording.receive(mark);
    if (!uplink.push(pcm)) finish("startup-overflow");
    memset(pcm,0,sizeof(pcm));
    used = 0;
    return 0;
}

void Session::poll_audio(short events, short worker_events)
{
    if (fd<0) return;
    int64_t now = ring_now();
    // Mute closes the turn. Discard even readable bytes on hangup.
    if (events & (POLLHUP|POLLERR|POLLNVAL)) finish("capture-ended");
    else if (now-last_frame>=GAP_MS) finish("gap");
    else if (now-started>=LIMIT_MS) finish("timeout");
    else if ((events&POLLIN) && audio()) finish("capture-ended");
    if (fd>=0) {
        if (auto reason = uplink.tick(now,started,worker_events)) finish(reason);
        else uplink.publish(now-started);
    }
}
} // namespace

int le_agent_conversation(char *out, size_t size)
{
    pthread_mutex_lock(&snapshot_lock);
    const Conversation c = latest;
    pthread_mutex_unlock(&snapshot_lock);
    const auto &m = c.media;
    char media[1024] = "null";
    if (c.measured) {
        int used = snprintf(media,sizeof(media),
            "{\"sent\":%u,\"received\":%u,\"lost\":%u,\"late\":%u,\"reordered\":%u,"
            "\"concealed_ms\":%u,\"jitter_ms\":%u,\"queued_ms\":%u,\"peak_ms\":%u,"
            "\"skipped_ms\":%u,\"stalls\":%u,\"primed_ms\":%u,\"fifo_ms\":%u,"
            "\"fifo_empty\":%u,\"low_ms\":%u,\"longest_gap_ms\":%u,"
            "\"offer_ms\":%d,\"exchange_ms\":%d,\"track_ms\":%d,\"events_ms\":%d,"
            "\"batch_ms\":%u,\"batch_send_ms\":%u,\"prepared_ms\":%u,\"ice_ms\":%d,"
            "\"padded_ms\":%u,\"trimmed_ms\":%u,"
            "\"mic_peak\":%u,\"mic_rms\":%u,"
            "\"limited\":%u,\"first_packet_ms\":%d,\"first_play_ms\":%d}",
            m.sent,m.received,m.lost,m.late,m.reordered,m.concealed_ms,m.jitter_ms,
            m.queued_ms,m.peak_ms,m.skipped_ms,m.stalls,m.primed_ms,m.fifo_ms,
            m.fifo_empty,m.low_ms,m.longest_gap_ms,m.offer_ms,m.exchange_ms,m.track_ms,m.events_ms,
            m.batch_ms,m.batch_send_ms,m.prepared_ms,m.ice_ms,
            m.padded_ms,m.trimmed_ms,m.mic_peak,m.mic_rms,
            m.limited,m.first_packet_ms,m.first_play_ms);
        if (used<=0 || (size_t)used>=sizeof(media)) return -1;
    }
    int n = snprintf(out,size,
        "{\"state\":\"%s\",\"started_ms\":%lld,\"trigger_sample\":%lld,\"source_id\":%d,\"azimuth_deg\":%d,"
        "\"capture_id\":\"%lld\",\"emitted_sample\":%lld,\"fragments\":%u,\"dropped\":%u,\"media\":%s,"
        "\"events\":%u,\"events_dropped\":%u,"
        "\"elapsed_ms\":%d,\"ready_ms\":%d,\"queue_ms\":%d,\"peak_ms\":%d,"
        "\"sent_ms\":%d,\"write_errno\":%d,\"reason\":\"%s\",\"changes\":%u,\"speakers\":[",
        c.state,c.started_ms,c.trigger,c.source,c.angle,c.capture,c.emitted,c.fragments,c.dropped,media,
        c.events,c.event_drops,c.elapsed,c.ready,c.queue,c.peak,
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

int le_agent_transcript(const char *args, char *out, size_t size)
{
    long long started, capture, trigger, cursor;
    int events = 0;
    if (!args || json_get_int64_top_level(args,"started_ms",&started)!=1 || started<=0 ||
        json_get_int64_top_level(args,"capture_id",&capture)!=1 || capture<=0 ||
        json_get_int64_top_level(args,"trigger_sample",&trigger)!=1 || trigger<0 ||
        json_get_int64_top_level(args,"cursor",&cursor)!=1 || cursor<0 ||
        cursor>Page::LIMIT || json_get_top_level_bool(args,strlen(args),"events",&events)<0) return -1;
    char rows[3584]{};
    unsigned next = (unsigned)cursor, total = 0;
    bool found = false;
    pthread_mutex_lock(&snapshot_lock);
    for (const auto &item : transcripts) {
        const Page &t = events ? item.events : item.deltas;
        if (item.started!=started || item.capture!=capture || item.trigger!=trigger || next>t.count) continue;
        size_t base = t.offsets[next];
        total = t.count;
        while (next<total && next-cursor<48 && t.offsets[next+1]-base<=sizeof(rows)) ++next;
        size_t n = t.offsets[next]-base;
        if (n) memcpy(rows,t.rows+base,n-1); // omit the last comma
        found = true;
        break;
    }
    pthread_mutex_unlock(&snapshot_lock);
    if (!found) return -1;
    int n = snprintf(out,size,
        "{\"started_ms\":%lld,\"capture_id\":\"%lld\",\"trigger_sample\":%lld,"
        "\"cursor\":%lld,\"next\":%u,\"count\":%u,\"%s\":[%s]}",
        started,capture,trigger,cursor,next,total,events ? "events" : "deltas",rows);
    return n>0 && (size_t)n<size ? 0 : -1;
}

void le_agent_owners(const char *timer, const char *audio, const char *radio,
                     const char *zone, const char *zone_config)
{
    snprintf(owner_env[0],sizeof(owner_env[0]),"LE_AGENT_TIMER=%s",timer);
    snprintf(owner_env[1],sizeof(owner_env[1]),"LE_AGENT_AUDIO=%s",audio);
    snprintf(owner_env[2],sizeof(owner_env[2]),"LE_AGENT_RADIO=%s",radio);
    int n = snprintf(owner_env[3],sizeof(owner_env[3]),"LE_TIMEZONE_CONFIG=%s",zone_config);
    if (n<0 || n>=(int)sizeof(owner_env[3])) {
        // Fail closed on unrepresentable paths. A truncated path must
        // never select a different file or fall back to an unrelated zone.
        strcpy(owner_env[3],"LE_TIMEZONE_CONFIG=/dev/null");
        return;
    }
    if (zone) snprintf(owner_env[4],sizeof(owner_env[4]),"TZ=%s",zone);
}

void le_agent_session(int events, const char *tracking, const char *led,
                      const char *curl_path, le_voice_pipeline *pipeline)
{
    char line[512];
    size_t used = 0;
    archive::recover();
    Session session(tracking,led,curl_path,pipeline);
    if (fcntl(events,F_SETFL,O_NONBLOCK)) return;
    puts("idle");
    while (le_voice_session_running(pipeline)) {
        // Wake immediately on the media-ready byte, even between ALSA bursts.
        pollfd fds[] = {{events,POLLIN,0},{session.stream(),POLLIN,0},
                        {session.worker(),POLLIN,0}};
        int rc = poll(fds,3,session.timeout());
        if (!le_voice_session_running(pipeline)) break;
        if (rc<0 && errno==EINTR) continue;
        if (rc<0 || (fds[0].revents & (POLLHUP|POLLERR|POLLNVAL))) return;
        // A queued Action stop wins over a ready worker. Re-poll after
        // processing wake events, since they can replace the capture fd.
        if (!(fds[0].revents&POLLIN)) {
            session.poll_audio(fds[1].revents,fds[2].revents);
            continue;
        }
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
