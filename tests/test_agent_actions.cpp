#include "agent_actions.h"
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

using namespace live;

static std::string scenario, selected;
static const char permissions[] = "timers.read,timers.write,alarms.write,radio.write,lights.write";

static void save(const char *path, const char *value)
{
    FILE *file = fopen(path,"w");
    assert(file && !fchmod(fileno(file),0600));
    assert(fputs(value,file)>=0 && !fclose(file));
}

// Fixed Decisions replies, selected by the test. Exercise the production
// snapshot, argument validation, correction gate and confirmation path.
bool live::post(Task &task, Endpoint api, const char *body, char *out, size_t capacity)
{
    assert(api==Endpoint::Decisions && !strstr(body,"fixture-token") &&
           !strstr(body,"light.desk") && !strstr(body,"earlier command"));
    json_span input[2], questions[20];
    size_t count;
    assert(Value(body).get("input").array(input,count) && count==1);
    assert(Value(input[0]).get("role").is("user"));
    assert(Value(input[0]).get("content").is(task.request.text));
    if (scenario=="negated_ack") {
        assert(!strcmp(task.request.text,"Don't start a timer for fifteen minutes."));
        return false; // No action decision for the negated request.
    }
    assert(Value(body).get("questions").array(questions,count) && count);
    std::string result = "{\"answers\":[";
    for (size_t i=0;i<count;++i) {
        Value q(questions[i]);
        char key[40];
        assert(q.get("name").string(key));
        std::string name(key);
        if (i) result += ",";
        result += "{\"name\":\""+name+"\",";
        if (q.get("type").is("choice")) {
            std::string value;
            if (name=="amount") {
                value = strstr(task.request.text,"fifteen") ? "15" : "10";
                if (scenario=="invalid_amount") value = "0";
                if (scenario=="fraction") value = "1.5";
                if (scenario=="unlisted") value = "121";
            } else if (name=="units") value = scenario=="units" ? "multiple" : "minutes";
            else if (name=="hour") value = "19";
            else if (name=="minute") value = "30";
            else if (name=="light") value = scenario=="unlisted_light" ? "porch" : "desk lamp";
            else assert(false);
            result += "\"type\":\"choice\",\"choice\":\""+value+"\",\"confidence\":";
            result += scenario=="unsure" ? "0.42}" : "1}";
        } else {
            assert(q.get("type").is("predicate"));
            bool yes = name=="change" || name==selected || name=="explicit" || name=="duration" ||
                       name=="clear" || name=="tomorrow" || name==scenario;
            if ((scenario=="conflict" || scenario=="early_ack" || scenario=="marker_first" ||
                 scenario=="missing_prefix") && name=="change") yes = false;
            if (scenario=="wrong_action" && name=="explicit") {
                assert(strstr(body,"pause the current radio stream"));
                yes = false;
            }
            if (scenario=="ambiguous" && name=="start_alarm") yes = true;
            if (scenario=="conflicting_radio" && name=="stop_radio") yes = true;
            result += "\"type\":\"predicate\",\"probability\":";
            result += yes ? "0.99}" : "0.01}";
        }
    }
    result += "]}";
    assert(result.size()<capacity);
    strcpy(out,result.c_str());
    return true;
}

struct Call {
    Delegate d;
    int events[128]{}, count = 0;
    char result[1024]{};
    int at = 0;
    Call() {
        d.init("./actions",this,[](void *p,Signal signal,int) {
            ++static_cast<Call *>(p)->events[(int)signal];
        },[](void *p,const char *message) {
            auto self = static_cast<Call *>(p);
            assert(Value(message).get("content").string(self->result));
            ++self->count;
            return true;
        });
    }
    int saw(Signal signal) const { return events[(int)signal]; }
    void say(const char *text, int start, int end, char role='U', int received=0) {
        Delta part;
        part.role = role;
        part.start_ms = start;
        part.end_ms = end;
        strcpy(part.text,text);
        d.ingest("{}",Signal::None,part,received ? received : end);
    }
    void request(const char *id, int offset, int received=0) {
        char event[256];
        snprintf(event,sizeof(event),R"({"type":"session.delegation.created","offset_ms":%d,"delegation":{"id":"%s","type":"delegation","target":"client"}})",offset,id);
        at = received ? received : offset;
        d.ingest(event,Signal::Delegation,{},at);
    }
    void drain(Signal until=Signal::None) {
        for (int i=0;i<900 && d.busy() && !saw(until);++i) {
            d.advance(at+=20);
            poll(nullptr,0,2);
        }
        if (until==Signal::None) assert(!d.busy());
        else assert(saw(until));
    }
};

