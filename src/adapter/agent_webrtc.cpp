/* One call per process. fd 0 is the private, full-duplex agentd socket.
 * Keep libdatachannel callbacks independent of the capture and audio buses. */
#include "agent_live.h"
#include "tracking/ring.h"
extern "C" {
#include "live_audio_out.h"
}
#include <opus/opus.h>
#include <rtc/rtc.h>
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace live;
constexpr uint8_t PT = 111;
constexpr int CLOCK_RATE = 48000;
constexpr int OUTPUT_RATE = 24000;
constexpr int EVENT_MAX = 32768;
std::atomic<bool> gathered{false}, failed{false};

// The system FIFO can take over a second to start draining. Its writer
// must never hold the microphone, event channel or packet receive loop.
class Playback {
    static constexpr int BLOCK = OUTPUT_RATE/50, CAP = 16*BLOCK;
    int16_t samples[CAP]{};
    int head = 0, count = 0;
    int peak = 0;
    uint32_t skipped = 0, stalls = 0;
    int64_t first_write = 0;
    bool closing = false, writing = false;
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
    pthread_t thread{};
    le_live_audio_out *bus = nullptr;

    // Opening a FIFO alone doesn't wake the speaker. Keep at most 20 ms
    // of silence ahead of the first RTP packet, even on a cold start.
    void warm() {
        struct stat st{};
        if (stat(bus->path,&st) || !S_ISFIFO(st.st_mode)) return;
        int fd = open(bus->path,O_WRONLY|O_NONBLOCK|O_CLOEXEC);
        if (fd<0) return;
        static const int16_t silence[480*2]{};
        for (;;) {
            pthread_mutex_lock(&lock);
            bool done = closing || count;
            pthread_mutex_unlock(&lock);
            if (done) break;
            int queued = 0;
            if (ioctl(fd,FIONREAD,&queued)) break;
            if (queued<=(int)sizeof(silence) &&
                write(fd,silence,sizeof(silence))<0 && errno!=EAGAIN && errno!=EINTR) break;
#ifdef __APPLE__
            // Darwin reports zero queued bytes on a FIFO writer.
            break;
#endif
            poll(nullptr,0,10);
        }
        close(fd);
    }

    void write_loop() {
        warm();
        int16_t pcm[BLOCK];
        for (;;) {
            pthread_mutex_lock(&lock);
            writing = false;
            while (!closing && !count) pthread_cond_wait(&changed,&lock);
            int n = count<BLOCK ? count : BLOCK;
            for (int i=0;i<n;++i) pcm[i] = samples[(head+i)%CAP];
            head = (head+n)%CAP;
            count -= n;
            writing = n>0;
            pthread_mutex_unlock(&lock);
            if (!n) return;
            int rc = le_live_audio_out_write(bus,pcm,n,OUTPUT_RATE);
            pthread_mutex_lock(&lock);
            stalls = bus->stalls;
            if (!rc && !first_write) first_write = ring_now();
            pthread_mutex_unlock(&lock);
            if (rc) {
                failed = true;
                return;
            }
        }
    }
public:
    bool start(le_live_audio_out *sink) {
        bus = sink;
        return pthread_create(&thread,nullptr,[](void *p)->void * {
            static_cast<Playback *>(p)->write_loop();
            return nullptr;
        },this)==0;
    }
    void push(const int16_t *pcm,int n) {
        pthread_mutex_lock(&lock);
        // Prefer current speech to delayed audio after a speaker stall.
        if (count+n>CAP) {
            skipped += count+n-CAP;
            head = (head+count+n-CAP)%CAP;
            count = CAP-n;
        }
        for (int i=0;i<n;++i) samples[(head+count+i)%CAP] = pcm[i];
        count += n;
        if (count>peak) peak = count;
        pthread_cond_signal(&changed);
        pthread_mutex_unlock(&lock);
    }
    void snapshot(Media &media, int64_t origin) {
        pthread_mutex_lock(&lock);
        media.queued_ms = count/(OUTPUT_RATE/1000);
        media.peak_ms = peak/(OUTPUT_RATE/1000);
        media.skipped_ms = skipped/(OUTPUT_RATE/1000);
        media.stalls = stalls;
        if (first_write) media.first_play_ms = (int32_t)(first_write-origin);
        pthread_mutex_unlock(&lock);
    }
    bool drained() {
        pthread_mutex_lock(&lock);
        bool idle = !count && !writing;
        pthread_mutex_unlock(&lock);
        return idle;
    }
    void stop(bool drain) {
        pthread_mutex_lock(&lock);
        closing = true;
        if (!drain) count = 0;
        pthread_cond_signal(&changed);
        pthread_mutex_unlock(&lock);
        pthread_join(thread,nullptr);
    }
};

struct Call {
    int pc = -1, channel = -1, track = -1;
    uint32_t timestamp = 0;
    OpusEncoder *encoder = nullptr;
    OpusDecoder *decoder = nullptr;
    le_live_audio_out bus{};
    Playback output;
    Standby state{};
    int64_t playback_until = 0;
    int16_t mic[FRAME]{};
    size_t used = 0;
    bool received = false;
    char reported = 0;
    uint16_t last = 0;
    int reports = -1;
    Media media;
    int64_t origin = 0, next_report = 0, arrival = 0;
    uint32_t stamp = 0;
    uint64_t mic_energy = 0;
    double jitter = 0;

