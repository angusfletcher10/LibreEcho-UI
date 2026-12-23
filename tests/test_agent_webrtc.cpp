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
static constexpr int BATCH = 80; // 1.6 s buffered during setup

static void emit(const char *event, bool binary = false)
{
    assert(rtcSendMessage(remote,event,binary ? (int)strlen(event) : -1)>=0);
}

static void packet_timing()
{
    // Exercise the production Opus decoder with CSRC, extension, padding,
    // sequence and timestamp wrap, reordering, loss, and a source switch.
    static Call call;
    call.state.resumed = true;
    int error = 0;
    OpusEncoder *enc = opus_encoder_create(48000,1,OPUS_APPLICATION_VOIP,&error);
    call.decoder = opus_decoder_create(48000,1,&error);
    assert(enc && call.decoder);
    int16_t tone[960];
    for (int i=0;i<960;++i) tone[i] = i%96<48 ? -4200 : 4200;
    unsigned char packet[1600]{0xb1,PT};
    packet[11] = 1;
    packet[19] = 1; // one 32-bit extension word
    int bytes = opus_encode(enc,tone,960,packet+24,1275);
    assert(bytes>0);
    int size = bytes+24+4;
    packet[size-1] = 4;
    auto receive = [&](int seq, uint32_t time, int now){
        packet[2] = (uint8_t)(seq>>8);
        packet[3] = (uint8_t)seq;
        for (int i=0;i<4;++i) packet[4+i]=(uint8_t)(time>>(24-8*i));
        assert(call.receive(packet,size,now));
    };
    auto queued_ms = [&](){
        Media m;
        call.output.snapshot(m,0);
        return m.queued_ms;
    };
    assert(call.receive(packet,17,1) && !call.received);
    receive(65534,0u-1920,10);
    receive(0,0,30);
    assert(queued_ms()==20 && call.queued==1);
    receive(65535,0u-960,35);
    assert(queued_ms()==60 && !call.queued && call.media.reordered==1);
    receive(0,0,38);
    assert(queued_ms()==60 && call.media.late==1 && !call.media.lost);
    receive(2,1920,70);
    assert(call.release(94) && queued_ms()==60);
    assert(call.release(95) && queued_ms()==100);
    assert(call.media.lost==1 && call.media.concealed_ms==20);
    receive(1,960,96);
    assert(call.media.late==2 && queued_ms()==100);
    receive(5,4800,130);
    assert(call.release(160) && queued_ms()==160);
    assert(call.media.lost==3 && call.media.concealed_ms==60);
    // A timestamp gap alone (e.g. DTX) must not manufacture a long tail.
    receive(6,480000,180);
    receive(100,960000,200);
    assert(queued_ms()==200 && call.media.concealed_ms==60);
    packet[11] = 2;
    receive(49000,300,220);
    assert(queued_ms()==220 && call.media.lost==96 && call.media.received==8);
    // Two CBR frames with an odd payload length pass the duration check
    // but fail to decode. The missing packet before this one must not be
    // concealed twice when the next good packet arrives.
    unsigned char toc = packet[24];
    int full = size;
    packet[24] = 0x91; // two 10 ms frames
    size = 24+2+4;
    unsigned char original = packet[size-1];
    packet[size-1] = 4;
    receive(49002,2220,260);
    assert(call.release(285) && call.media.lost==97);
    packet[24] = toc;
    packet[size-1] = original;
    size = full;
    receive(49003,3180,290);
    assert(call.release(315) && call.media.lost==98);
    assert(queued_ms()==280 && call.media.concealed_ms==100);
    receive(49005,5100,320);
    packet[11] = 1;
    receive(101,960960,324);
    assert(call.queued==1 && call.media.late==3);
    packet[11] = 2;
    receive(49004,4140,330);
    assert(!call.queued && queued_ms()==320 && call.media.reordered==2);

    // A continuing stream with gaps can keep a reorder window open after
    // standby. It must not extend the microphone deadline.
    static Call idle;
    idle.decoder = opus_decoder_create(48000,1,&error);
    assert(idle.decoder);
    idle.state.resumed = true;
    idle.state.paused = 10;
    assert(idle.receive(packet,size,320));
    for (int i=0;i<8;++i) {
        packet[3] += 2;
        assert(idle.receive(packet,size,340+i*20));
        assert(idle.queued);
    }
    assert(idle.finished(480) && !idle.queued);
    opus_decoder_destroy(idle.decoder);
    opus_encoder_destroy(enc);
    opus_decoder_destroy(call.decoder);
}

