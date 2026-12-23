#include "agent_delegate.h"
#include "agent_fields.h"
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace live;

static const char result[] = R"({"status":"completed","output":[{"type":"reasoning"},{"type":"message","role":"assistant","content":[{"type":"output_text","text":"First\n"},{"type":"output_text","text":"\"Second\""}]}]})";

// The configured curl executable. Never contacts the network.
static int provider(int argc, char **argv)
{
    assert(argc==6 && !strcmp(argv[2],"--config"));
    FILE *pipe = fopen(argv[3],"r");
    assert(pipe);
    char config[2048]{}, body[16384]{};
    assert(fread(config,1,sizeof(config)-1,pipe)>0);
    fclose(pipe);
    assert(strstr(config,"Authorization: Bearer test-delegate"));
    assert(strstr(config,"https://api.openai.com/v1/responses"));
    assert(strstr(config,"max-time = 6.500"));
    size_t n = fread(body,1,sizeof(body)-1,stdin);
    assert(json_valid_object(body,n) && !strstr(body,"test-delegate"));
    assert(!strstr(body,"item_first") && !strstr(body,"item_next") && !strstr(body,"\"tools\""));
    assert(strstr(body,"\"store\":false") && strstr(body,"\"role\":\"user\""));
    if (strstr(body,"broken transport")) {
        fputs(result,stdout);
        putchar(0);
        puts("trailing bytes");
    } else if (strstr(body,"no, revised")) {
        assert(strstr(body,"complex question") && strstr(body,"\"role\":\"assistant\""));
        puts(result);
    } else if (strstr(body,"complex question")) {
        signal(SIGTERM,SIG_IGN);
        close(STDOUT_FILENO);
        int fd = open("waiting",O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0);
        close(fd);
        poll(nullptr,0,4000);
        puts(result);
    } else {
        puts("{\"status\":\"incomplete\",\"output\":[]}");
    }
    puts("__LE_HTTP_STATUS__:200");
    return 0;
}

struct TestCall {
    Delegate d;
    Standby state;
    char message[2048]{};
    int count = 0, events[128]{};
    TestCall() {
        d.init("./delegate",this,[](void *context,Signal code,int) {
            ++static_cast<TestCall *>(context)->events[(int)code];
        },[](void *context,const char *data) {
            auto &self = *static_cast<TestCall *>(context);
            assert(strlen(data)<sizeof(self.message) && json_valid_object(data,strlen(data)));
            strcpy(self.message,data);
            ++self.count;
            return true;
        });
    }
    void ingest(const char *json, int now) {
        Delta delta;
        state.event(json,now,&delta);
        d.ingest(json,state.signal,delta,now);
    }
    void delegate(const char *id, int now) {
        char event[512];
        snprintf(event,sizeof(event),R"({"type":"session.delegation.created","offset_ms":%d,"delegation":{"id":"%s","type":"delegation","target":"client"}})",now,id);
        ingest(event,now);
    }
    void drain(int now) {
        for (int i=0;i<400 && d.busy();++i) {
            d.advance(now);
            poll(nullptr,0,3);
        }
        assert(!d.busy());
    }
    int saw(Signal s) const { return events[(int)s]; }
};