// This executable is also the Home Assistant HTTP fixture. The only
// endpoints it accepts are the configured test light and its two services.
static int home_provider(int argc, char **argv)
{
    assert(argc==6 && !strcmp(argv[2],"--config"));
    FILE *pipe = fopen(argv[3],"r");
    char cfg[4096]{}, body[512]{};
    assert(pipe && fread(cfg,1,sizeof(cfg)-1,pipe)>0);
    fclose(pipe);
    size_t n = fread(body,1,sizeof(body)-1,stdin);
    assert(strstr(cfg,"Authorization: Bearer fixture-token") && strstr(cfg,"max-time = 1.800"));
    const char *base = "https://ha.example:8123/api/";
    assert(strstr(cfg,base));
    if (strstr(cfg,"request = \"GET\"")) {
        assert(n==0 && strstr(cfg,"/api/states/light.desk\""));
        const char *state = access("lamp",F_OK) ? "off" : "on";
        const char *id = access("wrong-id",F_OK) ? "light.desk" : "light.other";
        printf("{\"entity_id\":\"%s\",\"state\":\"%s\"}\n",id,state);
    } else {
        assert(strstr(cfg,"request = \"POST\"") && !strcmp(body,R"({"entity_id":"light.desk"})"));
        if (strstr(cfg,"/api/services/light/turn_on\"")) {
            assert(access("lamp",F_OK));
            save("lamp","on");
        } else {
            assert(strstr(cfg,"/api/services/light/turn_off\""));
            assert(!unlink("lamp"));
        }
        puts("[]");
    }
    puts("__LE_HTTP_STATUS__:200");
    return 0;
}