bool live::post(Task &task, Endpoint endpoint, const char *body, char *out, size_t capacity)
{
    assert(endpoint==Endpoint::Responses && !task.curl && !strcmp(task.id,"item_peer"));
    assert(strstr(body,"red red") && !strstr(body,"item_peer"));
    int n = snprintf(out,capacity,R"({"status":"completed","output":[{"type":"message","role":"assistant","content":[{"type":"output_text","text":"Blue."}]}]})");
    return n>0 && (size_t)n<capacity;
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
            // Echo only the final four setup packets and the live packet
            // into the deliberately blocked speaker. Check every timestamp.
            if (packets>=BATCH-4) assert(rtcSendMessage(track,data,size)>=0);
            ++packets;
        });
    });
    assert(!rtcSetRemoteDescription(peer,offer,"offer"));
    assert(!rtcSetLocalDescription(peer,"answer"));
    for (int i=0;i<200 && !complete;i++) poll(nullptr,0,5);
    return complete && rtcGetLocalDescription(peer,answer,SDP_SIZE)>0;
}

static void gap_recovery()
{
    SpeakerGap gap;
    int16_t pcm[480];
    for (auto &sample : pcm) sample = 9600;
    assert(gap.render(pcm,480,false,WARM_BYTES,0));
    assert(!gap.due(PERIOD_BYTES-1,100));
    assert(!gap.due(1000,107));
    // The next packet beats the deadline. It must remain uninterrupted.
    assert(gap.render(pcm,480,false,1000,0));
    for (auto sample : pcm) assert(sample==9600);
    assert(!gap.due(512,115) && gap.due(512,123));
    assert(gap.render(pcm,480,true,512,0));
    for (int i=0;i<480;++i) assert(pcm[i]==(i<96 ? 9600-100*i : 0));
    assert(gap.due(512,124) && !gap.due(PERIOD_BYTES,124));
    assert(gap.render(pcm,480,true,512,480));
    for (auto sample : pcm) assert(!sample);
    for (auto &sample : pcm) sample = -4800;
    assert(gap.render(pcm,480,false,1000,960));
    for (int i=0;i<480;++i) assert(pcm[i]==(i<96 ? -50*i : -4800));
    memset(pcm,0,sizeof(pcm));
    assert(gap.render(pcm,480,false,WARM_BYTES-1,960));
    assert(gap.render(pcm,480,false,WARM_BYTES,479));
    assert(!gap.render(pcm,480,false,WARM_BYTES,480));
    // A shared pipe can also get ahead when no padding was inserted.
    // Require a whole block of headroom, and preserve quiet words.
    assert(gap.render(pcm,480,false,WARM_BYTES+1919,0));
    pcm[0] = -1;
    pcm[479] = 1;
    assert(!gap.render(pcm,480,false,WARM_BYTES+1920,0));
    pcm[125] = -2;
    assert(gap.render(pcm,480,false,WARM_BYTES+1920,0) && pcm[125]==-2);
    pcm[277] = 2;
    assert(gap.render(pcm,480,false,WARM_BYTES,960) && pcm[277]==2);
    assert(gap.due(0,125));
}

#ifdef __linux__
static void shared_speaker(const char *path)
{
    char fifo[LE_LIVE_AUDIO_OUT_PATH_MAX];
    assert(snprintf(fifo,sizeof(fifo),"%s.shared",path)<(int)sizeof(fifo));
    assert(!mkfifo(fifo,0600));
    int fd = open(fifo,O_RDWR|O_NONBLOCK);
    assert(fd>=0);
    if (fcntl(fd,F_GETPIPE_SZ)>=65536) {
        le_live_audio_out bus{};
        le_live_audio_out_init(&bus,fifo,48000);
        Playback output;
        assert(output.start(&bus));
        auto depth = [&]() {
            int bytes;
            assert(!ioctl(fd,FIONREAD,&bytes));
            return bytes;
        };
        auto drain = [&]() {
            for (int i=0;i<250 && !output.drained();++i) poll(nullptr,0,2);
            assert(output.drained());
        };
        for (int i=0;i<250 && depth()<WARM_BYTES;++i) poll(nullptr,0,2);
        assert(depth()==WARM_BYTES);
        int16_t pcm[960];
        for (auto &sample : pcm) sample = 1000;
        output.push(pcm,960);
        drain();
        // A concurrent writer inserts a 90 ms button cue on the same
        // timeline. Stop the sink so no wall-clock assumptions are needed.
        int before = depth();
        for (int i=0;i<9;++i) assert(write(fd,pcm,sizeof(pcm))==(ssize_t)sizeof(pcm));
        for (auto &sample : pcm) sample = -1000;
        output.push(pcm,960);
        drain();
        assert(depth()==before+90*192+960*4);
        memset(pcm,0,sizeof(pcm));
        for (int i=0;i<6;++i) output.push(pcm,960);
        drain();
        Media stats;
        output.snapshot(stats,0);
        assert(!stats.padded_ms && stats.trimmed_ms==120 && !stats.skipped_ms);
        assert(depth()==before+90*192+960*4);
        // Return to exactly the normal reserve. Earlier trims must not
        // underflow the repair balance and discard this quiet interval.
        char data[65536];
        int n = depth()-WARM_BYTES;
        assert(read(fd,data,n)==n);
        output.push(pcm,960);
        drain();
        assert(depth()==WARM_BYTES+960*4);
        output.stop(true);
        le_live_audio_out_close(&bus);
    }
    close(fd);
    assert(!unlink(fifo));
}
#endif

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
    char warmup[140*192+1];
    ssize_t bytes = read(fd,warmup,sizeof(warmup));
    assert(bytes>0 && bytes<=140*192);
