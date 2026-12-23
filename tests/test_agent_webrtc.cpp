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
                emit(R"({"type":"session.input_transcript.delta","delta":"red","start_ms":0,"end_ms":80})");
                emit(R"({"type":"session.input_transcript.delta","delta":" red","start_ms":80,"end_ms":110})");
            }
            if (packets==2) {
                emit("{\"type\":\"session.paused\"}");
                emit("{\"type\":\"session.resumed\"}");
            }
            if (packets==4) {
                emit(R"({"type":"session.output_transcript.delta","delta":"Blue.","start_ms":120,"end_ms":240})",true);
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

struct BlockedCall {
    int socket, sink;
    size_t padding;
    int16_t audio[5*960*2]{};
    size_t bytes = 0;
};

static void *resume_call(void *arg)
{
    auto &test = *static_cast<BlockedCall *>(arg);
    char status[3];
    assert(recv(test.socket,status,3,MSG_WAITALL)==3 && !memcmp(status,"RUA",3));
    // The peer paused on packet four. Hold the FIFO past the normal 300 ms
    // standby grace period, then speak again before the speaker can drain.
    poll(nullptr,0,550);
    emit("{\"type\":\"session.resumed\"}");
    emit("{\"type\":\"session.input_transcript.delta\"}");
    assert(read(test.socket,status,1)==1 && status[0]=='U');
    int16_t next[FRAME]{};
    assert(write(test.socket,next,sizeof(next))==(ssize_t)sizeof(next));
    for (int i=0;i<150 && packets<5;++i) poll(nullptr,0,5);
    assert(packets==5);

    while (test.padding) {
        char data[4096];
        size_t n = test.padding<sizeof(data) ? test.padding : sizeof(data);
        ssize_t got = read(test.sink,data,n);
        assert(got>0);
        test.padding -= (size_t)got;
    }
    pollfd input{test.sink,POLLIN,0};
    while (test.bytes<sizeof(test.audio)-4*4) {
        assert(poll(&input,1,1000)==1);
        ssize_t got = read(test.sink,reinterpret_cast<char *>(test.audio)+test.bytes,
                           sizeof(test.audio)-test.bytes);
        assert(got>0);
        test.bytes += (size_t)got;
    }
    emit("{\"type\":\"session.paused\"}");
    return nullptr;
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
    char fifo[LE_LIVE_AUDIO_OUT_PATH_MAX];
    assert(snprintf(fifo,sizeof(fifo),"%s.call",argv[1])<(int)sizeof(fifo));
    assert(!mkfifo(fifo,0600));
    BlockedCall test{pair[1],open(fifo,O_RDWR|O_NONBLOCK),0};
    assert(test.sink>=0);
    // Use the POSIX minimum PIPE_BUF so every padding write is atomic.
    char padding[512]{};
    while (write(test.sink,padding,sizeof(padding))==(ssize_t)sizeof(padding))
        test.padding += sizeof(padding);
    assert(errno==EAGAIN);
    int16_t audio[4*FRAME]{};
    // A silent first frame must also arrive at the peer.
    for (int i=FRAME;i<4*FRAME;i++) audio[i] = i%32<16 ? 3000 : -3000;
    assert(write(pair[1],audio,sizeof(audio))==(ssize_t)sizeof(audio));
    rtcInitLogger(RTC_LOG_NONE,nullptr);
    static Call call;
    int reports[2];
    assert(!socketpair(AF_UNIX,SOCK_DGRAM,0,reports));
    int capacity = 65536;
    assert(!setsockopt(reports[1],SOL_SOCKET,SO_RCVBUF,&capacity,sizeof(capacity)));
    call.reports = reports[0];
    pthread_t sender;
    assert(!pthread_create(&sender,nullptr,resume_call,&test));
    assert(call.run(fifo,nullptr));
    assert(!pthread_join(sender,nullptr));
    char status;
    assert(read(pair[1],&status,1)==1 && status=='I');
    assert(packets==5 && call.state.started && call.state.resumed && call.state.paused);
    assert(call.bus.stalls>0 && !call.bus.write_errors);
    const char *expected[] = {"red"," red","Blue."};
    int fragments = 0;
    Media report;
    for (;;) {
        Delta delta;
        ssize_t n = recv(reports[1],&delta,sizeof(delta),MSG_DONTWAIT);
        if (n<0) break;
        if (n==(ssize_t)sizeof(report)) {
            memcpy(&report,&delta,sizeof(report));
            continue;
        }
        assert(n==(ssize_t)sizeof(delta) && fragments<3);
        assert(delta.role==(fragments==2 ? 'A' : 'U'));
        assert(!strcmp(delta.text,expected[fragments++]));
        assert(delta.start_ms>=0 && delta.start_ms<delta.end_ms);
    }
    assert(fragments==3 && report.tag=='M' && report.dropped==1);
    assert(report.sent==5 && report.received==5 && !report.lost);
    assert(report.mic_peak==3000 && report.mic_rms>0 && report.stalls);
    assert(report.first_packet_ms>=0 && report.first_play_ms>report.first_packet_ms);
    close(reports[0]);
    close(reports[1]);
    // The resampler keeps a small tail for the next packet.
    assert(call.bus.frames_written>=5*960-4 && call.bus.frames_written<=5*960);
    if (test.bytes!=call.bus.frames_written*4)
        fprintf(stderr,"read %zu bytes for %llu frames\n",test.bytes,
                (unsigned long long)call.bus.frames_written);
    assert(test.bytes==call.bus.frames_written*4);
    close(test.sink);
    assert(!unlink(fifo));
    int peak = 0;
    for (auto sample : test.audio) if (sample>peak) peak = sample;
    assert(peak>1000);
    puts("agentd WebRTC loopback: speaker warmup, blocked FIFO, Opus RTP, standby and 48 kHz playback passed");
    fflush(stdout);
    _exit(0);
}