    bool connect_peer(const char *curl_path);
    void report(int64_t now, bool final = false);
    bool control();
    bool transmit();
    bool playback();
    bool stream();
    bool run(const char *path, const char *curl_path);
};

bool Call::connect_peer(const char *curl_path)
{
    rtcConfiguration config{};
    config.disableAutoNegotiation = true;
    config.maxMessageSize = EVENT_MAX;
    pc = rtcCreatePeerConnection(&config);
    if (pc<0) return false;
    rtcSetUserPointer(pc,this);
    if (rtcSetGatheringStateChangeCallback(pc,[](int,rtcGatheringState s,void *) {
            if (s==RTC_GATHERING_COMPLETE) gathered = true;
        })<0 ||
        rtcSetStateChangeCallback(pc,[](int,rtcState s,void *) {
            if (s==RTC_FAILED || s==RTC_CLOSED || s==RTC_DISCONNECTED) failed = true;
        })<0) return false;

    uint32_t random[3];
    int fd = open("/dev/urandom",O_RDONLY|O_CLOEXEC);
    if (fd<0) return false;
    ssize_t n = read(fd,random,sizeof(random));
    close(fd);
    if (n!=(ssize_t)sizeof(random)) return false;
    rtcTrackInit audio{};
    audio.direction = RTC_DIRECTION_SENDRECV;
    audio.codec = RTC_CODEC_OPUS;
    audio.payloadType = PT;
    audio.ssrc = random[0] | 1;
    audio.mid = "audio";
    audio.name = "agentd";
    audio.msid = "voice";
    audio.trackId = "mic";
    track = rtcAddTrackEx(pc,&audio);
    rtcPacketizerInit rtp{};
    rtp.ssrc = audio.ssrc;
    rtp.cname = audio.name;
    rtp.payloadType = PT;
    rtp.clockRate = CLOCK_RATE;
    rtp.sequenceNumber = (uint16_t)random[1];
    rtp.timestamp = timestamp = random[2];
    if (track<0 || rtcSetOpusPacketizer(track,&rtp)<0 ||
        rtcChainRtcpSrReporter(track)<0 || rtcChainRtcpReceivingSession(track)<0) return false;
    channel = rtcCreateDataChannel(pc,"oai-events");
    if (channel<0 || rtcSetLocalDescription(pc,"offer")<0) return false;
    int64_t deadline = ring_now()+1500;
    while (!gathered && !failed && ring_now()<deadline) poll(nullptr,0,5);
    static char offer[SDP_SIZE], answer[SDP_SIZE];
    return gathered && !failed && rtcGetLocalDescription(pc,offer,sizeof(offer))>0 &&
        exchange(curl_path,offer,answer) && rtcSetRemoteDescription(pc,answer,"answer")==0;
}

bool Call::control()
{
    static char event[EVENT_MAX+1];
    for (int i=0;i<16;i++) {
        int size = sizeof(event);
        int rc = rtcReceiveMessage(channel,event,&size);
        if (rc==RTC_ERR_NOT_AVAIL) return true;
        // Text sizes include the NUL and are negative. Also accept JSON
        // sent as a binary message, which carries no terminator.
        if (rc || size<-(int)sizeof(event) || size>EVENT_MAX) return false;
        int length = size<0 ? -size-1 : size;
        if (!length || memchr(event,0,(size_t)length)) return false;
        event[length] = 0;
        Delta delta;
        if (!state.event(event,ring_now(),&delta)) return false;
        if (reports>=0 && delta.role) {
            delta.dropped = media.dropped;
            if (!delta.text[0] || send(reports,&delta,sizeof(delta),MSG_DONTWAIT)!=(ssize_t)sizeof(delta))
                ++media.dropped;
        }
        // The lifecycle socket still carries only single-byte status.
        if (state.first_deadline && state.speaker && state.speaker!=reported &&
            send(0,&state.speaker,1,MSG_DONTWAIT)==1) reported = state.speaker;
    }
    return true;
}

void Call::report(int64_t now, bool final)
{
    if (reports<0 || (!final && now<next_report)) return;
    next_report = now+250;
    output.snapshot(media,origin);
    if (media.sent) media.mic_rms = (uint32_t)sqrt((double)mic_energy/(media.sent*FRAME));
    (void)send(reports,&media,sizeof(media),MSG_DONTWAIT);
}