#ifdef __linux__
    // A blocked reader with enough room for a full warmup must have
    // enough data to survive consecutive Dot engine reads.
    if (fcntl(fd,F_GETPIPE_SZ)>=140*192) assert(bytes>=2*2048*4);
#endif
    for (int i=0;i<bytes;++i) assert(!warmup[i]);
    // Hold a full bus through two seconds' worth of incoming audio.
    int16_t pcm[OUTPUT_RATE/50]{};
    while (write(fd,pcm,sizeof(pcm))>0) {}
    assert(errno==EAGAIN);
    // Two seconds of silent RTP while the speaker is cold must not force
    // speech to the back of a full FIFO. Standby must still be able to end.
    for (int i=0;i<100;++i) output.push(pcm,OUTPUT_RATE/50);
    Media stats;
    output.snapshot(stats,0);
    assert(stats.queued_ms==20 && stats.primed_ms==1980 && stats.skipped_ms==0);
    assert(output.drained());
    int64_t begin = ring_now();
    for (int i=0;i<100;++i) {
        // The final marker must survive the speech high pass. End a
        // 1 kHz tone on its positive peak instead of sending DC.
        for (int j=0;j<OUTPUT_RATE/50;++j)
            pcm[j] = i==99 ? (int16_t)(3000*cos((j+1)*6.28318530718/48)) : -3000;
        output.push(pcm,OUTPUT_RATE/50);
    }
    assert(ring_now()-begin<500);
    int16_t last = 0;
    while (last<5000 && ring_now()-begin<1500) {
        ssize_t n = read(fd,pcm,sizeof(pcm));
        if (n>0) last = pcm[n/2-1];
        else poll(&ready,1,10);
    }
#ifdef __linux__
    if (bytes>=2*2048*4) {
        // Emulate the Dot's render loop through a ~220 ms RTP gap. Each
        // read needs an entire 2048-frame stereo period or the amp closes.
        int16_t period[2048*2];
        for (int i=0;i<5;++i) {
            poll(nullptr,0,43);
            assert(read(fd,period,sizeof(period))==(ssize_t)sizeof(period));
            // The first repair fades out. No old syllables may repeat.
            if (i) for (auto sample : period) assert(!sample);
        }
        output.snapshot(stats,0);
        assert(stats.padded_ms>=200 && !stats.trimmed_ms);
    }
#endif
    output.stop(true);
    assert(last>=5000 && !bus.write_errors);
    output.snapshot(stats,0);
    assert(stats.skipped_ms>0 && stats.peak_ms==320 && !stats.queued_ms);
    // At most 16 queued frames plus one already being written.
    assert(bus.frames_written<=17*960+stats.padded_ms*48);
    le_live_audio_out_close(&bus);
    close(fd);
    assert(!unlink(fifo));
}

struct BlockedCall {
    int socket, sink, control;
    size_t padding;
    int16_t audio[5*960*2]{};
    size_t bytes = 0;
    Media report{};
    int fragments = 0, notices = 0;

