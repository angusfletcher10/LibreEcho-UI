#define _POSIX_C_SOURCE 200809L
#include "agent_actions.h"
#include "le_sha256.h"
extern "C" {
#include "adapter.h"
#include "timer_schedule.h"
}
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace live {
namespace {

void digest(const char *s, char (&out)[65])
{
    le_sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash,(const unsigned char *)s,strlen(s));
    sha256_final(&hash,out,sizeof(out));
}

// A bounded write-ahead receipt. The operation key excludes the proposal:
// a different proposal for the same delegation must never get a second
// chance to execute. A matching retry may only read the owner's state.
struct Receipt {
    static constexpr int WIDTH = 160, ROWS = 512;
    int dir = -1, fd = -1, slot = -1;
    char key[65]{}, proposal[65]{};
    bool replay = false;
    long long created = 0;
    int target = 0;
    ~Receipt() {
        if (fd>=0) close(fd);
        if (dir>=0) close(dir);
    }

    bool open_for(const Task &task, const Action &action)
    {
        const char *call = getenv("LE_AGENT_CALL");
        if (!call || !*call || strlen(call)>80 || call[strspn(call,"0123456789-")] ||
            !*task.id || !task.number || task.revision<=0) return false;
        char input[512];
        snprintf(input,sizeof(input),"%s:%s",call,task.id);
        digest(input,key);
        snprintf(input,sizeof(input),"%u/%d/%d/%d/%u/%s/%s",(unsigned)action.tool,
                 action.seconds,action.hour,action.minute,(unsigned)action.day,
                 action.origin,action.target.entity);
        digest(input,proposal);

        char path[] = LE_AGENT_OPERATIONS;
        char *name = strrchr(path,'/');
        if (!name || name==path) return false;
        *name++ = 0;
        dir = open(path,O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        struct stat st{};
        if (dir<0 || fstat(dir,&st) || st.st_uid!=geteuid() || (st.st_mode&0077)) return false;
        fd = openat(dir,name,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
        if (fd<0 || fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() ||
            st.st_nlink!=1 || (st.st_mode&07777)!=0600 || flock(fd,LOCK_EX|LOCK_NB) ||
            fstat(fd,&st) || st.st_size%WIDTH || st.st_size>WIDTH*ROWS) return false;
        int count = (int)(st.st_size/WIDTH);
        long long oldest = LLONG_MAX;
        for (int i=0;i<count;i++) {
            char row[WIDTH+1]{};
            if (pread(fd,row,WIDTH,i*WIDTH)!=WIDTH ||
                row[64]!=' ' || row[129]!=' ' || row[148]!=' ' || row[159]!='\n' ||
                strspn(row,"0123456789abcdef")!=64 || strspn(row+65,"0123456789abcdef")!=64 ||
                strspn(row+130,"0123456789")!=18 || strspn(row+149,"0123456789")!=10) return false;
            long long at = strtoll(row+130,nullptr,10);
            long long previous = strtoll(row+149,nullptr,10);
            if (previous>INT_MAX || at<LE_TIMER_CLOCK_VALID_EPOCH) return false;
            if (!memcmp(row,key,64)) {
                if (memcmp(row+65,proposal,64)) return false;
                replay = true;
                created = at;
                target = (int)previous;
                return true;
            }
            if (at<oldest) { slot = i; oldest = at; }
        }
        created = (long long)time(nullptr);
        if (created<LE_TIMER_CLOCK_VALID_EPOCH || created>=1000000000000000000LL) return false;
        if (count<ROWS) slot = count;
        else if (created-oldest<86400) return false;
        return slot>=0;
    }

    bool persist()
    {
        char row[WIDTH+1];
        int n = snprintf(row,sizeof(row),"%s %s %018lld %010d\n",key,proposal,created,target);
        return !replay && n==WIDTH && pwrite(fd,row,WIDTH,slot*WIDTH)==WIDTH &&
            !fsync(fd) && !fsync(dir);
    }
};

bool alarm_target(const Action &a, int &epoch)
{
    const char *zone = getenv("TZ");
    if (!zone || !*zone || a.hour<0 || a.hour>23 || a.minute<0 || a.minute>59) return false;
    time_t now = time(nullptr);
    long long next = 0;
    if (le_timer_next_alarm_epoch(now,a.hour,a.minute,&next)!=LE_TIMER_OK) return false;
    if (a.day!=Day::Next) {
        struct tm local{};
        if (!localtime_r(&now,&local)) return false;
        local.tm_mday += a.day==Day::Tomorrow;
        local.tm_hour = a.hour;
        local.tm_min = a.minute;
        local.tm_sec = 0;
        local.tm_isdst = -1;
        next = mktime(&local);
    }
    // Refuse a missed time, an unrepresentable owner epoch or a local
    // hour skipped during a daylight saving transition.
    if (next<=now+2 || next>INT_MAX) return false;
    time_t at = (time_t)next;
    struct tm resolved{};
    if (!localtime_r(&at,&resolved) || resolved.tm_hour!=a.hour || resolved.tm_min!=a.minute)
        return false;
    epoch = (int)next;
    return true;
}

bool is_start(Tool tool) { return tool==Tool::StartTimer || tool==Tool::StartAlarm; }
bool is_cancel(Tool tool) { return tool==Tool::CancelTimer || tool==Tool::CancelAlarm; }
bool is_alarm(Tool tool) { return tool==Tool::StartAlarm || tool==Tool::CancelAlarm; }
bool is_light(Tool tool) { return tool==Tool::LightOn || tool==Tool::LightOff; }

struct Timers {
    int matches = 0, candidate = 0, tagged = 0, id = 0, remaining = 0;
    int hour = -1, minute = -1;
    bool present = false;

    bool inspect(const Action &action, const char *label, int target)
    {
        char data[LE_ADAPTER_MSG_MAX];
        json_span rows[LE_TIMER_MAX];
        size_t size;
        if (!owner_call(Owner::Timer,"status",nullptr,data,sizeof(data)) ||
            !Value(data).get("timers").array(rows,size)) return false;
        int ids[LE_TIMER_MAX]{};
        for (size_t i=0;i<size;++i) {
            Value item(rows[i]);
            int repeat, left, h, m;
            auto kind = item.get("kind"), state = item.get("state");
            char title[LE_TIMER_LABEL_MAX+1];
            if (!item.get("id").integer(ids[i]) || ids[i]<=0 ||
                (!kind.is("alarm") && !kind.is("countdown") && !kind.is("reminder")) ||
                (!state.is("pending") && !state.is("ringing")) ||
                !item.get("repeat_days").integer(repeat) || repeat<0 ||
                repeat>(int)LE_TIMER_DAYS_ALL || (kind.is("countdown") && repeat) ||
                !item.get("label").string(title) ||
                !item.get("seconds_remaining").integer(left) || left<0 ||
                !item.get("hour").integer(h) || !item.get("minute").integer(m)) return false;
            if (kind.is("countdown")) {
                if (h!=-1 || m!=-1 || left>LE_TIMER_MAX_SECONDS) return false;
            } else if (h<0 || h>23 || m<0 || m>59) return false;
            for (size_t j=0;j<i;++j) if (ids[i]==ids[j]) return false;
            if (ids[i]==target) present = true;
            if (!kind.is(is_alarm(action.tool) ? "alarm" : "countdown")) continue;
            ++matches;
            if (state.is("pending") && !repeat) candidate = ids[i];
            if (strcmp(title,label)) continue;
            if (!state.is("pending") || repeat || ++tagged>1) return false;
            id = ids[i];
            remaining = left;
            hour = h;
            minute = m;
        }
        return true;
    }
};

bool radio_done(Tool tool, const RadioState &state)
{
    if (tool==Tool::PauseRadio) return state.paused;
    if (tool==Tool::ResumeRadio) return state.playing;
    return tool==Tool::StopRadio && !state.playing && !state.paused;
}

bool verify(const Action &a, const Receipt &op, const char *label, int owner_id)
{
    if (is_start(a.tool) || is_cancel(a.tool)) {
        Timers timers;
        if (!timers.inspect(a,label,op.target)) return false;
        if (is_cancel(a.tool)) return op.target>0 && !timers.present;
        if (timers.tagged!=1 || (owner_id && owner_id!=timers.id)) return false;
        long long now = (long long)time(nullptr);
        long long expected = (is_alarm(a.tool) ? op.target : op.created+a.seconds)-now;
        if (expected<0 || timers.remaining<expected-2 || timers.remaining>expected+2) return false;
        return !is_alarm(a.tool) || (timers.hour==a.hour && timers.minute==a.minute);
    }
    RadioState radio;
    return radio_status(radio) && radio_done(a.tool,radio);
}

void confirmed(Task &task, const Action &a, bool recovered)
{
    task.note(recovered ? Signal::Reconciled : Signal::Verified);
    const char *message = nullptr;
    switch (a.tool) {
    case Tool::StartTimer:
        snprintf(task.answer,sizeof(task.answer),"Confirmed a running timer for %d seconds.",a.seconds);
        return;
    case Tool::StartAlarm:
        snprintf(task.answer,sizeof(task.answer),"Confirmed a one-time alarm at %d:%02d %s local time%s.",
                 (a.hour+11)%12+1,a.minute,a.hour<12 ? "AM" : "PM",
                 a.day==Day::Tomorrow ? " tomorrow" : a.day==Day::Today ? " today" : "");
        return;
    case Tool::CancelTimer: message = "The selected timer is no longer scheduled."; break;
    case Tool::CancelAlarm: message = "The selected alarm is no longer scheduled."; break;
    case Tool::PauseRadio: message = "Radio is paused."; break;
    case Tool::ResumeRadio: message = "Radio is playing."; break;
    case Tool::StopRadio: message = "Radio is stopped."; break;
    case Tool::LightOn: message = "The requested light is on."; break;
    case Tool::LightOff: message = "The requested light is off."; break;
    default: return;
    }
    strcpy(task.answer,message);
}

void refused(Task &task, const char *message)
{
    task.note(Signal::Denied);
    snprintf(task.answer,sizeof(task.answer),"No change was made. %s",message);
}
} // namespace

void perform(Task &task, const Action &a)
{
    if (!changes_state(a.tool) || !task.wait_for_turn() || !permits(a.tool)) {
        if (!task.cancelled) refused(task,"The request is no longer authorised.");
        return;
    }
    Receipt op;
    if (!op.open_for(task,a)) {
        task.note(Signal::Uncertain);
        strcpy(task.answer,"I couldn't verify the previous operation. I didn't send another command.");
        return;
    }
    char label[40], args[192]{}, data[LE_ADAPTER_MSG_MAX];
    snprintf(label,sizeof(label),"Voice %.16s",op.key);
    const char *command = nullptr;
    Owner owner = Owner::Timer;
    auto no_change_needed = [&]() {
        // A duplicate request must remain read-only even if someone
        // subsequently changes an already-satisfied state.
        if (task.cancelled) return;
        if (!permits(a.tool) || !op.persist()) {
            refused(task,"I couldn't authorise and save the operation.");
            return;
        }
        task.note(Signal::Recorded);
        confirmed(task,a,false);
    };
    if (op.replay) {
        task.note(Signal::Replay);
    } else if (is_start(a.tool) || is_cancel(a.tool)) {
        Timers timers;
        if (!timers.inspect(a,label,0) || timers.tagged) {
            refused(task,"The timer service couldn't be checked.");
            return;
        }
        if (is_cancel(a.tool)) {
            if (timers.matches!=1 || !timers.candidate) {
                refused(task,"I can only cancel a single pending, non-repeating timer or alarm.");
                return;
            }
            op.target = timers.candidate;
            command = "cancel";
            snprintf(args,sizeof(args),"{\"id\":%d}",op.target);
        } else if (is_alarm(a.tool)) {
            if (!alarm_target(a,op.target)) {
                refused(task,"Please check the clock or choose a future local alarm time.");
                return;
            }
            command = "add_alarm";
            snprintf(args,sizeof(args),"{\"epoch\":%d,\"label\":\"%s\"}",op.target,label);
        } else {
            if (a.seconds<LE_TIMER_MIN_SECONDS || a.seconds>LE_TIMER_MAX_SECONDS) {
                refused(task,"The timer duration is outside the allowed range.");
                return;
            }
            command = "add";
            snprintf(args,sizeof(args),"{\"seconds\":%d,\"label\":\"%s\"}",a.seconds,label);
        }
    } else if (is_light(a.tool)) {
        bool on;
        if (!light_state(task,a,on)) {
            refused(task,"I couldn't check the requested light.");
            return;
        }
        if (on==(a.tool==Tool::LightOn)) {
            no_change_needed();
            return;
        }
    } else {
        RadioState state;
        if (!radio_status(state)) {
            refused(task,"I couldn't check radio playback.");
            return;
        }
        if (radio_done(a.tool,state)) {
            no_change_needed();
            return;
        }
        if (!state.playing && !state.paused) {
            refused(task,"There is no current radio stream.");
            return;
        }
        owner = Owner::Radio;
        command = a.tool==Tool::PauseRadio ? "pause" : a.tool==Tool::ResumeRadio ? "resume" : "stop";
    }

    int owner_id = 0;
    bool acknowledged = false;
    if (!op.replay) {
        if (task.cancelled) return;
        if (!permits(a.tool) || !op.persist()) {
            refused(task,"I couldn't authorise and save the operation.");
            return;
        }
        task.note(Signal::Recorded);
        // The connection must request a fresh grant after this point.
        if (is_light(a.tool)) acknowledged = light_command(task,a);
        else {
            acknowledged = owner_call(owner,command,*args ? args : nullptr,data,sizeof(data),&task,a.tool);
            if (acknowledged && is_start(a.tool) &&
                (!Value(data).get("id").integer(owner_id) || owner_id<=0)) {
                acknowledged = false;
                owner_id = 0;
            }
        }
        if (task.gate!=Gate::Sent) {
            if (!task.cancelled) refused(task,"I couldn't reach the service or confirm permission.");
            return;
        }
    }

    // Verify even a positive response. A timeout may mean the operation
    // succeeded. Reconciliation never resends the command.
    bool ok = false;
    for (int attempt=0;attempt<3 && !ok;++attempt) {
        if (attempt) {
            if (task.cancelled) break;
            poll(nullptr,0,attempt*90);
        }
        if (is_light(a.tool)) {
            bool on;
            if (!light_state(task,a,on)) break;
            ok = on==(a.tool==Tool::LightOn);
        } else ok = verify(a,op,label,owner_id);
    }
    if (ok) confirmed(task,a,!acknowledged);
    else {
        task.note(Signal::Uncertain);
        strcpy(task.answer,"I couldn't confirm whether that worked. I won't repeat it automatically.");
    }
}

} // namespace live
