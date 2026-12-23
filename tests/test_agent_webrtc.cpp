/* Replace only the HTTPS exchange with a second real ICE/DTLS/SRTP peer.
 * Echo Opus back over the negotiated track. Never load credentials. */
#define LE_AGENT_TEST_PEER
#include "../src/adapter/agent_webrtc.cpp"
#include <assert.h>
#include <stdlib.h>
#include <sys/stat.h>

static std::atomic<int> remote{-1}, packets{0};
static std::atomic<bool> complete{false};
static int peer;

static void emit(const char *event, bool binary = false)
{
    assert(rtcSendMessage(remote,event,binary ? (int)strlen(event) : -1)>=0);
}

bool live::exchange(const char *, const char *offer, char *answer)
{
    assert(strstr(offer,"opus/48000/2") && strstr(offer,"a=sendrecv"));
    rtcConfiguration config{};
    config.disableAutoNegotiation = true;
    peer = rtcCreatePeerConnection(&config);
    assert(peer>=0);
    rtcSetUserPointer(peer,&peer);
    rtcSetGatheringStateChangeCallback(peer,[](int,rtcGatheringState s,void *) {
        if (s==RTC_GATHERING_COMPLETE) complete = true;
    });
    rtcSetDataChannelCallback(peer,[](int,int id,void *) {
        char label[32];
        assert(rtcGetDataChannelLabel(id,label,sizeof(label))>0 && !strcmp(label,"oai-events"));
        remote = id;
    });
    rtcSetTrackCallback(peer,[](int,int id,void *) {
        rtcSetMessageCallback(id,[](int track,const char *data,int size,void *) {
            if (size<12 || (data[1]&127)!=PT) return;
            static uint32_t previous;
            const auto *p = reinterpret_cast<const unsigned char *>(data);
            uint32_t stamp = (word(p+4)<<16)|word(p+6);
            if (packets) assert(stamp-previous==960);
            previous = stamp;
            assert(rtcSendMessage(track,data,size)>=0);
            if (++packets==1) {
                emit("{\"type\":\"session.started\"}");
                emit("{\"type\":\"session.resumed\"}");
                emit("{\"type\":\"session.input_transcript.delta\"}");
                emit("{\"type\":\"session.input_transcript.delta\"}");
            }
            if (packets==2) {
                emit("{\"type\":\"session.paused\"}");
                emit("{\"type\":\"session.resumed\"}");
            }
            if (packets==4) {
                emit("{\"type\":\"session.output_transcript.delta\"}");
                emit("{\"type\":\"session.paused\"}",true);
            }
        });
    });
    assert(!rtcSetRemoteDescription(peer,offer,"offer"));
    assert(!rtcSetLocalDescription(peer,"answer"));
    for (int i=0;i<200 && !complete;i++) poll(nullptr,0,5);
    return complete && rtcGetLocalDescription(peer,answer,SDP_SIZE)>0;
}

static void stalled_speaker(const char *path)
{
    char fifo[LE_LIVE_AUDIO_OUT_PATH_MAX];
    assert(snprintf(fifo,sizeof(fifo),"%s.fifo",path)<(int)sizeof(fifo));
    assert(!mkfifo(fifo,0600));
    int fd = open(fifo,O_RDWR|O_NONBLOCK);
    assert(fd>=0);
    le_live_audio_out bus{};
    le_live_audio_out_init(&bus,fifo,48000);
    Playback output;
    assert(output.start(&bus));
    pollfd ready{fd,POLLIN,0};
    assert(poll(&ready,1,500)==1);
    poll(nullptr,0,60);
    char warmup[3841];
    ssize_t bytes = read(fd,warmup,sizeof(warmup));
    assert(bytes>0 && bytes<=3840);
    for (int i=0;i<bytes;++i) assert(!warmup[i]);
    // Hold a full bus through two seconds' worth of incoming audio.
    int16_t pcm[480]{};
    while (write(fd,pcm,sizeof(pcm))>0) {}
    assert(errno==EAGAIN);
    int64_t begin = ring_now();
    for (int i=0;i<100;++i) {
        for (auto &sample : pcm) sample = i==99 ? 3000 : -3000;
        output.push(pcm,480);
    }
    assert(ring_now()-begin<500);
    int16_t last = 0;
    while (last<2500 && ring_now()-begin<1500) {
        ssize_t n = read(fd,pcm,sizeof(pcm));
        if (n>0) last = pcm[n/2-1];
        else poll(&ready,1,10);
    }
    output.stop(true);
    assert(last>=2500 && !bus.write_errors);
    // At most 16 queued frames plus one already being written.
    assert(bus.frames_written<=17*960);
    le_live_audio_out_close(&bus);
    close(fd);
    assert(!unlink(fifo));
}

int main(int argc,char **argv)
{
    alarm(10);
    assert(argc==2);
    stalled_speaker(argv[1]);
    int pair[2];
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    assert(dup2(pair[0],0)==0);
    close(pair[0]);
    int16_t audio[4*FRAME]{};
    // A silent first frame must also arrive at the peer.
    for (int i=FRAME;i<4*FRAME;i++) audio[i] = i%32<16 ? 3000 : -3000;
    assert(write(pair[1],audio,sizeof(audio))==(ssize_t)sizeof(audio));
    rtcInitLogger(RTC_LOG_NONE,nullptr);
    static Call call;
    assert(call.run(argv[1],nullptr));
    char status[4];
    assert(read(pair[1],status,4)==4 && !memcmp(status,"RUAI",4));
    assert(packets==4 && call.state.started && call.state.resumed && call.state.paused);
    // The resampler keeps a small tail for the next packet.
    assert(call.bus.frames_written>=4*960-4 && call.bus.frames_written<=4*960);
    int fd = open(argv[1],O_RDONLY);
    int16_t out[4*960*2]{};
    assert(fd>=0 && read(fd,out,sizeof(out))==(ssize_t)call.bus.frames_written*4);
    int peak = 0;
    for (auto sample : out) if (sample>peak) peak = sample;
    assert(peak>1000);
    puts("agentd WebRTC loopback: speaker warmup, blocked FIFO, Opus RTP, standby and 48 kHz playback passed");
    fflush(stdout);
    _exit(0);
}