    void collect() {
        const char *expected[] = {"red"," red","Blue."};
        for (;;) {
            unsigned char packet[sizeof(Delta)+1];
            ssize_t n = recv(control,packet,sizeof(packet),MSG_DONTWAIT);
            if (n<0 && errno==EINTR) continue;
            if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) return;
            if (n==(ssize_t)sizeof(report)) {
                memcpy(&report,packet,sizeof(report));
                continue;
            }
            if (n==(ssize_t)sizeof(Notice)) {
                Notice e;
                memcpy(&e,packet,sizeof(e));
                const Signal sequence[] = {Signal::Started,Signal::Resumed,Signal::Delegation,
                    Signal::ModelStarted,Signal::ModelFinished,Signal::Submitted,Signal::Paused,
                    Signal::Resumed,Signal::Paused,Signal::Resumed,Signal::Paused};
                assert(e.tag=='E' && !e.dropped && notices<11);
                if (notices>=2 && notices<6) assert(e.value==1);
                assert(e.type==sequence[notices++]);
                continue;
            }
            Delta delta;
            assert(n==(ssize_t)sizeof(delta) && fragments<3);
            memcpy(&delta,packet,sizeof(delta));
            assert(delta.role==(fragments==2 ? 'A' : 'U'));
            assert(!strcmp(delta.text,expected[fragments++]));
            assert(delta.start_ms>=0 && delta.start_ms<delta.end_ms);
        }
    }
};

