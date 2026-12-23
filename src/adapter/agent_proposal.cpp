#include "agent_actions.h"
#include "llm_provider.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace live {
namespace {
// These questions have a fixed shape. Neither generated text nor service
// responses can select a JSON field, RPC method, hostname or entity ID.
struct Questions {
    struct Field {
        const char *name = nullptr;
        bool choice = false, yes = false;
        char text[48]{};
    };
    Field fields[12]{};
    size_t count = 0, used = 0;
    char body[LE_LLM_BODY_MAX]{};
    bool valid = true;

    void add(const char *fmt, ...) {
        if (!valid) return;
        va_list args;
        va_start(args,fmt);
        int n = vsnprintf(body+used,sizeof(body)-used,fmt,args);
        va_end(args);
        if (n<0 || (size_t)n>=sizeof(body)-used) valid = false;
        else used += (size_t)n;
    }
    explicit Questions(const Turn &request) {
        if (!request.valid || request.role!='U' || !request.text[0]) {
            valid = false;
            return;
        }
        char input[2*sizeof(request.text)+1];
        json_escape(input,sizeof(input),request.text);
        add("{\"model\":\"gpt-6-luna\",\"input\":[{\"role\":\"user\",\"content\":\"%s\"}],"
            "\"questions\":[",input);
    }
    void begin(const char *name, const char *question, bool choice) {
        if (count>=sizeof(fields)/sizeof(*fields)) { valid = false; return; }
        fields[count].name = name;
        fields[count].choice = choice;
        add("%s{\"type\":\"%s\",\"name\":\"%s\",\"instructions\":\"%s\"",
            count ? "," : "",choice ? "choice" : "predicate",name,question);
        ++count;
    }
    void check(const char *name, const char *question) {
        begin(name,question,false);
        add("}");
    }
    void number(const char *name, const char *question, int first, int last) {
        begin(name,question,true);
        add(",\"choices\":[");
        for (int i=first;i<=last;++i) add("{\"value\":\"%d\"},",i);
        add("{\"value\":\"unknown\"}]}");
    }
    bool ask(Task &task) {
        add("]}");
        char reply[LE_LLM_BODY_MAX];
        json_span entries[12];
        size_t size;
        if (!valid || task.cancelled || !post(task,Endpoint::Decisions,body,reply,sizeof(reply)) ||
            !Value(reply).get("answers").array(entries,size) || size!=count) return false;
        // The API returns results in question order. Also verify the name
        // and type, including refusals, before reading any proposed value.
        for (size_t i=0;i<count;++i) {
            Field &f = fields[i];
            Value a(entries[i]);
            if (!a.get("name").is(f.name)) return false;
            if (f.choice) {
                if (!a.get("type").is("choice") || !probability(a.get("confidence"),0.80) ||
                    !a.get("choice").string(f.text) || !strcmp(f.text,"unknown")) return false;
            } else {
                auto p = a.get("probability");
                if (!a.get("type").is("predicate") || !probability(p,0)) return false;
                f.yes = probability(p,0.85);
                if (!f.yes && probability(p,0.30)) return false;
            }
        }
        return true;
    }
    const Field &get(const char *name) const {
        for (size_t i=0;i<count;++i) if (!strcmp(fields[i].name,name)) return fields[i];
        static const Field missing;
        return missing;
    }
    int integer(const char *name, int first, int last) const {
        const char *s = get(name).text;
        if (!*s || strlen(s)>3 || (s[0]=='0' && s[1]) || s[strspn(s,"0123456789")]) return -1;
        int value = atoi(s);
        return value>=first && value<=last ? value : -1;
    }
};
} // namespace

