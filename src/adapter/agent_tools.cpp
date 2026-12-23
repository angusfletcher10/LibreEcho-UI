#define _POSIX_C_SOURCE 200809L
#include "agent_tools.h"
extern "C" {
#include "adapter.h"
#include "llm_provider.h"
#include "timer_schedule.h"
}
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace live {
namespace {
struct Entry {
    Tool tool;
    const char *name, *description, *permission, *capability;
    Signal marker;
};
const Entry registry[] = {
    {Tool::Unsupported,"change","Does the user explicitly ask to change, rather than check, a device setting, playback, timer or alarm?",
        nullptr,nullptr,Signal::None},
    {Tool::Timers,"timers","Is the user asking for the number or status of their current timers, or how much time remains on one?",
        "timers.read","timer count and time left",Signal::ReadTimers},
    {Tool::Alarms,"alarms","Is the user asking about their currently scheduled alarms or when the next alarm will go off?",
        "alarms.read","alarm count and time until the next alarm",Signal::ReadAlarms},
    {Tool::Volume,"volume","Is the user asking what volume the speaker is currently set to?",
        "volume.read","current volume",Signal::ReadVolume},
    {Tool::Radio,"radio","Is the user asking about the current play or pause status of their radio?",
        "radio.read","radio playback status",Signal::ReadRadio},
};

unsigned bit(Tool tool) { return 1u<<(unsigned)tool; }

// A private, comma-delimited allowlist. A missing, malformed or stale
// policy always falls back to conversation and delegated answers only.
unsigned enabled()
{
    char list[512];
    if (!read_key(LE_AGENT_TOOLS,list,sizeof(list))) return 0;
    unsigned mask = 0;
    for (char *p=list;p;) {
        char *end = strchr(p,',');
        if (end) *end++ = 0;
        unsigned match = 0;
        for (const auto &entry : registry)
            if (entry.permission && !strcmp(entry.permission,p)) match |= bit(entry.tool);
        if (!match || (mask&match)) return 0;
        mask |= match;
        p = end;
    }
    return mask;
}

const Entry *entry_for(Tool tool)
{
    for (const auto &entry : registry) if (entry.tool==tool) return &entry;
    return nullptr;
}
} // namespace

bool permits(Tool tool)
{
    return (enabled()&bit(tool))!=0;
}

bool capabilities(char *description, size_t capacity)
{
    unsigned mask = enabled();
    int n = snprintf(description,capacity,"%s",mask ?
        "Always delegate to the backend to check " : "No device access. Do not promise actions.");
    if (n<0 || (size_t)n>=capacity) return false;
    size_t used = (size_t)n;
    bool first = true;
    for (const auto &entry : registry) if (mask&bit(entry.tool)) {
        n = snprintf(description+used,capacity-used,"%s%s",first ? "" : ", ",entry.capability);
        if (n<0 || (size_t)n>=capacity-used) return false;
        used += (size_t)n;
        first = false;
    }
    if (mask) {
        n = snprintf(description+used,capacity-used,". Read only. You cannot perform actions.");
        if (n<0 || (size_t)n>=capacity-used) return false;
    }
    return true;
}

bool probability(Value field, double minimum)
{
    if (!field.s || !field.n || field.n>=48 || field.s[0]<'0' || field.s[0]>'9') return false;
    char buf[48];
    memcpy(buf,field.s,field.n);
    buf[field.n] = 0;
    char *end = nullptr;
    errno = 0;
    double p = strtod(buf,&end);
    return !errno && end==buf+field.n && isfinite(p) && p>=minimum && p<=1;
}

bool choose_tool(Task &task, Tool &tool)
{
    char input[8192], questions[6144], body[LE_LLM_BODY_MAX], reply[LE_LLM_BODY_MAX];
    size_t used = 0;
    unsigned mask = enabled();
    if (!task.history.messages(input,sizeof(input))) return false;
    unsigned expected = 0;
    // A separate fixed question per intent keeps an unavailable capability
    // out of the prompt and lets us reject two plausible matches.
    for (const auto &entry : registry) {
        if (entry.permission && !(mask&bit(entry.tool))) continue;
        int n = snprintf(questions+used,sizeof(questions)-used,
            "%s{\"type\":\"predicate\",\"name\":\"%s\",\"instructions\":\"%s\"}",
            used ? "," : "",entry.name,entry.description);
        if (n<=0 || (size_t)n>=sizeof(questions)-used) return false;
        used += (size_t)n;
        expected |= bit(entry.tool);
    }
    int n = snprintf(body,sizeof(body),
        "{\"model\":\"gpt-6-luna\",\"input\":%s,\"questions\":[%s]}",input,questions);
    if (n<=0 || (size_t)n>=sizeof(body) || !post(task,Endpoint::Decisions,body,reply,sizeof(reply)))
        return false;
    json_span values[sizeof(registry)/sizeof(registry[0])];
    size_t count;
    if (!Value(reply).get("answers").array(values,count)) return false;
    Tool selected = Tool::Question;
    for (size_t i=0;i<count;++i) {
        Value answer(values[i]);
        if (!answer.get("type").is("predicate")) return false;
        auto name = answer.get("name"), score = answer.get("probability");
        const Entry *match = nullptr;
        for (const auto &entry : registry) if (name.is(entry.name)) match = &entry;
        if (!match || !(expected&bit(match->tool)) || !probability(score,0)) return false;
        expected &= ~bit(match->tool);
        if (!probability(score,0.4)) continue;
        if (selected!=Tool::Question || !probability(score,0.80)) return false;
        selected = match->tool;
    }
    if (expected) return false;
    tool = selected;
    return true;
}

bool owner_call(Owner owner, const char *command, const char *args, char *data, size_t capacity)
{
    const char *path = nullptr;
    switch (owner) {
    case Owner::Timer: path = getenv("LE_AGENT_TIMER"); break;
    case Owner::Audio: path = getenv("LE_AGENT_AUDIO"); break;
    case Owner::Radio: path = getenv("LE_AGENT_RADIO"); break;
    }
    if (!path || !*path) return false;
    auto *conn = le_adapter_connect(path,250);
    if (!conn) return false;
    le_adapter_set_io_timeout(conn,450);
    int rc = le_adapter_call(conn,command,args,data,capacity);
    le_adapter_close(conn);
    return rc==LE_ADAPTER_OK && json_valid_object(data,strlen(data));
}

bool next_timer(bool alarm, TimerState &out)
{
    char data[LE_ADAPTER_MSG_MAX];
    if (!owner_call(Owner::Timer,"next",alarm ? "{\"kind\":\"alarm\"}" :
                    "{\"kind\":\"countdown\"}",data,sizeof(data))) return false;
    Value state(data);
    TimerState t;
    if (!state.get("count").integer(t.count) || t.count<0 || t.count>LE_TIMER_MAX ||
        !state.get("id").integer(t.id) || t.id<0 ||
        !state.get("seconds_remaining").integer(t.seconds) || t.seconds<0 ||
        (!alarm && t.seconds>LE_TIMER_MAX_SECONDS) ||
        (t.count ? !t.id : (t.id || t.seconds))) return false;
    out = t;
    return true;
}

bool radio_status(RadioState &out)
{
    char data[LE_ADAPTER_MSG_MAX];
    if (!owner_call(Owner::Radio,"status",nullptr,data,sizeof(data))) return false;
    Value state(data);
    RadioState result;
    if (!state.get("playing").boolean(result.playing) ||
        !state.get("paused").boolean(result.paused) || (result.paused && result.playing)) return false;
    out = result;
    return true;
}

bool read_tool(Tool tool, char (&reply)[MAX_REPLY])
{
    if (!permits(tool)) return false;
    if (tool==Tool::Timers || tool==Tool::Alarms) {
        bool alarm = tool==Tool::Alarms;
        const char *noun = alarm ? "alarm" : "timer";
        TimerState t;
        if (!next_timer(alarm,t)) return false;
        if (!t.count) snprintf(reply,sizeof(reply),"You have zero %ss %s.",noun,alarm ? "set" : "running");
        else snprintf(reply,sizeof(reply),"You have %d %s%s %s. The next %s has %d seconds left.",
                      t.count,noun,t.count==1 ? "" : "s",alarm ? "set" : "running",noun,t.seconds);
        return true;
    }
    if (tool==Tool::Radio) {
        RadioState status;
        if (!radio_status(status)) return false;
        snprintf(reply,sizeof(reply),"Radio is %s.",
                 status.playing ? "playing" : status.paused ? "paused" : "stopped");
        return true;
    }
    if (tool==Tool::Volume) {
        char data[LE_ADAPTER_MSG_MAX];
        int volume;
        if (!owner_call(Owner::Audio,"status",nullptr,data,sizeof(data)) ||
            !Value(data).get("volume").integer(volume) || volume<0 || volume>100) return false;
        snprintf(reply,sizeof(reply),"The speaker volume is %d percent.",volume);
        return true;
    }
    return false;
}

void Task::run()
{
    if (!enabled()) {
        answer_question();
        return;
    }
    Tool tool = Tool::Unsupported;
    note(Signal::Deciding);
    if (!choose_tool(*this,tool)) {
        if (!cancelled) {
            note(Signal::Undecided);
            strcpy(answer,"I couldn't confirm what was requested. Please ask for clarification.");
        }
        return;
    }
    if (cancelled) return;
    note(Signal::Decided);
    if (tool==Tool::Question) {
        answer_question();
        return;
    }
    auto entry = entry_for(tool);
    if (!entry || !permits(tool)) {
        note(Signal::Denied);
        strcpy(answer,"That request isn't available on this Dot. No changes were made.");
        return;
    }
    note(entry->marker);
    if (!cancelled && read_tool(tool,answer)) note(Signal::Verified);
    else if (!cancelled) {
        note(Signal::Unavailable);
        strcpy(answer,"I couldn't verify the current state of the device.");
    }
}
} // namespace live