static void *resume_call(void *arg)
{
    auto &test = *static_cast<BlockedCall *>(arg);
    char status[3];
    assert(read(test.socket,status,1)==1 && status[0]=='P');
    static int16_t audio[BATCH*FRAME]{};
    for (int i=0;i<BATCH*FRAME;i++)
        if (i/FRAME!=BATCH-4) audio[i] = i%32<16 ? 3000 : -3000;
    // A half sample can straddle the local-encode/ready boundary.
    size_t left = sizeof(audio)-1;
    auto p = reinterpret_cast<const char *>(audio);
    while (left) {
        ssize_t n = write(test.socket,p,left);
        assert(n>0);
        p += n;
        left -= n;
    }
    assert(read(test.socket,status,1)==1 && status[0]=='R');
    poll(nullptr,0,220);
    assert(!packets); // The parent has not released the buffered speech.
    Grant grant{'G', BATCH};
    assert(send(test.control,&grant,sizeof(grant),0)==(ssize_t)sizeof(grant));
    // Let the prepared queue empty before the final byte arrives.
    for (int i=0;i<200 && packets<BATCH-1;++i) poll(nullptr,0,5);
    assert(packets==BATCH-1);
    assert(write(test.socket,p,1)==1);
    // The SRTP track can carry the entire batch before the event channel
    // has opened. Wait on the test driver, never in the peer's callback.
    for (int i=0;i<400 && (packets<BATCH || remote<0 || !rtcIsOpen(remote));++i)
        poll(nullptr,0,5);
    assert(packets==BATCH && remote>=0 && rtcIsOpen(remote));
    emit("{\"type\":\"session.started\"}");
    emit("{\"type\":\"session.resumed\"}");
    emit(R"({"type":"session.input_transcript.delta","delta":"red","start_ms":0,"end_ms":80})");
    emit(R"({"type":"session.input_transcript.delta","delta":" red","start_ms":80,"end_ms":110})");
    emit(R"({"type":"session.delegation.created","offset_ms":160,"delegation":{"id":"item_peer","type":"delegation","target":"client"}})");
    // The speaker is still blocked. A result must cross the real data
    // channel and remain associated with the original delegation.
    char answer[1024]{};
    for (int i=0;i<400;++i) {
        int size = sizeof(answer);
        int result = rtcReceiveMessage(remote,answer,&size);
        if (result==RTC_ERR_NOT_AVAIL) { poll(nullptr,0,5); continue; }
        assert(!result && size<0);
        break;
    }
    assert(strstr(answer,"session.commentary.append") && strstr(answer,"\"content\":\"Blue.\""));
    assert(strstr(answer,"\"delegation_id\":\"item_peer\""));
    emit("{\"type\":\"session.paused\"}");
    emit("{\"type\":\"session.resumed\"}");
    emit(R"({"type":"session.output_transcript.delta","delta":"Blue.","start_ms":120,"end_ms":240})",true);
    emit("{\"type\":\"session.paused\"}",true);
    assert(recv(test.socket,status,2,MSG_WAITALL)==2 && !memcmp(status,"UA",2));
    // The peer paused after the burst. Hold the FIFO past the normal 300 ms
    // standby grace period, then speak again before the speaker can drain.
    poll(nullptr,0,550);
    emit("{\"type\":\"session.resumed\"}");
    emit("{\"type\":\"session.input_transcript.delta\"}");
    assert(read(test.socket,status,1)==1 && status[0]=='U');
    int16_t next[FRAME]{};
    assert(write(test.socket,next,sizeof(next))==(ssize_t)sizeof(next));
    for (int i=0;i<150 && packets<BATCH+1;++i) poll(nullptr,0,5);
    assert(packets==BATCH+1);

    // The echo crosses the peer asynchronously. Wait for the receiver's
    // own counter while the reader is blocked. Sending is not receipt.
    pollfd feedback{test.control,POLLIN,0};
    const auto deadline = ring_now()+800;
    while (test.report.received<5 && ring_now()<deadline) {
        test.collect();
        if (test.report.received<5) poll(&feedback,1,50);
    }
    assert(test.report.received==5);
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
    packet_timing();
    gap_recovery();
#ifdef __linux__
    shared_speaker(argv[1]);
#endif
    stalled_speaker(argv[1]);
    int pair[2];
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    assert(dup2(pair[0],0)==0);
    close(pair[0]);
    char fifo[LE_LIVE_AUDIO_OUT_PATH_MAX];
    assert(snprintf(fifo,sizeof(fifo),"%s.call",argv[1])<(int)sizeof(fifo));
    assert(!mkfifo(fifo,0600));
    BlockedCall test{pair[1],open(fifo,O_RDWR|O_NONBLOCK),-1,0};
    assert(test.sink>=0);
    // Use the POSIX minimum PIPE_BUF so every padding write is atomic.
    char padding[512]{};
    while (write(test.sink,padding,sizeof(padding))==(ssize_t)sizeof(padding))
        test.padding += sizeof(padding);
    assert(errno==EAGAIN);
    rtcInitLogger(RTC_LOG_NONE,nullptr);
    static Call call;
    int reports[2];
    assert(!socketpair(AF_UNIX,SOCK_DGRAM,0,reports));
    int capacity = 65536;
    assert(!setsockopt(reports[1],SOL_SOCKET,SO_RCVBUF,&capacity,sizeof(capacity)));
    call.reports = reports[0];
    call.prepare = true;
    test.control = reports[1];
    pthread_t sender;
    assert(!pthread_create(&sender,nullptr,resume_call,&test));
    assert(call.run(fifo,nullptr));
    assert(!pthread_join(sender,nullptr));
    char status;
    assert(read(pair[1],&status,1)==1 && status=='I');
    assert(packets==BATCH+1 && call.state.started && call.state.resumed && call.state.paused);
    assert(call.bus.stalls>0 && !call.bus.write_errors);
    test.collect();
    const Media &report = test.report;
    assert(test.notices==11 && !report.events_dropped);
    assert(test.fragments==3 && report.tag=='M' && report.dropped==1);
    assert(report.sent==BATCH+1 && report.received==5 && !report.lost);
    fprintf(stderr,"startup: %u ms prepared, %u ms delivered, %u ms from track open (including grant wait)\n",
            report.prepared_ms,report.batch_ms,report.batch_send_ms);
    assert(report.batch_ms==BATCH*20 && report.track_ms>=0 && report.events_ms>=0);
    assert(call.encoded>0 && call.encoded==call.released);
    assert(report.prepared_ms<=BATCH*20 && report.ice_ms>=0);
    assert(report.offer_ms>=0 && report.exchange_ms>=0 && report.first_packet_ms>=report.track_ms);
    assert(report.mic_peak==3000 && report.mic_rms>0 && report.stalls);
    assert(report.first_packet_ms>=0 && report.first_play_ms>report.first_packet_ms);
    close(reports[0]);
    close(reports[1]);
    // The resampler keeps a small tail for the next packet. Count each
    // of the five media packets separately from underrun protection.
    uint64_t speech = call.bus.frames_written-report.padded_ms*48;
    assert(speech>=5*960-4 && speech<=5*960);
    assert(test.bytes>=speech*4 && test.bytes<=sizeof(test.audio));
    if (!report.padded_ms) assert(test.bytes==call.bus.frames_written*4);
    close(test.sink);
    assert(!unlink(fifo));
    int peak = 0;
    for (auto sample : test.audio) if (sample>peak) peak = sample;
    assert(peak>1000);
    puts("agentd WebRTC loopback: speaker warmup, blocked FIFO, Opus RTP, standby and 48 kHz playback passed");
    fflush(stdout);
    _exit(0);
}
