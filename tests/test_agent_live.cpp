#include "agent_live.h"
#include "agent_reply.h"
extern "C" {
#include "json.h"
}
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace live;
// Run this binary as the configured curl executable, using only test data.
static int mock_curl(int argc, char **argv)
{
    assert(argc==6 && !strcmp(argv[1],"--disable") && !strcmp(argv[2],"--config"));
    assert(!strcmp(argv[4],"--data-binary") && !strcmp(argv[5],"@-"));
    for (int i=0;i<argc;i++) assert(!strstr(argv[i],"private-fixture"));
    FILE *pipe = fopen(argv[3],"r");
    assert(pipe);
    char config[2048]{}, body[16384]{}, offer[SDP_SIZE];
    assert(fread(config,1,sizeof(config)-1,pipe)>0);
    fclose(pipe);
    assert(strstr(config,"url = \"https://api.openai.com/v1/live/sessions\""));
    assert(strstr(config,"Authorization: Bearer private-fixture"));
    if (!strcmp(getenv("LE_AGENT_CA_BUNDLE"),"capath:/test/roots")) {
        assert(strstr(config,"capath = \"/test/roots\"") && !strstr(config,"cacert = "));
    } else assert(strstr(config,"cacert = \"test-ca.pem\"") && !strstr(config,"capath = "));
    assert(!strstr(config,"insecure") && strstr(config,"tlsv1.2"));
    assert(strstr(config,"max-time = 4.500\n"));
    assert(strstr(config,"proto = \"=https\""));
    size_t n = fread(body,1,sizeof(body)-1,stdin);
    assert(json_valid_object(body,n) && !strstr(body,"private-fixture"));
    assert(json_get_text(body,"sdp",offer,sizeof(offer))==1);
    puts("{\"transport\":{\"type\":\"webrtc\",\"sdp\":\"v=0\\r\\na=answer\\r\\n\"}}");
    puts(strstr(offer,"reject") ? "__LE_HTTP_STATUS__:401" : "__LE_HTTP_STATUS__:201");
    return 0;
}

static void reply_dynamics()
{
    ReplyDynamics reply;
    int16_t pcm[960]{};
    reply.process(pcm,960);
    for (auto s : pcm) assert(!s);
    auto tone = [&](int hz,int amplitude) {
        double energy = 0;
        for (int block=0;block<30;++block) {
            for (int i=0;i<960;++i)
                pcm[i] = (int16_t)(amplitude*std::sin(6.28318530718*hz*(block*960+i)/48000));
            reply.process(pcm,960);
            for (auto s : pcm) {
                assert(std::abs((int)s)<=26000);
                if (block>=25) energy += (double)s*s;
            }
        }
        return std::sqrt(2*energy/(5*960))/amplitude;
    };
    assert(tone(50,3000)<0.3);
    assert(tone(1000,3000)>1.95);
    double loud = tone(1000,20000);
    assert(loud>1.2 && loud<1.32);
    assert(tone(1000,3000)>1.95); // fully recovers after loud speech
    // Abrupt peaks on either side of a short packet boundary.
    for (int i=0;i<960;++i) pcm[i] = i%2 ? INT16_MAX : INT16_MIN;
    reply.process(pcm,1);
    reply.process(pcm+1,959);
    for (auto s : pcm) assert(std::abs((int)s)<=26000);
    memset(pcm,0,sizeof(pcm));
    reply.process(pcm,960);
    for (int i=900;i<960;++i) assert(!pcm[i]);
}