bool Call::transmit()
{
    ssize_t n = recv(0,reinterpret_cast<char *>(mic)+used,sizeof(mic)-used,0);
    if (n<0 && errno==EINTR) return true;
    if (n<=0) return false;
    used += (size_t)n;
    if (used<sizeof(mic)) return true;
    used = 0;
    for (int sample : mic) {
        mic_energy += sample*sample;
        unsigned level = (unsigned)abs(sample);
        if (level>media.mic_peak) media.mic_peak = level;
    }
    unsigned char packet[1275];
    int bytes = opus_encode(encoder,mic,FRAME,packet,sizeof(packet));
    if (bytes<=0 || rtcSetTrackRtpTimestamp(track,timestamp)<0 ||
        rtcSendMessage(track,reinterpret_cast<char *>(packet),bytes)<0) return false;
    timestamp += CLOCK_RATE/50;
    ++media.sent;
    return true;
}

static unsigned word(const unsigned char *p) { return p[0]*256u+p[1]; }

bool Call::playback()
{
    unsigned char p[2048];
    int size = sizeof(p);
    int rc = rtcReceiveMessage(track,reinterpret_cast<char *>(p),&size);
    if (rc==RTC_ERR_NOT_AVAIL) return true;
    if (rc || size<12 || (p[0]>>6)!=2) return false;
    if ((p[1]&127)!=PT) return true;
    // Skip CSRCs, header extensions and optional RTP padding.
    int offset = 12+4*(p[0]&15);
    if (p[0]&16) {
        if (size<offset+4) return false;
        offset += 4+4*word(p+offset+2);
    }
    if (p[0]&32) size -= p[size-1];
    if (offset>=size) return false;
    uint16_t seq = (uint16_t)word(p+2);
    int64_t now = ring_now();
    uint32_t rtp = word(p+4)<<16 | word(p+6);
    if (received) {
        int distance = (int16_t)(seq-last);
        if (distance<=0) {
            ++media.late;
            return true;
        }
        media.lost += distance-1;
        double gap = (now-arrival)-(uint32_t)(rtp-stamp)/48.;
        if (fabs(gap)<2000) jitter += (fabs(gap)-jitter)/16;
        media.jitter_ms = (uint32_t)round(jitter);
    } else media.first_packet_ms = (int32_t)(now-origin);
    stamp = rtp;
    arrival = now;
    ++media.received;
    received = true;
    last = seq;
    int16_t pcm[OUTPUT_RATE*120/1000];
    int frames = opus_decode(decoder,p+offset,size-offset,pcm,OUTPUT_RATE*120/1000,0);
    if (frames<=0) return false;
    // Silent RTP can continue after standby. Consume it without extending
    // the drain. A resume event reopens playback on the next packet.
    if (state.expired(now,playback_until)) return true;
    if (playback_until<now) playback_until = now;
    playback_until += frames*1000/OUTPUT_RATE;
    output.push(pcm,frames);
    return true;
}

bool Call::run(const char *path, const char *curl_path)
{
    origin = ring_now();
    le_live_audio_out_init(&bus,path,48000);
    int error;
    encoder = opus_encoder_create(16000,1,OPUS_APPLICATION_VOIP,&error);
    decoder = opus_decoder_create(OUTPUT_RATE,1,&error);
    if (!encoder || !decoder || opus_encoder_ctl(encoder,OPUS_SET_BITRATE(24000)) ||
        !output.start(&bus)) return false;
    bool idle = connect_peer(curl_path) && stream();
    output.stop(idle);
    report(ring_now(),true);
    return idle && !failed && send(0,"I",1,0)==1;
}

bool Call::stream()
{
    bool ready = false;
    while (!failed && !rtcIsClosed(channel) && !rtcIsClosed(track)) {
        if (!control()) return false;
        report(ring_now());
        // Standby needs microphone audio to wake. Only application commands
        // would need to wait for session.started.
        if (!ready && rtcIsOpen(channel) && rtcIsOpen(track)) {
            if (send(0,"R",1,0)!=1) return false;
            ready = true;
            state.first_deadline = ring_now()+20000;
        }
        if (ready) {
            if (!playback()) return false;
            // Keep accepting speech and resume events while the writer has
            // queued audio or is blocked in a write to the speaker FIFO.
            if (state.expired(ring_now(),playback_until) && output.drained()) return true;
        }
        pollfd input{0,(short)(ready ? POLLIN : 0),0};
        int rc = poll(&input,1,5);
        if (rc<0 && errno==EINTR) continue;
        if (rc<0 || (input.revents&(POLLHUP|POLLERR|POLLNVAL))) return false;
        if ((input.revents&POLLIN) && !transmit()) return false;
    }
    return false;
}
} // namespace

#ifndef LE_AGENT_TEST_PEER
int main(int argc, char **argv)
{
    if (argc!=2 || !*argv[1]) return 2;
    signal(SIGPIPE,SIG_IGN);
    rtcInitLogger(RTC_LOG_NONE,nullptr);
    static Call call;
    const char *extra = getenv("LE_AGENT_REPORTS");
    if (extra && !strcmp(extra,"3") && !fcntl(live::REPORT_FD,F_SETFD,FD_CLOEXEC))
        call.reports = live::REPORT_FD;
    bool idle = call.run(nullptr,argv[1]);
    le_live_audio_out_cancel(&call.bus);
    if (call.pc>=0) rtcClosePeerConnection(call.pc);
    _exit(idle ? 0 : 1);
}
#endif
