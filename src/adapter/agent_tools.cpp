#define _POSIX_C_SOURCE 200809L
#include "agent_actions.h"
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
    {Tool::Unsupported,"change","Does the user explicitly ask for a change to a device setting, light, playback, timer or alarm?",
        nullptr,nullptr,Signal::None},
    {Tool::Timers,"timers","Is the user asking how many timers are running, whether a timer is set, or how much time is left on their timer?",
        "timers.read","timer count and time left",Signal::ReadTimers},
    {Tool::Alarms,"alarms","Is the user asking to check an alarm already scheduled on their device? Exclude requests to set or cancel an alarm.",
        "alarms.read","alarm count and time until the next alarm",Signal::ReadAlarms},
    {Tool::Volume,"volume","Is the user asking what volume the speaker is currently set to?",
        "volume.read","current volume",Signal::ReadVolume},
    {Tool::Radio,"radio","Is the user asking about the current play or pause status of their radio?",
        "radio.read","radio playback status",Signal::ReadRadio},
    {Tool::StartTimer,"start_timer","Does the user ask to start a timer?",
        "timers.write","start one countdown",Signal::StartTimer},
    {Tool::CancelTimer,"cancel_timer","Does the user ask to cancel their timer?",
        "timers.write","cancel a single timer",Signal::CancelTimer},
    {Tool::StartAlarm,"start_alarm","Does the user want to set an alarm?",
        "alarms.write","set a one-time alarm with AM or PM",Signal::StartAlarm},
    {Tool::CancelAlarm,"cancel_alarm","Does the user want to cancel an alarm?",
        "alarms.write","cancel a single one-time alarm",Signal::CancelAlarm},
    {Tool::PauseRadio,"pause_radio","Does the user explicitly ask to pause radio playback temporarily? A request to stop or end playback is different.",
        "radio.write","pause radio",Signal::PauseRadio},
    {Tool::ResumeRadio,"resume_radio","Does the user ask to resume or unpause the current radio stream?",
        "radio.write","resume radio",Signal::ResumeRadio},
    {Tool::StopRadio,"stop_radio","Does the user explicitly ask to stop or end radio playback? Requests to pause, resume or unpause do not qualify.",
        "radio.write","stop radio",Signal::StopRadio},
    {Tool::LightOn,"light_on","Does the user ask to turn on one light?",
        "lights.write","turn an allowed light on",Signal::LightOn},
    {Tool::LightOff,"light_off","Does the user ask to turn off one light?",
        "lights.write","turn an allowed light off",Signal::LightOff},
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
    if (mask&bit(Tool::LightOn)) {
        Home home;
        if (!load_home(home)) mask &= ~(bit(Tool::LightOn)|bit(Tool::LightOff));
    }
    return mask;
}

const Entry *entry_for(Tool tool)
{
    for (const auto &entry : registry) if (entry.tool==tool) return &entry;
    return nullptr;
}
} // namespace

bool changes_state(Tool tool)
{
    return tool>=Tool::StartTimer && tool<=Tool::LightOff;
}

bool permits(Tool tool)
{
    return (enabled()&bit(tool))!=0;
}