bool propose(Task &task, Tool tool, Action &action)
{
    if (!changes_state(tool) || !permits(tool)) return false;
    Questions q(task.request);
    const char *intent = nullptr;
    switch (tool) {
    case Tool::StartTimer: intent = "start a new countdown timer"; break;
    case Tool::CancelTimer: intent = "cancel the active countdown timer"; break;
    case Tool::StartAlarm: intent = "schedule a new one-time alarm"; break;
    case Tool::CancelAlarm: intent = "cancel the scheduled alarm"; break;
    case Tool::PauseRadio: intent = "pause the current radio stream"; break;
    case Tool::ResumeRadio: intent = "resume the paused radio stream"; break;
    case Tool::StopRadio: intent = "stop the current radio stream"; break;
    case Tool::LightOn: intent = "switch on a light"; break;
    case Tool::LightOff: intent = "switch off a light"; break;
    default: return false;
    }
    char explicit_request[192];
    snprintf(explicit_request,sizeof(explicit_request),
             "Does the user's final request directly ask the device to %s?",intent);
    q.check("explicit",explicit_request);
    q.check("withdrawn","Has the user withdrawn the entire request without asking for another value?");
    q.check("multiple","Does the user ask for multiple distinct actions or targets? A correction replaces the earlier value and counts as a single action.");
    q.check("example","Is the user discussing a hypothetical, quotation or example instead of requesting an actual change?");
    q.check("modifier","Does the user ask for a condition, a delayed start or an extra option such as a name, brightness, color or repetition? A timer duration or a single alarm time is a normal parameter.");
    Home home;
    if (tool==Tool::StartTimer) {
        q.check("duration","Did the user specify the duration of the timer?");
        q.number("amount","What is the final timer duration number after all corrections? Use unknown for unclear, fractional or mixed units.",1,120);
        q.begin("units","What unit does the user use for the final timer duration?",true);
        q.add(",\"choices\":[{\"value\":\"seconds\"},{\"value\":\"minutes\"},"
              "{\"value\":\"hours\"},{\"value\":\"multiple\"},{\"value\":\"unknown\"}]}");
    } else if (tool==Tool::StartAlarm) {
        q.check("clear","Does the user specify an unambiguous time with AM, PM, 24 hour time, morning or evening?");
        q.check("schedule","Is this for a recurring schedule, a named weekday, another time zone or a date beyond tomorrow?");
        q.check("today","Does the user explicitly request today?");
        q.check("tomorrow","Does the user explicitly request tomorrow?");
        q.number("hour","Choose the requested clock hour in 24-hour time. For 7 PM choose 19. Choose unknown for unclear or missing time.",0,23);
        q.number("minute","What is the clock minute of the alarm? Use 0 for a time on the hour. Choose unknown if unclear.",0,59);
    } else if (tool==Tool::CancelTimer || tool==Tool::CancelAlarm) {
        q.check("specific","Does the user specify a particular label, length, clock time or recurring schedule to cancel?");
    } else if (tool==Tool::LightOn || tool==Tool::LightOff) {
        if (!load_home(home)) return false;
        q.begin("light","Which single light does the user name? Select unknown unless exactly one name matches.",true);
        q.add(",\"choices\":[");
        for (size_t i=0;i<home.count;++i) q.add("{\"value\":\"%s\"},",home.lights[i].alias);
        q.add("{\"value\":\"unknown\"}]}");
    }
    if (!q.ask(task) || !q.get("explicit").yes || q.get("withdrawn").yes ||
        q.get("multiple").yes || q.get("example").yes || q.get("modifier").yes ||
        task.cancelled) return false;

    Action a;
    a.tool = tool;
    if (tool==Tool::StartTimer) {
        int amount = q.integer("amount",1,120);
        const char *unit = q.get("units").text;
        int scale = !strcmp(unit,"seconds") ? 1 : !strcmp(unit,"minutes") ? 60 :
                    !strcmp(unit,"hours") ? 3600 : 0;
        if (!q.get("duration").yes || amount<1 || !scale) return false;
        a.seconds = amount*scale;
    } else if (tool==Tool::StartAlarm) {
        a.hour = q.integer("hour",0,23);
        a.minute = q.integer("minute",0,59);
        bool today = q.get("today").yes, tomorrow = q.get("tomorrow").yes;
        if (!q.get("clear").yes || q.get("schedule").yes || (today && tomorrow) ||
            a.hour<0 || a.minute<0) return false;
        a.day = today ? Day::Today : tomorrow ? Day::Tomorrow : Day::Next;
    } else if (tool==Tool::CancelTimer || tool==Tool::CancelAlarm) {
        if (q.get("specific").yes) return false;
    } else if (tool==Tool::LightOn || tool==Tool::LightOff) {
        for (size_t i=0;i<home.count;++i)
            if (!strcmp(q.get("light").text,home.lights[i].alias)) a.target = home.lights[i];
        if (!a.target.entity[0]) return false;
        strcpy(a.origin,home.origin);
    }
    action = a;
    return true;
}
} // namespace live