static void parsing()
{
    char answer[MAX_REPLY]{};
    assert(response_text(result,answer) && !strcmp(answer,"First\n\"Second\""));
    assert(!response_text(R"({"status":"completed","output":[{"type":"message","role":"assistant","content":[{"type":"refusal","text":"x"}]}]})",answer));
    assert(!response_text(R"({"status":"completed","output":[{"type":"function_call"}]})",answer));
    assert(!response_text("{\"status\":\"completed\",\"output\":[{\"type\":\"message\","
                          "\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\","
                          "\"text\":\"invalid \x80\"}]}]}",answer));
    assert(!response_text(R"({"status":"incomplete","output":[{"type":"message","role":"assistant","content":[{"type":"output_text","text":"x"}]}]})",answer));
    assert(!response_text(R"({"status":"completed","output":[{"type":"message","role":"assistant","content":[{"type":"output_text","text":"x","text":"y"}]}]})",answer));
    json_span spans[2];
    size_t count = 33;
    assert(!Value("[{},null,2]").array(spans,count) && !count);
    assert(!Value("[true,]").array(spans,count));
    assert(!Value("[]42").array(spans,count));
    assert(Value("[null,\"a,b\"]").array(spans,count) && count==2);
    int i;
    assert(!Value("2.2").integer(i) && !Value("1e3").integer(i));
    Conversation log;
    Delta part;
    part.role = 'U';
    part.start_ms = 1;
    part.end_ms = 4;
    memset(part.text,'x',sizeof(part.text)-1);
    log.append(part);
    log.append(part);
    char text[8192];
    assert(log.messages(text,sizeof(text)));
    log.append(part);
    assert(!log.messages(text,sizeof(text)));
    for (int j=0;j<14;++j) {
        part.role = j%2 ? 'U' : 'A';
        snprintf(part.text,sizeof(part.text),"test %d.",j);
        log.append(part);
    }
    assert(log.count==CONTEXT_LIMIT && log.messages(text,sizeof(text)));
    assert(!strstr(text,"test 0.") && strstr(text,"test 13."));
    assert(!log.messages(text,10));
}

