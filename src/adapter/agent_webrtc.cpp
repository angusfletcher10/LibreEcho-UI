/* One call per process. fd 0 is the private, full-duplex agentd socket.
 * Keep libdatachannel callbacks independent of the capture and audio buses. */
#include "agent_live.h"
#include "agent_reply.h"
#include "agent_delegate.h"
#include "tracking/ring.h"
extern "C" {
#include "live_audio_out.h"
#ifndef LE_AGENT_TEST_PEER
#include "timezone.h"
#endif
}
#include <opus/opus.h>
#include <rtc/rtc.h>
#include <algorithm>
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
#include <time.h>
#include <unistd.h>

namespace {
using namespace live;
constexpr uint8_t PT = 111;
constexpr int CLOCK_RATE = 48000;
constexpr int OUTPUT_RATE = CLOCK_RATE;
constexpr int EVENT_MAX = 32768;
std::atomic<bool> gathered{false}, failed{false};

constexpr int PERIOD_BYTES = 2048*4;
constexpr int WARM_BYTES = 140*(OUTPUT_RATE/1000)*4;

// Only the playback writer changes this state. The renderer can already
// have a complete period in flight when the FIFO gets low. Let an
// arriving packet interrupt one short wait before inserting any silence.
struct SpeakerGap {
    static constexpr int RAMP = OUTPUT_RATE/500;
    static constexpr int GRACE_MS = 8;
    int last = 0;
    int64_t low_since = -1;
    bool padding = false;

    bool due(int depth, int64_t now) {
        if (depth>=PERIOD_BYTES) {
            low_since = -1;
            return false;
        }
        if (low_since<0) low_since = now;
        return !depth || padding || now-low_since>=GRACE_MS;
    }

    bool render(int16_t *pcm, int n, bool pad, int depth, unsigned extra) {
        low_since = -1;
        // Other writers (including button cues) can add time to the same
        // FIFO. Above the normal reserve plus one block, reclaim silence
        // even without a preceding network gap. Never trim quiet speech.
        if (!pad && depth>=WARM_BYTES &&
            (extra>=(unsigned)n || depth-WARM_BYTES>=n*4)) {
            int i = 0;
            while (i<n && pcm[i]>=-1 && pcm[i]<=1) ++i;
            if (i==n) return false;
        }
        if (pad) {
            memset(pcm,0,(size_t)n*sizeof(*pcm));
            for (int i=0;i<RAMP && i<n;++i) pcm[i] = (int16_t)(last*(RAMP-i)/RAMP);
        } else if (padding) {
            for (int i=0;i<RAMP && i<n;++i) pcm[i] = (int16_t)(pcm[i]*i/RAMP);
        }
        padding = pad;
        last = pcm[n-1];
        return true;
    }
};

// The system FIFO can take over a second to start draining. Its writer
// must never hold the microphone, event channel or packet receive loop.
class Playback {
    static constexpr int BLOCK = OUTPUT_RATE/50, LIMIT = 16*BLOCK, CAP = 2*LIMIT;
    SpeakerGap gap;
    int16_t samples[CAP]{};
    int head = 0, count = 0;
    int peak = 0;
    uint32_t skipped = 0, stalls = 0, primed = 0, fifo_ms = 0;
    uint32_t fifo_empty = 0, low_ms = UINT32_MAX;
    uint32_t padded = 0, trimmed = 0;
    bool metered = false;
    int64_t first_write = 0;
    int displaced = 0;
    int64_t last_write = 0;
    bool closing = false, writing = false, started = false;
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
    pthread_t thread{};
    le_live_audio_out *bus = nullptr;

    // The Dot can pull two 2048-frame periods back to back at startup.
    // A short read can power the amplifier down for ~1.5 s. Prime three
    // periods plus a little scheduling margin in atomic 10 ms writes.
    void warm() {
        struct stat st{};
        if (stat(bus->path,&st) || !S_ISFIFO(st.st_mode)) return;
        int fd = open(bus->path,O_WRONLY|O_NONBLOCK|O_CLOEXEC);
        if (fd<0) return;
        static const int16_t silence[480*2]{};
        for (;;) {
            pthread_mutex_lock(&lock);
            bool done = closing || started;
            pthread_mutex_unlock(&lock);
            if (done) break;
            int queued = 0;
            if (ioctl(fd,FIONREAD,&queued)) break;
            // Some hosts always return zero on a FIFO writer. Only guard
            // a bus that has actually held two full render periods.
            if (queued>=2*PERIOD_BYTES) metered = true;
            if (queued<=WARM_BYTES-(int)sizeof(silence)) {
                ssize_t n = write(fd,silence,sizeof(silence));
                if (n<0 && errno!=EAGAIN && errno!=EINTR) break;
#ifdef __APPLE__
                // Darwin reports zero queued bytes on a FIFO writer.
                break;
#else
                // Fill complete periods before the renderer wakes. Once
                // primed, sleep until more silence can fit.
                if (n>0) continue;
#endif
            }
            poll(nullptr,0,5);
        }
        // Keep the same writer open across the handoff to the audio bus.
        bus->fd = fd;
        bus->opened = 1;
    }