static void home_policy()
{
    Home home;
    const char *good = R"({"origin":"https://ha.example:8123","lights":[{"alias":"desk lamp","entity":"light.desk"}]})";
    save(LE_AGENT_HOME_TOKEN,"fixture-token");
    for (auto *bad : {
        R"({"origin":"http://ha.example","lights":[{"alias":"lamp","entity":"light.desk"}]})",
        R"({"origin":"https://user@ha.example","lights":[{"alias":"lamp","entity":"light.desk"}]})",
        R"({"origin":"https://ha.example:8123/other","lights":[{"alias":"lamp","entity":"light.desk"}]})",
        R"({"origin":"https://ha.example:70000","lights":[{"alias":"lamp","entity":"light.desk"}]})",
        R"({"origin":"https://ha.example","lights":[{"alias":"lamp","entity":"light.all"}]})",
        R"({"origin":"https://ha.example","lights":[{"alias":"lamp","entity":"switch.desk"}]})",
        R"({"origin":"https://ha.example","lights":[{"alias":"lamp","entity":"light.x"},{"alias":"Lamp","entity":"light.y"}]})"}) {
        save(LE_AGENT_HOME,bad);
        assert(!load_home(home) && !permits(Tool::LightOn) && permits(Tool::StartTimer));
    }
    save(LE_AGENT_HOME,good);
    assert(!chmod(LE_AGENT_HOME_TOKEN,0644) && !permits(Tool::LightOn));
    assert(!chmod(LE_AGENT_HOME_TOKEN,0600) && permits(Tool::LightOn));
    assert(load_home(home) && home.count==1);
    Task task;
    task.curl = "./actions";
    Action action;
    action.tool = Tool::LightOn;
    action.target = home.lights[0];
    strcpy(action.origin,home.origin);
    bool on;
    save("wrong-id","1");
    assert(!light_state(task,action,on) && !unlink("wrong-id"));
    strcpy(action.origin,"https://changed.example");
    assert(!light_state(task,action,on));
}

int main(int argc, char **argv)
{
    signal(SIGPIPE,SIG_IGN);
    alarm(8);
    if (argc>1 && !strcmp(argv[1],"--disable")) return home_provider(argc,argv);
    assert(argc==4);
    scenario = argv[1];
    selected = argv[2];
    save(LE_AGENT_TOOLS,permissions);
    assert(!setenv("LE_AGENT_CALL","12-23-34",1));
    assert(!setenv("LE_AGENT_TIMER","test.sock",1) && !setenv("LE_AGENT_RADIO","test.sock",1));
    if (scenario=="home_policy") { home_policy(); return 0; }
    Call call;
    call.say("earlier command",0,100);
    call.say("an ordinary reply",100,200,'A');
    if (scenario=="stale_turn" || scenario=="stale_clock") {
        // A delegation may arrive before its transcript. Never reuse a
        // previous spoken request when the new caller audio never arrives.
        if (scenario=="stale_clock") call.say("Start a timer for fifteen minutes.",300,500);
        call.request(argv[3],scenario=="stale_clock" ? 4500 : 800);
        call.drain();
        assert(!call.saw(Signal::Deciding) && !call.saw(Signal::Recorded) &&
               !call.saw(Signal::Dispatched) && call.saw(Signal::Rejected)==1);
        return 0;
    } else if (scenario=="overlapping_turns") {
        // The preceding unconsumed command and a caller interrupting the
        // reply to it must not be combined into an action.
        call.say("Start a timer for fifteen minutes.",150,350,'U',400);
        call.request(argv[3],500);
        call.drain();
        assert(!call.saw(Signal::Deciding) && call.saw(Signal::Rejected)==1);
        return 0;
    } else if (scenario=="missing_ack" || scenario=="negated_ack" ||
               scenario=="stale_ack" || scenario=="untimed_ack" || scenario=="delayed_suffix") {
        // The assistant's early words can arrive in between two contiguous
        // blocks of caller speech. Neither arrival order nor a network stall
        // may promote the second block to an independent command.
        if (scenario=="untimed_ack") call.say("",-1,-1,'U',500);
        else call.say(scenario=="negated_ack" ? "Don't " : "",300,500);
        if (scenario=="stale_ack" || scenario=="untimed_ack") call.say("old reply",100,200,'A',650);
        else if (scenario!="delayed_suffix") call.say("Let me",500,700,'A');
        int arrival = scenario=="delayed_suffix" ? 4500 : 750;
        call.say("start a timer for fifteen minutes.",500,700,'U',arrival);
        call.request(argv[3],800,arrival+50);
        call.drain();
        if (scenario=="negated_ack")
            assert(call.saw(Signal::Deciding)==1 && call.saw(Signal::Undecided)==1);
        else assert(!call.saw(Signal::Deciding) && call.saw(Signal::Rejected)==1);
        assert(!call.saw(Signal::Recorded) && !call.saw(Signal::Dispatched));
        return 0;
    } else if (scenario=="missing_prefix") {
        // The missing part could be "don't". A later fragment from the
        // same turn must not become an independent command.
        call.say("",300,500);
        call.say("start a timer for fifteen minutes.",500,700);
        call.request("partial",800);
        call.drain();
        assert(!call.saw(Signal::Deciding) && !call.saw(Signal::Recorded) &&
               !call.saw(Signal::Dispatched) && call.saw(Signal::Rejected)==1);
        call.say("Please repeat that.",1400,1600,'A');
        call.say("How many timers are running?",1800,2300);
        call.request(argv[3],2400);
    } else if (scenario=="marker_first") {
        call.request(argv[3],800);
        call.d.advance(1250);
        call.say("How many timers are running?",300,600,'U',1300);
    } else if (scenario=="early_ack") {
        // Observed Live order: output begins at the last caller block's
        // end, then the client delegation arrives a second later.
        call.say("How many timers are running?",800,3600);
        call.say("Let me",3600,3800,'A');
        call.say(" check.",3800,4200,'A');
        call.request(argv[3],4600);
    } else if (scenario=="corrected") {
        call.say("Start a timer for ten minutes.",300,500);
        call.request("earlier",600);
        call.drain(Signal::Waiting);
        call.say(" No make that fifteen.",900,1100);
        call.request(argv[3],1200);
    } else {
        call.say(scenario=="different" ? "Start a timer for ten." : "Use fifteen.",300,500);
        call.request(argv[3],600);
    }
    if (scenario=="revoke" || scenario=="abort") {
        call.drain(Signal::Waiting);
        if (scenario=="revoke") save(LE_AGENT_TOOLS,"timers.read");
        else call.d.cancel();
    } else if (scenario=="preflight" || scenario=="reassigned") {
        call.drain(Signal::Waiting);
        // Grant preflight. Withhold the second drain until the journal
        // has been written, then cancel while the worker is waiting.
        auto size = []() {
            struct stat st{};
            return stat(LE_AGENT_OPERATIONS,&st) ? 0 : st.st_size;
        };
        auto before = size();
        call.d.advance(2800);
        for (int i=0;i<300 && size()==before;++i) poll(nullptr,0,2);
        assert(size()>before);
        if (scenario=="reassigned")
            save(LE_AGENT_HOME,R"({"origin":"https://ha.example:8123","lights":[{"alias":"desk lamp","entity":"light.office"}]})");
        else call.d.cancel();
    } else if (scenario=="late") {
        call.drain(Signal::Dispatched);
        call.say(" No start a timer for ten instead.",2000,2300);
        call.request("replacement",2500);
    } else if (scenario=="out_of_range") {
        call.say(" another utterance",550,1500);
    }
    call.drain();
    using S = Signal;
    auto count = [&](S signal) { return call.saw(signal); };
    if (scenario=="early_ack" || scenario=="marker_first" || scenario=="missing_prefix") {
        assert(count(S::ReadTimers)==1 && count(S::Verified)==1 &&
               call.count==(scenario=="missing_prefix" ? 2 : 1));
        assert(!count(S::Dispatched) && strstr(call.result,"zero timers"));
    } else if (scenario=="corrected") {
        assert(count(S::Superseded)==1 && count(S::Dispatched)==1 && count(S::Recorded)==1);
        assert(count(S::Reconciled)==1 && call.count==1 && strstr(call.result,"900 seconds"));
        call.request(argv[3],1900);
        assert(!call.d.busy() && count(S::Duplicate)==1);
    } else if (scenario=="replay") {
        assert(!count(S::Dispatched) && count(S::Replay) && count(S::Reconciled));
    } else if (scenario=="changed") {
        assert(!count(S::Dispatched) && count(S::Replay) && count(S::Uncertain));
    } else if (scenario=="different" || scenario=="broken") {
        assert(!count(S::Dispatched) && count(S::Uncertain) && !count(S::Verified));
    } else if (scenario=="mismatch") {
        assert(count(S::Dispatched)==1 && count(S::Uncertain) && !count(S::Verified));
    } else if (scenario=="late") {
        assert(count(S::Dispatched)==1 && count(S::Superseded)==1 && count(S::Denied)==1);
        assert(call.count==1 && strstr(call.result,"already been sent"));
        call.say("Start a timer for ten minutes.",3600,3900);
        call.request("third_attempt",4100);
        call.drain();
        assert(call.count==2 && count(S::Dispatched)==1 && count(S::Denied)==2);
    } else if (scenario=="ok" || scenario=="already") {
        assert(count(S::Verified)==1 && count(S::Dispatched)==(scenario=="ok"));
    } else if (scenario=="deny" || scenario=="revoke" || scenario=="reassigned") {
        assert(!count(S::Dispatched) && count(S::Denied));
    } else if (scenario=="abort" || scenario=="out_of_range" || scenario=="preflight") {
        assert(!count(S::Dispatched) && !call.count && count(S::Superseded));
    } else if (scenario=="conflict" || scenario=="ambiguous" || scenario=="conflicting_radio") {
        assert(!count(S::Dispatched) && count(S::Undecided));
    } else {
        assert(!count(S::Dispatched) && count(S::BadArguments));
    }
    return 0;
}
