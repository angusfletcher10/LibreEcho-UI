#include "agent_tools.h"
#include <assert.h>
#include <fcntl.h>
#include <initializer_list>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace live;
static const char *choice = "timers", *confidence = "0.98";
static bool revoke_after_choice, reject_lookup;
static const char *alternative;
static int decisions;
static void policy(const char *line)
{
    FILE *f = fopen(LE_AGENT_TOOLS,"w");
    assert(f && !fchmod(fileno(f),0600));
    assert(fputs(line,f)>=0);
    fclose(f);
}

bool live::post(Task &, Endpoint endpoint, const char *body, char *reply, size_t capacity)
{
    assert(endpoint==Endpoint::Decisions);
    assert(json_valid_object(body,strlen(body)) && !strstr(body,"private-label"));
    assert(Value(body).get("model").is("gpt-6-luna"));
    assert(strstr(body,"How many timers") && !strstr(body,"\"name\":\"radio\""));
    ++decisions;
    if (strstr(body,"\"name\":\"lookup\"")) {
        assert(strstr(body,"countdown timers") && !strstr(body,"start_timer"));
        int n = snprintf(reply,capacity,
            R"({"answers":[{"type":"predicate","name":"lookup","probability":0.98},{"type":"predicate","name":"other","probability":%s}]})",
            reject_lookup ? "0.98" : "0.01");
        return n>=0 && (size_t)n<capacity;
    }
    if (alternative) {
        int n = snprintf(reply,capacity,
            R"({"answers":[{"type":"predicate","name":"change","probability":0.01},{"type":"predicate","name":"timers","probability":%s},{"type":"predicate","name":"alarms","probability":%s}]})",
            confidence,alternative);
        return n>=0 && (size_t)n<capacity;
    }
    if (revoke_after_choice) policy("alarms.read");
    int n = snprintf(reply,capacity,
        R"({"answers":[{"type":"predicate","name":"change","probability":0.01},{"type":"predicate","name":"%s","probability":%s}]})",
        choice,confidence);
    return n>=0 && (size_t)n<capacity;
}

static int listener()
{
    int fd = socket(AF_UNIX,SOCK_STREAM,0);
    assert(fd>=0);
    sockaddr_un name{};
    name.sun_family = AF_UNIX;
    strcpy(name.sun_path,"owner.sock");
    assert(!bind(fd,(sockaddr *)&name,sizeof(name)) && !listen(fd,8));
    for (auto *key : {"LE_AGENT_TIMER","LE_AGENT_RADIO","LE_AGENT_AUDIO"})
        assert(!setenv(key,name.sun_path,1));
    return fd;
}

static void service(int fd, const char *cmd, const char *kind, const char *json)
{
    int peer = accept(fd,nullptr,nullptr);
    assert(peer>=0);
    char buf[2048]{};
    size_t n = 0;
    while (!n || buf[n-1]!='\n') {
        assert(n<sizeof(buf)-1 && read(peer,buf+n,1)==1);
        ++n;
    }
    Value msg(buf);
    assert(msg.get("cmd").is(cmd));
    if (kind) assert(msg.get("args").get("kind").is(kind));
    if (json) {
        int bytes = snprintf(buf,sizeof(buf),"{\"v\":1,\"id\":1,\"ok\":true,\"data\":%s}\n",json);
        assert(bytes>0 && (size_t)bytes<sizeof(buf) && write(peer,buf,(size_t)bytes)==bytes);
    }
    close(peer);
}

static void run(Task &task)
{
    task.posted = 0;
    task.answer[0] = 0;
    task.run();
    assert(!strstr(task.answer,"private-label"));
}