    // The Dot closes PCM on a short read. Keep one complete period ready
    // if packets stop coming, without making every call wait for a larger
    // jitter buffer. Called with the queue lock held by the writer only.
    bool needs_padding() {
        while (!closing && (!started || !count)) {
            int depth = 0;
            if (!metered || !first_write || ioctl(bus->fd,FIONREAD,&depth)) {
                pthread_cond_wait(&changed,&lock);
                continue;
            }
            if (gap.due(depth,ring_now())) return true;
            timespec until{};
            clock_gettime(CLOCK_REALTIME,&until);
            if ((until.tv_nsec+=SpeakerGap::GRACE_MS*1000000)>=1000000000) {
                ++until.tv_sec;
                until.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&changed,&lock,&until);
        }
        return false;
    }

    void write_loop() {
        warm();
        static_assert(BLOCK==ReplyDynamics::BLOCK && OUTPUT_RATE==ReplyDynamics::RATE);
        ReplyDynamics reply;
        int16_t pcm[BLOCK];
        unsigned repair = 0;
        int previous = -1;
        for (;;) {
            pthread_mutex_lock(&lock);
            writing = false;
            bool pad = needs_padding();
            int n = pad ? BLOCK/2 : (count<BLOCK ? count : BLOCK);
            if (!pad) {
                for (int i=0;i<n;++i) pcm[i] = samples[(head+i)%CAP];
                head = (head+n)%CAP;
                count -= n;
            }
            writing = n>0 && !pad;
            pthread_mutex_unlock(&lock);
            if (!n) return;
            int prior = -1;
            if (bus->opened) (void)ioctl(bus->fd,FIONREAD,&prior);
            // A rise between our writes is a lower bound on what a
            // second writer contributed. Concurrent reads can hide it.
            int other = previous>=0 && prior>previous ? (prior-previous)/4 : 0;
            previous = prior;
            if (!gap.render(pcm,n,pad,metered && first_write ? prior : -1,repair)) {
                // Total silence removed may exceed total padding. Keep a
                // separate balance for recovery at the lower watermark.
                repair = repair>(unsigned)n ? repair-n : 0;
                pthread_mutex_lock(&lock);
                trimmed += n;
                displaced = std::clamp(displaced+other-n,0,LIMIT);
                pthread_mutex_unlock(&lock);
                continue;
            }
            reply.process(pcm,n);
            uint64_t before = bus->frames_written;
            int rc = le_live_audio_out_write(bus,pcm,n,OUTPUT_RATE);
            int bytes = -1;
            if (bus->opened) (void)ioctl(bus->fd,FIONREAD,&bytes);
            int written = (int)(bus->frames_written-before);
            if (prior>=0 && bytes>prior+4*written) other += (bytes-prior)/4-written;
            previous = bytes;
            pthread_mutex_lock(&lock);
            stalls = bus->stalls;
            if (!rc && pad) {
                padded += n;
                repair += n;
            }
            if (prior>=0) {
                uint32_t depth = (uint32_t)prior/(4*CLOCK_RATE/1000);
                if (depth<low_ms) low_ms = depth;
                if (!prior) ++fifo_empty;
            }
            if (bytes>=0) fifo_ms = (uint32_t)bytes/(4*CLOCK_RATE/1000);
            if (!rc) {
                last_write = ring_now();
                if (!first_write) first_write = last_write;
                if (metered) displaced = bytes<=WARM_BYTES ? 0 :
                    std::min(LIMIT,displaced+other);
            }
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
        // The peer sends Opus silence while the cold FIFO is still waking.
        // warm() is already supplying silence. Retain just one packet of
        // digital zero (including one LSB of decoder rounding). After any
        // other sample, let the writer handle pauses and gap recovery.
        if (!started) {
            for (int i=0;i<n;++i)
                if (pcm[i]>1 || pcm[i]<-1) { started = true; break; }
            if (!started && count+n>BLOCK) {
                primed += count+n-BLOCK;
                n = BLOCK-count;
            }
        }
        // A moving, shared FIFO can temporarily displace a word. Keep
        // only that much extra until the next silence. A blocked sink
        // gets no extra room. Never drop an existing word solely because
        // the pipe has just recovered and the allowance shrank.
        int limit = LIMIT;
        if (displaced && ring_now()-last_write<=100) limit += displaced;
        limit = std::max(limit,count);
        if (count+n>limit) {
            skipped += count+n-limit;
            head = (head+count+n-limit)%CAP;
            count = limit-n;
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
        media.primed_ms = primed/(OUTPUT_RATE/1000);
        media.padded_ms = padded/(OUTPUT_RATE/1000);
        media.trimmed_ms = trimmed/(OUTPUT_RATE/1000);
        media.fifo_ms = fifo_ms;
        media.fifo_empty = fifo_empty;
        media.low_ms = low_ms==UINT32_MAX ? 0 : low_ms;
        media.stalls = stalls;
        if (first_write) media.first_play_ms = (int32_t)(first_write-origin);
        pthread_mutex_unlock(&lock);
    }
    bool drained() {
        pthread_mutex_lock(&lock);
        bool idle = (!started || !count) && !writing;
        pthread_mutex_unlock(&lock);
        return idle;
    }
    void stop(bool drain) {
        pthread_mutex_lock(&lock);
        closing = true;
        if (!drain || !started) count = 0;
        pthread_cond_signal(&changed);
        pthread_mutex_unlock(&lock);
        pthread_join(thread,nullptr);
    }
};

// Packets normally go straight to the decoder. Only a hole in the RTP
// sequence opens a small reorder window. Five slots also bound a burst
// from a peer whose timestamps or sequence numbers jump.
struct Packet {
    int64_t arrived;
    uint32_t timestamp;
    uint16_t sequence, bytes;
    unsigned char payload[2048];
};

struct Call {
    int pc = -1, channel = -1, track = -1;
    uint32_t timestamp = 0;
    OpusEncoder *encoder = nullptr;
    OpusDecoder *decoder = nullptr;
    le_live_audio_out bus{};
    Playback output;
    Standby state{};
    Delegate delegate;
    int64_t playback_until = 0, ready_at = 0;
    int16_t mic[FRAME]{};
    size_t used = 0;
    bool received = false;
    char reported = 0;
    Packet pending[5]{};
    int queued = 0;
    uint16_t expected = 0;
    uint32_t remote_ssrc = 0, next_sample = 0;
    uint32_t previous_ssrc = 0;
    int64_t switched = -1;
    int reports = -1;
    // Prepare at most 2.56 s locally during ICE and DTLS. Longer waits
    // leave the rest in the normal bounded PCM path. No RTP timestamps
    // advance until the parent still wants this call at track open.
    struct Encoded {
        int bytes;
        unsigned char data[1275];
    };
    Encoded prepared[PREPARE_LIMIT]{};
    unsigned encoded = 0, released = 0, backlog = 0;
    bool prepare = false;
    std::atomic<int32_t> ice{-1};
    Media media;
    int64_t origin = 0, next_report = 0, arrival = 0;
    uint32_t stamp = 0;
    uint64_t mic_energy = 0;
    double jitter = 0;

    bool connect_peer(const char *curl_path);
    void report(int64_t now, bool final = false);
    void notice(Signal signal, int value = -1);
    bool control();
    bool encode(bool hold);
    bool transmit(const Encoded &packet);
    bool receive(const unsigned char *p, int size, int64_t now);
    bool release(int64_t now);
    bool finished(int64_t now);
    void play(const int16_t *pcm, int frames, int64_t now);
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
    if (rtcSetIceStateChangeCallback(pc,[](int,rtcIceState s,void *opaque) {
            if (s!=RTC_ICE_CONNECTED && s!=RTC_ICE_COMPLETED) return;
            auto &call = *static_cast<Call *>(opaque);
            int32_t initial = -1;
            call.ice.compare_exchange_strong(initial,(int32_t)(ring_now()-call.origin));
        })<0 ||
        rtcSetGatheringStateChangeCallback(pc,[](int,rtcGatheringState s,void *) {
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
    if (!gathered || failed || rtcGetLocalDescription(pc,offer,sizeof(offer))<=0) return false;
    int64_t offered = ring_now();
    media.offer_ms = (int32_t)(offered-origin);
    if (!exchange(curl_path,offer,answer)) return false;
    media.exchange_ms = (int32_t)(ring_now()-offered);
    return rtcSetRemoteDescription(pc,answer,"answer")==0;
}

void Call::notice(Signal signal, int value)
{
    if (reports<0 || signal==Signal::None) return;
    Notice n{'E',signal,value,media.events_dropped};
    if (send(reports,&n,sizeof(n),MSG_DONTWAIT)!=(ssize_t)sizeof(n)) ++media.events_dropped;
}

bool Call::control()
{
    static char event[EVENT_MAX+1];
    for (int i=0;i<16;i++) {
        int size = sizeof(event);
        int rc = rtcReceiveMessage(channel,event,&size);
        if (rc==RTC_ERR_NOT_AVAIL) {
            // Drain every queued correction before accepting a result.
            if (state.started && !state.paused) delegate.advance(ring_now());
            return true;
        }
        // Text sizes include the NUL and are negative. Also accept JSON
        // sent as a binary message, which carries no terminator.
        if (rc || size<-(int)sizeof(event) || size>EVENT_MAX) return false;
        int length = size<0 ? -size-1 : size;
        if (!length || memchr(event,0,(size_t)length)) return false;
        event[length] = 0;
        Delta delta;
        int64_t now = ring_now();
        bool open = state.event(event,now,&delta);
        if (state.signal!=Signal::Delegation && state.signal!=Signal::Acknowledged) notice(state.signal);
        if (state.started && (!state.paused || state.signal!=Signal::Delegation))
            delegate.ingest(event,state.signal,delta,now);
        if (!open) return false;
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
    media.ice_ms = ice.load();
    uint32_t captured = media.sent+(encoded-released);
    if (captured) media.mic_rms = (uint32_t)sqrt((double)mic_energy/(captured*FRAME));
    (void)send(reports,&media,sizeof(media),MSG_DONTWAIT);
}

bool Call::encode(bool hold)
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
        if (level>=32767) ++media.limited;
    }
    Encoded live_packet;
    Encoded &packet = hold ? prepared[encoded] : live_packet;
    packet.bytes = opus_encode(encoder,mic,FRAME,packet.data,sizeof(packet.data));
    if (packet.bytes<=0) return false;
    if (!hold) return transmit(packet);
    ++encoded;
    return true;
}

bool Call::transmit(const Encoded &packet)
{
    if (rtcSetTrackRtpTimestamp(track,timestamp)<0 ||
        rtcSendMessage(track,reinterpret_cast<const char *>(packet.data),packet.bytes)<0)
        return false;
    timestamp += CLOCK_RATE/50;
    ++media.sent;
    // A temporarily empty PCM socket doesn't mean the parent's backlog
    // is empty. Count through the last frame captured before the grant.
    if (backlog && media.sent==backlog) {
        media.batch_ms = media.sent*20;
        media.batch_send_ms = (uint32_t)(ring_now()-ready_at);
    }
    return true;
}

static unsigned word(const unsigned char *p) { return p[0]*256u+p[1]; }

void Call::play(const int16_t *pcm, int frames, int64_t now)
{
    // Silent RTP can continue after standby. Consume it without extending
    // the drain. A resume event reopens playback on the next packet.
    if (state.expired(now,playback_until)) return;
    if (playback_until<now) playback_until = now;
    playback_until += frames*1000/OUTPUT_RATE;
    output.push(pcm,frames);
}

bool Call::release(int64_t now)
{
    int16_t pcm[OUTPUT_RATE*120/1000];
    while (queued) {
        int first = 0;
        int64_t oldest = pending[0].arrived;
        for (int i=1;i<queued;++i) {
            if ((uint16_t)(pending[i].sequence-expected) <
                (uint16_t)(pending[first].sequence-expected)) first = i;
            if (pending[i].arrived<oldest) oldest = pending[i].arrived;
        }
        const Packet &p = pending[first];
        unsigned missing = (uint16_t)(p.sequence-expected);
        if (missing) {
            if (missing<=3 && queued<5 && now-oldest<25) break;
            media.lost += missing;
            // RTP timestamps use 48 kHz even for a narrowband source.
            // Recover the exact missing interval, including timestamp wrap.
            // Opus falls back to concealment if the next packet has no FEC.
            uint32_t gap = p.timestamp-next_sample;
            if (missing<=3 && gap>=missing*120 && gap<=2880 && !(gap%120)) {
                int frames = opus_decode(decoder,missing==1 ? p.payload : nullptr,
                    missing==1 ? p.bytes : 0,pcm,(int)gap,missing==1);
                if (frames<0 && missing==1)
                    frames = opus_decode(decoder,nullptr,0,pcm,(int)gap,0);
                if (frames>0) {
                    play(pcm,frames,now);
                    media.concealed_ms += frames*1000/OUTPUT_RATE;
                }
            } else if (opus_decoder_ctl(decoder,OPUS_RESET_STATE)) return false;
            // The gap is consumed even if this packet turns out to be
            // undecodable. Only its own duration is missing on the next pass.
            expected = p.sequence;
            next_sample = p.timestamp;
        }
        int frames = opus_decode(decoder,p.payload,p.bytes,pcm,OUTPUT_RATE*120/1000,0);
        if (frames>0) {
            play(pcm,frames,now);
            expected = (uint16_t)(p.sequence+1);
            next_sample = p.timestamp+(uint32_t)frames;
        }
        --queued;
        if (first!=queued) pending[first] = pending[queued];
    }
    return true;
}

bool Call::receive(const unsigned char *p, int size, int64_t now)
{
    if (size<12 || size>2048 || (p[0]>>6)!=2 || (p[1]&127)!=PT) return true;
    // Skip CSRCs, header extensions and optional RTP padding.
    int offset = 12+4*(p[0]&15);
    if (p[0]&16) {
        if (size<offset+4) return true;
        offset += 4+4*word(p+offset+2);
    }
    if (p[0]&32) {
        if (!p[size-1]) return true;
        size -= p[size-1];
    }
    if (offset>=size || opus_packet_get_nb_samples(p+offset,size-offset,OUTPUT_RATE)<=0) return true;
    uint16_t seq = (uint16_t)word(p+2);
    uint32_t rtp = word(p+4)<<16 | word(p+6);
    uint32_t ssrc = word(p+8)<<16 | word(p+10);
    if (received && ssrc==remote_ssrc) {
        bool duplicate = (int16_t)(seq-expected)<0;
        for (int i=0;i<queued;++i) duplicate |= pending[i].sequence==seq;
        if (duplicate) {
            ++media.late;
            return true;
        }
        if (seq==expected && queued) ++media.reordered;
        if (now-arrival>media.longest_gap_ms)
            media.longest_gap_ms = (uint32_t)(now-arrival);
        double gap = (now-arrival)-(int32_t)(rtp-stamp)/48.;
        if (fabs(gap)<2000) jitter += (fabs(gap)-jitter)/16;
        media.jitter_ms = (uint32_t)round(jitter);
    } else {
        if (!received) media.first_packet_ms = (int32_t)(now-origin);
        else {
            // A delayed packet on the old SSRC must not discard pending
            // audio from its replacement. Allow reuse after the transition.
            if (switched>=0 && now-switched<1000 && ssrc==previous_ssrc) {
                ++media.late;
                return true;
            }
            if (opus_decoder_ctl(decoder,OPUS_RESET_STATE)) return false;
            switched = now;
            previous_ssrc = remote_ssrc;
        }
        received = true;
        queued = 0;
        expected = seq;
        remote_ssrc = ssrc;
        next_sample = rtp;
        jitter = 0;
        media.jitter_ms = 0;
    }
    stamp = rtp;
    arrival = now;
    ++media.received;
    Packet &packet = pending[queued++];
    packet.arrived = now;
    packet.timestamp = rtp;
    packet.sequence = seq;
    packet.bytes = (uint16_t)(size-offset);
    memcpy(packet.payload,p+offset,packet.bytes);
    return release(now);
}

bool Call::playback()
{
    unsigned char p[2048];
    for (int i=0;i<8;++i) {
        int size = sizeof(p);
        int rc = rtcReceiveMessage(track,reinterpret_cast<char *>(p),&size);
        if (rc==RTC_ERR_NOT_AVAIL) break;
        if (rc || !receive(p,size,ring_now())) return false;
    }
    return release(ring_now());
}

bool Call::run(const char *path, const char *curl_path)
{
    origin = ring_now();
    le_live_audio_out_init(&bus,path,48000);
    int error;
    encoder = opus_encoder_create(16000,1,OPUS_APPLICATION_VOIP,&error);
    decoder = opus_decoder_create(OUTPUT_RATE,1,&error);
    if (!encoder || !decoder || opus_encoder_ctl(encoder,OPUS_SET_BITRATE(48000)) ||
        !output.start(&bus)) return false;
    delegate.init(curl_path,this,[](void *self,Signal code,int value) {
        static_cast<Call *>(self)->notice(code,value);
    },[](void *self,const char *message) {
        int id = static_cast<Call *>(self)->channel;
        return rtcIsOpen(id) && rtcSendMessage(id,message,-1)>=0;
    });
    bool idle = connect_peer(curl_path) && stream();
    delegate.cancel();
    output.stop(idle);
    report(ring_now(),true);
    return idle && !failed && send(0,"I",1,0)==1;
}

bool Call::finished(int64_t now)
{
    if (!state.expired(now,playback_until)) return false;
    // Once the grace period expires, play() drops further packets. Loss
    // in a continuing silence stream must not keep the microphone open
    // by perpetually leaving a packet in the reorder window.
    queued = 0;
    return output.drained();
}

bool Call::stream()
{
    bool ready = false;
    bool allowed = !prepare;
    if (prepare && (reports<0 || send(0,"P",1,0)!=1)) return false;
    while (!failed && !rtcIsClosed(channel) && !rtcIsClosed(track)) {
        if (!control()) return false;
        report(ring_now());
        // Standby needs microphone audio to wake. Only application commands
        // would need to wait for session.started.
        if (media.events_ms<0 && rtcIsOpen(channel))
            media.events_ms = (int32_t)(ring_now()-origin);
        if (!ready && rtcIsOpen(track)) {
            ready_at = ring_now();
            media.track_ms = (int32_t)(ready_at-origin);
            media.prepared_ms = encoded*20;
            if (send(0,"R",1,0)!=1) return false;
            ready = true;
            state.first_deadline = ring_now()+20000;
        }
        if (ready) {
            if (!playback()) return false;
            // Keep accepting speech and resume events while the writer has
            // queued audio or is blocked in a write to the speaker FIFO.
            if (finished(ring_now())) return true;
        }
        // Never send a prepared frame on track-open alone. A simultaneous
        // mute, Action stop or wake disconnect must be able to cancel it.
        bool send_now = ready && allowed;
        bool draining = send_now && released<encoded;
        bool read_pcm = !draining && (send_now || (prepare && encoded<PREPARE_LIMIT));
        pollfd input[] = {{0,(short)(read_pcm ? POLLIN : 0),0},
                          {ready && !allowed ? reports : -1,POLLIN,0}};
        int rc = poll(input,2,draining ? 0 : 5);
        if (rc<0 && errno==EINTR) continue;
        if (rc<0 || ((input[0].revents|input[1].revents)&(POLLHUP|POLLERR|POLLNVAL))) return false;
        if (input[1].revents&POLLIN) {
            unsigned char data[sizeof(Grant)+1];
            if (recv(reports,data,sizeof(data),MSG_DONTWAIT)!=(ssize_t)sizeof(Grant)) return false;
            Grant grant;
            memcpy(&grant,data,sizeof(grant));
            if (grant.tag!='G' || grant.frames>START_MS/20 || grant.frames<encoded) return false;
            backlog = grant.frames;
            allowed = true;
            continue;
        }
        // Service control and downlink between packets even in a burst.
        if (draining) {
            if (!transmit(prepared[released++])) return false;
        } else if ((input[0].revents&POLLIN) && !encode(!send_now)) return false;
    }
    return false;
}
} // namespace

#ifndef LE_AGENT_TEST_PEER
int main(int argc, char **argv)
{
    if (argc!=2 || !*argv[1]) return 2;
    signal(SIGPIPE,SIG_IGN);
    // Snapshot timerd's local time zone before any worker thread starts.
    le_timezone_follow(nullptr);
    rtcInitLogger(RTC_LOG_NONE,nullptr);
    static Call call;
    const char *extra = getenv("LE_AGENT_REPORTS");
    if (extra && !strcmp(extra,"3") && !fcntl(live::REPORT_FD,F_SETFD,FD_CLOEXEC))
        call.reports = live::REPORT_FD;
    const char *prepare = getenv("LE_AGENT_PREPARE");
    call.prepare = call.reports>=0 && prepare && !strcmp(prepare,"1");
    bool idle = call.run(nullptr,argv[1]);
    le_live_audio_out_cancel(&call.bus);
    if (call.pc>=0) rtcClosePeerConnection(call.pc);
    _exit(idle ? 0 : 1);
}
#endif