int main(int argc, char **argv)
{
    if (argc>1) return mock_curl(argc,argv);
    reply_dynamics();
    alarm(10);
    const char *offer = "v=0\r\na=sendrecv\r\n";
    char request[2048], sdp[SDP_SIZE];
    assert(!request_body(offer,request,16));
    assert(request_body(offer,request,sizeof(request)));
    assert(json_valid_object(request,strlen(request)));
    assert(json_get_text(request,"sdp",sdp,sizeof(sdp))==1 && !strcmp(sdp,offer));
    assert(strstr(request,"\"idle_timeout_s\":20") && strstr(request,"\"type\":\"speech\""));
    assert(strstr(request,"\"delegation\":{\"type\":\"client\"") && !strstr(request,"\"tools\""));
    assert(strstr(request,"\"allowed_client_events\":[\"session.commentary.append\"]"));
    assert(strstr(request,"session.delegation.created"));
    assert(strstr(request,"session.input_transcript.delta"));
    assert(strstr(request,"session.output_transcript.delta"));
    auto parse = [&](const char *body) { return read_answer(body,strlen(body),sdp); };
    assert(parse("{\"session\":{\"id\":\"test\"},\"transport\":{\"type\":\"webrtc\","
                 "\"sdp\":\"v=0\\r\\na=sendrecv\\r\\n\"}}"));
    assert(!strcmp(sdp,offer));
    assert(!parse("{\"sdp\":\"v=0\\r\\n\"}"));
    assert(!parse("{\"transport\":{\"sdp\":\"v=0\\r\\n\",\"sdp\":\"bad\"}}"));
    assert(!parse("{\"error\":{\"message\":\"unauthorized\"}}"));

    FILE *keyfile = fopen(LE_AGENT_KEY,"w");
    assert(keyfile && !fchmod(fileno(keyfile),0600));
    fputs("private-fixture\n",keyfile);
    fclose(keyfile);
    assert(!setenv("LE_AGENT_CA_BUNDLE","test-ca.pem",1));
    assert(exchange("./check",offer,sdp));
    assert(!strcmp(sdp,"v=0\r\na=answer\r\n"));
    assert(!exchange("./check","v=0\r\na=reject\r\n",sdp));
    assert(!setenv("LE_AGENT_CA_BUNDLE","capath:/test/roots",1));
    assert(exchange("./check",offer,sdp));
    assert(!setenv("LE_AGENT_CA_BUNDLE","capath:/test/roots:/elsewhere",1));
    assert(!exchange("./check",offer,sdp));
    assert(!unlink(LE_AGENT_KEY));

    Standby state{};
    state.first_deadline = 20000;
    assert(state.event("{\"type\":\"session.started\"}",50) && state.started);
    assert(!state.expired(19999,0) && state.expired(20000,0));
    assert(state.event("{\"type\":\"session.resumed\"}",4000));
    assert(!state.expired(45000,0));
    assert(state.event("{\"type\":\"session.paused\"}",46000));
    assert(!state.expired(46400,47000));
    assert(state.event("{\"type\":\"session.resumed\"}",46500));
    assert(!state.expired(68000,47000));
    assert(state.event("{\"type\":\"session.paused\"}",69000));
    assert(!state.expired(69299,47000) && state.expired(69300,47000));
    assert(!state.event("{\"type\":\"error\"}",70000));
    assert(!state.event("{\"type\":\"session.closed\"}",70000));

    Standby conversation{};
    conversation.first_deadline = 20000;
    assert(conversation.event("{\"type\":\"session.started\"}",10));
    assert(conversation.event("{\"type\":\"session.input_transcript.delta\"}",3000));
    assert(!conversation.expired(21000,0));
    assert(conversation.event("{\"type\":\"session.paused\"}",24000));
    assert(conversation.event("{\"type\":\"session.output_transcript.delta\"}",24200));
    assert(!conversation.expired(44000,0));
    assert(conversation.event("{\"type\":\"session.paused\"}",45000));
    assert(!conversation.expired(46499,46500) && conversation.expired(46500,46520));

    Delta delta;
    assert(conversation.event(R"({"type":"session.input_transcript.delta","start_ms":120,)"
        R"("end_ms":320,"nested":{"delta":"ignore"},"delta":"  hi\n\u2603 \ud83d\udcac"})",
        47000,&delta));
    assert(delta.role=='U' && delta.start_ms==120 && delta.end_ms==320);
    assert(!strcmp(delta.text,"  hi\n☃ 💬"));
    assert(conversation.event(R"({"type":"session.resumed","delta":"not speech"})",47001,&delta));
    assert(!delta.role && !delta.text[0]);
    assert(conversation.event(R"({"type":"session.output_transcript.delta","delta":" echo",)"
        R"("start_ms":90,"end_ms":8})",47002,&delta));
    assert(delta.role=='A' && !strcmp(delta.text," echo") &&
           delta.start_ms==-1 && delta.end_ms==-1);
    assert(conversation.event(R"({"type":"session.input_transcript.delta","obj":{"delta":"no"}})",
                              47003,&delta));
    assert(!delta.text[0]);
    char too_long[1200];
    snprintf(too_long,sizeof(too_long),
             "{\"type\":\"session.output_transcript.delta\",\"delta\":\"%01100d\"}",1);
    assert(conversation.event(too_long,47004,&delta) && !delta.text[0]);
    // Binary Live events can contain invalid UTF-8. Lose only the bad
    // fragment, keeping the speaker notification and the next valid text.
    const char *invalid[] = {"\x80", "\xc0\xaf", "\xe2\x82", "\xed\xa0\x80",
                             "\xf4\x90\x80\x80", "\xf0\x80\x80\x80", "\xc2!"};
    for (const char *bytes : invalid) {
        snprintf(too_long,sizeof(too_long),
                 "{\"type\":\"session.input_transcript.delta\",\"delta\":\"go%s\"}",bytes);
        assert(conversation.event(too_long,47005,&delta));
        assert(delta.role=='U' && !delta.text[0]);
    }
    assert(conversation.event(R"({"type":"session.output_transcript.delta","delta":"é日🎧"})",
                              47006,&delta));
    assert(delta.role=='A' && !strcmp(delta.text,"é日🎧"));

    char path[] = "agent-key-XXXXXX", key[32];
    int fd = mkstemp(path);
    assert(fd>=0 && write(fd,"fixture\n",8)==8);
    assert(read_key(path,key,sizeof(key)) && !strcmp(key,"fixture"));
    assert(!read_key(path,key,4));
    assert(!fchmod(fd,0644) && !read_key(path,key,sizeof(key)));
    assert(!fchmod(fd,0600) && write(fd,"extra",5)==5);
    assert(!read_key(path,key,sizeof(key)));
    close(fd);
    assert(!unlink(path) && !read_key(path,key,sizeof(key)));
    puts("agentd signalling, credential restrictions, first-speech and idle drain: ok");
}