int main()
{
    alarm(10);
    int fd = listener();
    char prompt[4096];
    assert(!permits(Tool::Timers) && capabilities(prompt,sizeof(prompt)));
    assert(!strstr(prompt,"timer count"));
    for (auto *bad : {"timers.read,","timers.read,timers.read","timers.read,all","timers.read\nx"})
    {
        policy(bad);
        assert(!permits(Tool::Timers));
    }
    policy("timers.read,alarms.read,volume.read,radio.read");
    assert(!chmod(LE_AGENT_TOOLS,0644) && !permits(Tool::Timers));
    assert(!chmod(LE_AGENT_TOOLS,0600) && permits(Tool::Timers));
    assert(request_body("v=0\r\n",prompt,sizeof(prompt)));
    assert(json_valid_object(prompt,strlen(prompt)) && strstr(prompt,"timer count"));
    pid_t pid = fork();
    assert(pid>=0);
    if (!pid) {
        alarm(6);
        service(fd,"next","alarm",R"({"count":0,"id":0,"seconds_remaining":0})");
        service(fd,"status",nullptr,R"({"playing":false,"paused":true,"url":"private-label"})");
        service(fd,"status",nullptr,R"({"volume":45,"reply_volume":30})");
        service(fd,"status",nullptr,R"({"volume":101})");
        service(fd,"status",nullptr,R"({"playing":true,"paused":true})");
        service(fd,"next","countdown",R"({"pending":4,"next_seconds":83})");
        service(fd,"next","countdown",R"({"count":1,"id":0,"seconds_remaining":50})");
        service(fd,"next","countdown",R"({"count":0,"id":1,"seconds_remaining":90})");
        service(fd,"next","countdown",R"({"count":2,"id":1,"seconds_remaining":88,"label":"private-label"})");
        service(fd,"next","countdown",nullptr);
        _exit(0);
    }
    char text[MAX_REPLY];
    assert(read_tool(Tool::Alarms,text) && !strcmp(text,"You have zero alarms set."));
    assert(read_tool(Tool::Radio,text) && !strcmp(text,"Radio is paused."));
    assert(read_tool(Tool::Volume,text) && !strcmp(text,"The speaker volume is 45 percent."));
    assert(!read_tool(Tool::Volume,text));
    assert(!read_tool(Tool::Radio,text));
    for (int i=0;i<3;++i) assert(!read_tool(Tool::Timers,text));

    Task task;
    Delta question;
    question.role = 'U';
    question.start_ms = 100;
    question.end_ms = 700;
    strcpy(question.text,"How many timers are running?");
    task.history.append(question);
    task.request = task.history.turns[0];
    policy("timers.read");
    run(task);
    assert(decisions==1 && !strcmp(task.answer,"You have 2 timers running. The next timer has 88 seconds left."));
    assert(task.posted==4 && task.changes[0]==Signal::Deciding && task.changes[2]==Signal::ReadTimers &&
           task.changes[3]==Signal::Verified);
    run(task);
    assert(task.changes[3]==Signal::Unavailable && !strstr(task.answer,"0"));
    int status;
    assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
    for (auto *value : {"0.45","1.1","\"1.0\"","null","false"}) {
        confidence = value;
        run(task);
        assert(task.posted==2 && task.changes[1]==Signal::Undecided);
    }
    confidence = "1";
    for (auto *value : {"alarm","radio","arbitrary_command"}) {
        choice = value;
        run(task);
        assert(task.posted==2 && task.changes[1]==Signal::Undecided);
    }
    // Replay two borderline scores from silent calls. Only an independent
    // positive confirmation can authorise this specific read.
    policy("timers.read,alarms.read");
    choice = "timers";
    confidence = "0.95";
    alternative = "0.58";
    Tool selected = Tool::Unsupported;
    int start = decisions;
    assert(choose_tool(task,selected) && selected==Tool::Timers && decisions==start+2);
    assert(task.changes[task.posted-1]==Signal::ConfirmLookup);
    reject_lookup = true;
    assert(!choose_tool(task,selected));
    reject_lookup = false;
    alternative = "0.97";
    start = decisions;
    assert(!choose_tool(task,selected) && decisions==start+1);
    alternative = nullptr;
    policy("timers.read");
    confidence = "0.74";
    assert(choose_tool(task,selected) && selected==Tool::Timers);
    confidence = "1";
    revoke_after_choice = true;
    run(task);
    assert(task.changes[2]==Signal::Denied);
    pollfd extra{fd,POLLIN,0};
    assert(!poll(&extra,1,10));
    close(fd);
    assert(!unlink("owner.sock") && !unlink(LE_AGENT_TOOLS));
    puts("agentd transcript decisions, allowlist, owner validation and revoked access: ok");
}