int main(int argc, char **argv)
{
    if (argc>1) return provider(argc,argv);
    alarm(10);
    parsing();
    FILE *file = fopen(LE_AGENT_KEY,"w");
    assert(file && !fchmod(fileno(file),0600));
    fputs("test-delegate",file);
    fclose(file);
    TestCall call;
    call.ingest(R"({"type":"session.input_transcript.delta","delta":"complex question","start_ms":50,"end_ms":120})",150);
    call.ingest(R"({"type":"session.delegation.created","offset_ms":154,"delegation":{"type":"delegation","id":"bad","target":"server"}})",180);
    call.delegate("bad/id",200);
    assert(!call.d.busy() && call.saw(Signal::Rejected)==2);
    call.delegate("item_first",300);
    call.delegate("item_first",309);
    call.d.advance(420);
    assert(call.saw(Signal::Duplicate)==1 && !call.saw(Signal::ModelStarted));
    call.d.advance(700);
    for (int i=0;i<400 && access("waiting",F_OK);++i) poll(nullptr,0,4);
    assert(!access("waiting",F_OK));
    // An acknowledgement doesn't invalidate the request. A correction
    // does, even with a provider that won't return for another four seconds.
    call.ingest(R"({"type":"session.output_transcript.delta","delta":"Checking","start_ms":400,"end_ms":690})",700);
    call.d.advance(705);
    assert(call.d.busy() && !call.saw(Signal::Superseded));
    call.ingest(R"({"type":"session.input_transcript.delta","delta":"no, revised","start_ms":740,"end_ms":850})",900);
    call.delegate("item_next",1000);
    call.drain(1400);
    assert(call.count==1 && call.saw(Signal::Superseded)==1);
    assert(call.saw(Signal::Submitted)==1 && call.saw(Signal::ModelFinished)==1);
    assert(Value(call.message).get("delegation_id").is("item_next"));
    assert(Value(call.message).get("type").is("session.commentary.append"));
    char content[64];
    assert(json_get_text_top_level(call.message,"content",content,sizeof(content))==1);
    assert(!strcmp(content,"First\n\"Second\""));

    call.delegate("item_next",1500);
    call.ingest(R"({"type":"session.input_transcript.delta","delta":"no, revised","start_ms":740,"end_ms":850})",1510);
    call.delegate("item_replay",1000);
    assert(!call.d.busy() && call.count==1);
    call.ingest(R"({"type":"session.input_transcript.delta","delta":"again","start_ms":1700,"end_ms":1790})",1810);
    call.delegate("item_hangup",2000);
    call.ingest(R"({"type":"session.paused"})",2020);
    call.drain(2600);
    assert(call.count==1);
    assert(!unlink("waiting"));
    TestCall reverse;
    reverse.ingest(R"({"type":"session.input_transcript.delta","delta":"complex question","start_ms":50,"end_ms":120})",150);
    reverse.delegate("item_first",300);
    reverse.d.advance(700);
    for (int i=0;i<400 && access("waiting",F_OK);++i) poll(nullptr,0,4);
    assert(!access("waiting",F_OK));
    reverse.ingest(R"({"type":"session.output_transcript.delta","delta":"Checking","start_ms":400,"end_ms":690})",700);
    reverse.delegate("item_next",900);
    reverse.d.advance(1240);
    reverse.ingest(R"({"type":"session.input_transcript.delta","delta":"no, revised","start_ms":740,"end_ms":850})",1250);
    reverse.drain(1680);
    assert(reverse.saw(Signal::Superseded)==1 && reverse.count==1);
    assert(Value(reverse.message).get("delegation_id").is("item_next"));
    reverse.ingest(R"({"type":"session.commentary.appended","client_event_id":"answer_1"})",1700);
    assert(!reverse.saw(Signal::Acknowledged));
    reverse.ingest(R"({"type":"session.commentary.appended","client_event_id":"answer_2"})",1800);
    assert(reverse.saw(Signal::Acknowledged)==1);

    TestCall changed;
    changed.ingest(R"({"type":"session.input_transcript.delta","delta":"complex question","start_ms":0,"end_ms":200})",200);
    changed.delegate("item_before",300);
    changed.ingest(R"({"type":"session.input_transcript.delta","delta":"something else","start_ms":900,"end_ms":1100})",1150);
    changed.drain(1700);
    assert(!changed.count && changed.saw(Signal::Superseded)==1 && !changed.saw(Signal::ModelStarted));
    changed.delegate("item_later",1750);
    changed.ingest(R"({"type":"session.input_transcript.delta","delta":"complex question","start_ms":0,"end_ms":200})",1850);
    assert(!changed.d.busy() && !changed.count);
    TestCall tail;
    tail.ingest(R"({"type":"session.input_transcript.delta","delta":"how many","start_ms":2800,"end_ms":3000})",2769);
    tail.ingest(R"({"type":"session.input_transcript.delta","delta":" timers","start_ms":3200,"end_ms":3400})",3200);
    tail.delegate("item_edge",3200);
    tail.d.advance(3550); // Last words may still arrive before the 400 ms deadline.
    tail.ingest(R"({"type":"session.input_transcript.delta","delta":" now","start_ms":3400,"end_ms":3600})",3560);
    tail.drain(3940);
    assert(tail.count==1 && !tail.saw(Signal::Rejected) && tail.saw(Signal::ModelStarted)==1 &&
           !tail.saw(Signal::Superseded));
    TestCall malformed;
    malformed.ingest(R"({"type":"session.input_transcript.delta","delta":"yes","start_ms":0,"end_ms":100})",100);
    malformed.delegate("item_bad",300);
    malformed.ingest(R"({"type":"session.input_transcript.delta","delta":"yes","\u0064elta":"no","start_ms":100,"end_ms":200})",330);
    assert(!malformed.d.busy() && !malformed.count);

    TestCall missing;
    missing.delegate("item_missing",200);
    missing.drain(1800);
    assert(missing.count==1 && missing.saw(Signal::Rejected)==1 && !missing.saw(Signal::ModelStarted));
    TestCall broken;
    broken.delegate("item_early",300);
    broken.ingest(R"({"type":"session.input_transcript.delta","delta":"unknown","start_ms":10,"end_ms":240})",350);
    broken.drain(750);
    assert(broken.count==1 && broken.saw(Signal::ModelFailed)==1);
    TestCall invalid;
    invalid.ingest(R"({"type":"session.input_transcript.delta","delta":"broken transport","start_ms":0,"end_ms":100})",100);
    invalid.delegate("item_invalid",200);
    invalid.drain(800);
    assert(invalid.count==1 && invalid.saw(Signal::ModelFailed)==1 &&
           !invalid.saw(Signal::ModelFinished));
    assert(!unlink(LE_AGENT_KEY));
    puts("agentd corrected, interrupted, repeated and late delegations: ok");
}