bool capabilities(char *description, size_t capacity)
{
    unsigned mask = enabled();
    int n = snprintf(description,capacity,"%s",mask ?
        "Always delegate to the backend for " : "No device access. Do not promise actions.");
    if (n<0 || (size_t)n>=capacity) return false;
    size_t used = (size_t)n;
    bool first = true, writes = false;
    for (const auto &entry : registry) if (mask&bit(entry.tool)) {
        n = snprintf(description+used,capacity-used,"%s%s",first ? "" : ", ",entry.capability);
        if (n<0 || (size_t)n>=capacity-used) return false;
        used += (size_t)n;
        first = false;
        writes |= changes_state(entry.tool);
    }
    if (mask) {
        n = snprintf(description+used,capacity-used,"%s",writes ?
            ". Delegate a correction again if the user revises an unconfirmed request. "
            "Ask for missing details. Only the backend can perform those actions." :
            ". Read only. You cannot perform actions.");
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

// A timer query can also score as an alarm query. A single leading
// read may be checked again without offering the model any other tool.
// This path is never used for a possible write or two confident matches.
static bool confirm_lookup(Task &task, Tool tool, const char *input)
{
    const char *question = nullptr;
    switch (tool) {
    case Tool::Timers:
        question = "Is the caller explicitly asking about countdown timers they have already set? This includes asking how many are running or how much time is left. Exclude clock alarms.";
        break;
    case Tool::Alarms:
        question = "Is the caller explicitly asking to check a scheduled clock alarm or wake-up time? Exclude countdown timers.";
        break;
    case Tool::Volume:
        question = "Is the caller explicitly asking how loud this speaker is set right now?";
        break;
    case Tool::Radio:
        question = "Is the caller explicitly asking whether this radio is playing, paused or stopped?";
        break;
    default: return false;
    }
    if (task.cancelled || !permits(tool)) return false;
    task.note(Signal::ConfirmLookup);
    char body[LE_LLM_BODY_MAX], reply[LE_LLM_BODY_MAX];
    int n = snprintf(body,sizeof(body),
        "{\"model\":\"gpt-6-luna\",\"input\":%s,\"questions\":["
        "{\"type\":\"predicate\",\"name\":\"lookup\",\"instructions\":\"%s\"},"
        "{\"type\":\"predicate\",\"name\":\"other\",\"instructions\":\"Does the caller ask for a change or a second kind of lookup as well?\"}]}",
        input,question);
    json_span fields[2];
    size_t count;
    if (n<=0 || (size_t)n>=sizeof(body) ||
        !post(task,Endpoint::Decisions,body,reply,sizeof(reply)) ||
        !Value(reply).get("answers").array(fields,count) || count!=2) return false;
    Value lookup(fields[0]), other(fields[1]);
    return lookup.get("name").is("lookup") && lookup.get("type").is("predicate") &&
           probability(lookup.get("probability"),0.90) &&
           other.get("name").is("other") && other.get("type").is("predicate") &&
           probability(other.get("probability"),0) &&
           !probability(other.get("probability"),0.20);
}

bool choose_tool(Task &task, Tool &tool)
{
    char input[8192], questions[6144], body[LE_LLM_BODY_MAX], reply[LE_LLM_BODY_MAX];
    size_t used = 0;
    unsigned mask = enabled();
    // Only current caller speech can request a device operation. Neither
    // an old command nor a model's acknowledgement may trigger another.
    Conversation latest;
    latest.count = 1;
    latest.turns[0] = task.request;
    if (!latest.messages(input,sizeof(input))) return false;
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
    Tool selected = Tool::Question, possible_read = Tool::Question;
    bool moderate = false;
    bool change = false, explicit_change = false;
    for (size_t i=0;i<count;++i) {
        Value answer(values[i]);
        if (!answer.get("type").is("predicate")) return false;
        auto name = answer.get("name"), score = answer.get("probability");
        const Entry *match = nullptr;
        for (const auto &entry : registry) if (name.is(entry.name)) match = &entry;
        if (!match || !(expected&bit(match->tool)) || !probability(score,0)) return false;
        expected &= ~bit(match->tool);
        if (match->tool==Tool::Unsupported) {
            change = probability(score,0.4);
            explicit_change = probability(score,0.85);
            continue;
        }
        if (!probability(score,0.4)) continue;
        if (!changes_state(match->tool) && !probability(score,0.80)) {
            if (possible_read!=Tool::Question) return false;
            possible_read = match->tool;
            moderate = probability(score,0.60);
            continue;
        }
        if (selected!=Tool::Question ||
            (changes_state(match->tool) && !probability(score,0.90))) return false;
        selected = match->tool;
    }
    if (expected || (changes_state(selected) && !explicit_change)) return false;
    if (possible_read!=Tool::Question) {
        if (change || changes_state(selected)) return false;
        if (selected==Tool::Question) {
            if (!moderate) return false;
            selected = possible_read;
        }
        if (!confirm_lookup(task,selected,input)) return false;
    }
    if (change && selected==Tool::Question) selected = Tool::Unsupported;
    else if (change && !changes_state(selected)) return false;
    tool = selected;
    return true;
}

bool owner_call(Owner owner, const char *command, const char *args, char *data, size_t capacity,
                Task *write, Tool tool)
{
    bool read = !strcmp(command,"status") || !strcmp(command,"next");
    if (read ? write!=nullptr : (!write || !changes_state(tool))) return false;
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
    if (write && (!write->prepare_dispatch() || !permits(tool) || !write->claim_dispatch())) {
        le_adapter_close(conn);
        return false;
    }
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
    if (changes_state(tool)) {
        if (hold_write) {
            note(Signal::Denied);
            strcpy(answer,"An earlier action may have already been sent. Check its status. Start a new call to make another change.");
            return;
        }
        Action action;
        note(Signal::Intent);
        if (!propose(*this,tool,action)) {
            if (cancelled) return;
            note(Signal::BadArguments);
            const char *clarify = tool==Tool::StartTimer ? "Ask for one exact timer duration." :
                tool==Tool::StartAlarm ? "Ask for one alarm time with AM or PM." :
                "Ask the caller to clarify which single action they want.";
            snprintf(answer,sizeof(answer),"No change was made. %s",clarify);
            return;
        }
        if (!cancelled) perform(*this,action);
        return;
    }
    if (!cancelled && read_tool(tool,answer)) note(Signal::Verified);
    else if (!cancelled) {
        note(Signal::Unavailable);
        strcpy(answer,"I couldn't verify the current state of the device.");
    }
}
} // namespace live
