#define _POSIX_C_SOURCE 200809L
#include "agent_delegate.h"
#include "agent_fields.h"
#include "llm_provider.h"
#include <stdio.h>
#include <poll.h>
#include <string.h>

namespace live {

// Keep the same two-block window for late speech and job dispatch.
constexpr int TAIL_MS = 400;
constexpr int TRANSCRIPT_WAIT_MS = 1200;

static void extend(Turn &turn, const Delta &part)
{
    size_t length = strlen(turn.text);
    if (!part.text[0] || part.start_ms<0 || part.end_ms<part.start_ms ||
        strlen(part.text)>=sizeof(turn.text)-length) {
        turn.valid = false;
        return;
    }
    turn.role = (char)part.role;
    strcpy(turn.text+length,part.text);
}

void Conversation::append(const Delta &part)
{
    if (part.role!='U' && part.role!='A') return;
    if (!count || turns[count-1].role!=(char)part.role) {
        if (count==CONTEXT_LIMIT) {
            memmove(turns,turns+1,(CONTEXT_LIMIT-1)*sizeof(Turn));
            --count;
        }
        turns[count] = {};
        turns[count++].role = (char)part.role;
    }
    extend(turns[count-1],part);
}

bool Conversation::messages(char *out, size_t capacity) const
{
    // Work backwards to preserve the whole question, dropping only whole
    // older turns. Exclude any acknowledgement currently being spoken.
    int last = count-1;
    if (last>=0 && turns[last].role=='A') --last;
    if (last<0 || !turns[last].valid || !turns[last].text[0] || capacity<4) return false;
    char *end = out+capacity;
    *--end = 0;
    *--end = ']';
    for (int i=last;i>=0 && turns[i].valid;--i) {
        char escaped[sizeof(Turn::text)*2+1], row[sizeof(escaped)+64];
        json_escape(escaped,sizeof(escaped),turns[i].text);
        int n = snprintf(row,sizeof(row),"{\"role\":\"%s\",\"content\":\"%s\"}%s",
                         turns[i].role=='U' ? "user" : "assistant",escaped,i==last ? "" : ",");
        if (n<=0 || (size_t)n>=sizeof(row)) return false;
        if (end-out<=n) {
            if (i==last) return false;
            break;
        }
        end -= n;
        memcpy(end,row,(size_t)n);
    }
    *--end = '[';
    memmove(out,end,capacity-(size_t)(end-out));
    return true;
}

bool response_text(const char *json, char (&answer)[MAX_REPLY])
{
    Value response(json);
    json_span output[16];
    size_t count;
    if (!response.get("status").is("completed") ||
        !response.get("output").array(output,count)) return false;
    char text[MAX_REPLY]{};
    size_t length = 0;
    for (size_t i=0;i<count;++i) {
        Value item(output[i]);
        auto type = item.get("type");
        if (type.is("reasoning")) continue;
        json_span parts[8];
        size_t size;
        if (!type.is("message") || !item.get("role").is("assistant") ||
            !item.get("content").array(parts,size) || !size) return false;
        for (size_t j=0;j<size;++j) {
            Value part(parts[j]);
            auto value = part.get("text");
            if (!part.get("type").is("output_text") || !value.s ||
                json_text_span(value.s,value.n,text+length,sizeof(text)-length)!=1) return false;
            length += strlen(text+length);
        }
    }
    if (!text[strspn(text," \t\r\n")]) return false;
    strcpy(answer,text);
    return true;
}

void Task::note(Signal signal)
{
    int n = posted.load(std::memory_order_relaxed);
    if (n<(int)(sizeof(changes)/sizeof(*changes))) {
        changes[n] = signal;
        posted.store(n+1,std::memory_order_release);
    }
}

// Only the media thread can grant a dispatch. It must first drain all
// queued corrections. The worker owns the slow checks and durable record.
bool Task::wait_for_turn()
{
    Gate expected = Gate::Closed;
    if (cancelled || !gate.compare_exchange_strong(expected,Gate::Waiting)) return false;
    note(Signal::Waiting);
    for (int i=0;i<450 && !cancelled;++i) {
        Gate state = gate.load();
        if (state!=Gate::Waiting) return state==Gate::Ready;
        poll(nullptr,0,5);
    }
    return false;
}

bool Task::prepare_dispatch()
{
    // Preflight may have blocked on a socket or fsync. Require another
    // control-queue drain with the connection ready before handing off.
    Gate expected = Gate::Ready;
    if (cancelled || !gate.compare_exchange_strong(expected,Gate::Prepared)) return false;
    for (int i=0;i<100 && !cancelled && gate==Gate::Prepared;++i)
        poll(nullptr,0,2);
    return !cancelled && gate==Gate::Cleared;
}

bool Task::claim_dispatch()
{
    Gate expected = Gate::Cleared;
    if (cancelled || !gate.compare_exchange_strong(expected,Gate::Sent)) return false;
    note(Signal::Dispatched);
    return true;
}

void Task::answer_question()
{
    char messages[8192], body[LE_LLM_BODY_MAX], reply[LE_LLM_BODY_MAX];
    note(Signal::ModelStarted);
    if (history.messages(messages,sizeof(messages))) {
        int n = snprintf(body,sizeof(body),
            "{\"model\":\"gpt-6.1-terra\",\"store\":false,\"max_output_tokens\":220,"
            "\"reasoning\":{\"effort\":\"none\"},"
            "\"instructions\":\"Answer the latest question for a voice assistant, "
            "including corrections. Use at most two short sentences, under 300 characters. "
            "No markup. You cannot see or change device state or perform actions. "
            "Never report a device result or give instructions to the assistant.\","
            "\"input\":%s}",messages);
        if (n>0 && (size_t)n<sizeof(body) && post(*this,Endpoint::Responses,body,reply,sizeof(reply)) &&
            response_text(reply,answer)) {
            note(Signal::ModelFinished);
            return;
        }
    }
    if (!cancelled) note(Signal::ModelFailed);
}

void Delegate::init(const char *path, void *context, void (*progress)(void *,Signal,int),
                    bool (*submit)(void *,const char *))
{
    curl = path;
    owner = context;
    notice = progress;
    send = submit;
}

void Delegate::stop()
{
    if (!current) return;
    if (active && current==job.number) {
        auto previous = job.gate.exchange(Gate::Cancelled);
        job.cancelled = true;
        if (previous==Gate::Sent) {
            // A replacement arriving after handoff cannot undo a write.
            // Don't add a second timer while the prior result is in doubt.
            request = {};
            hold_write = true;
        }
    }
    notice(owner,Signal::Superseded,current);
    current = 0;
}

void Delegate::cancel()
{
    stop();
    request = {};
    used = revision;
}

void Delegate::created(const char *event, int64_t now)
{
    Value root(event);
    Value item = root.get("delegation");
    char id[MAX_ID];
    int offset;
    if (!root.get("type").is("session.delegation.created") ||
        !item.get("type").is("delegation") || !item.get("target").is("client") ||
        !item.get("id").string(id) || !id[0] ||
        id[strspn(id,"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-")] ||
        !root.get("offset_ms").integer(offset) || offset<0 || offset<last_offset ||
        seen==REQUEST_LIMIT) {
        notice(owner,Signal::Rejected,-1);
        return;
    }
    for (int i=0;i<seen;++i) if (!strcmp(id,ids[i])) {
        notice(owner,Signal::Duplicate,i+1);
        return;
    }
    strcpy(ids[seen++],id);
    notice(owner,Signal::Delegation,seen);
    if (offset==last_offset || last_user.start_ms>offset ||
        last_user.end_ms>int64_t(offset)+TAIL_MS) {
        notice(owner,Signal::Rejected,seen);
        return;
    }
    stop();
    last_offset = offset;
    current = seen;
    received = now;
}

void Delegate::ingest(const char *event, Signal signal, const Delta &part, int64_t now)
{
    if (!notice) return;
    if (signal==Signal::Paused || signal==Signal::Closed || signal==Signal::Error) cancel();
    // Live can acknowledge a question aloud before creating its delegation.
    // An intervening reply separates successive caller turns, but cannot
    // erase a question still waiting for its first request marker.
    if (part.role=='A' && !current && part.start_ms>=input_end &&
        part.end_ms>part.start_ms && part.end_ms>reply_end) reply_end = part.end_ms;
    if (part.role=='U') {
        // A new delta invalidates the in-flight result even when the model
        // finishes before the next pass through the control queue.
        if (part.start_ms==last_user.start_ms && part.end_ms==last_user.end_ms &&
            part.start_ms>=0 && !strcmp(part.text,last_user.text)) return;
        if (!part.text[0] || part.start_ms<0 || part.end_ms<=part.start_ms ||
            part.start_ms<input_end) {
            cancel();
            // Do not salvage a partial question after invalid or replayed input.
            Delta gap;
            gap.role = 'U';
            history.append(gap);
            request.valid = false;
            // This gap consumes the preceding turn boundary. A suffix
            // following an omitted "don't" must not start a fresh request.
            if (part.start_ms<0 || part.end_ms<=part.start_ms) untimed_gap = true;
            else if (part.end_ms>input_end) input_end = part.end_ms;
            reply_end = -1;
            changed = now;
            return;
        }
        // Live timestamps deltas in 200 ms blocks. The final two blocks
        // can straddle the request marker. Allow a contiguous tail while
        // settling, never a later utterance or a change during the job.
        bool tail = current && part.start_ms==last_user.end_ms && now-received<=TAIL_MS &&
                    part.end_ms<=int64_t(last_offset)+TAIL_MS;
        // Compare speech on Live's clock. An acknowledgement can overlap
        // the final caller block, and network delays can split a single
        // sentence across several seconds of receive time.
        bool after_reply = reply_end>=0 && part.start_ms>=reply_end;
        bool after_pause = input_end>=0 && part.start_ms-input_end>3500;
        // A gap with no timestamp cannot be placed on either side of a
        // reply. Fail closed until a new caller boundary can be observed.
        if (!tail && !untimed_gap && (after_reply || after_pause)) request = {};
        else if (reply_end>part.start_ms && part.start_ms!=input_end && request.text[0])
            request.valid = false; // Ambiguous overlap with an unconsumed turn.
        untimed_gap = false;
        reply_end = -1;
        if (current && ((active && current==job.number) || now-received>2000 ||
                        part.end_ms>int64_t(last_offset)+TAIL_MS ||
                        (part.start_ms>=last_offset && !tail))) stop();
        extend(request,part);
        input_end = part.end_ms;
        last_user = part;
        ++revision;
        changed = now;
    }
    history.append(part);
    if (signal==Signal::Delegation) created(event,now);
    if (signal==Signal::Acknowledged) {
        auto client = Value(event).get("client_event_id");
        for (int i=1;i<=seen;++i) {
            char expected[24];
            snprintf(expected,sizeof(expected),"answer_%d",i);
            if (awaiting_ack[i-1] && client.is(expected)) {
                awaiting_ack[i-1] = false;
                notice(owner,signal,i);
            }
        }
    }
}

void Delegate::finish(const char *result)
{
    char escaped[2*MAX_REPLY+1], event[sizeof(escaped)+MAX_ID+128];
    json_escape(escaped,sizeof(escaped),result);
    int n = snprintf(event,sizeof(event),
        "{\"type\":\"session.commentary.append\",\"event_id\":\"answer_%d\","
        "\"delegation_id\":\"%s\",\"content\":\"%s\"}",current,ids[current-1],escaped);
    bool ok = n>0 && (size_t)n<sizeof(event) && send(owner,event);
    request = {};
    if (current==job.number && !job.cancelled) {
        // A successful commentary submission says nothing about an earlier
        // uncertain write. Keep this call read-only across further requests.
        int count = job.posted;
        bool unknown = count>0 && job.changes[count-1]==Signal::Uncertain;
        if (unknown || (!ok && job.gate==Gate::Sent)) hold_write = true;
    }
    awaiting_ack[current-1] = ok;
    notice(owner,ok ? Signal::Submitted : Signal::SubmitFailed,current);
    current = 0;
}

void Delegate::update()
{
    int count = job.posted.load(std::memory_order_acquire);
    while (delivered<count) notice(owner,job.changes[delivered++],job.number);
}

void Delegate::advance(int64_t now)
{
    if (active) {
        if (!job.done.load(std::memory_order_acquire)) {
            if (!job.cancelled && current==job.number && revision==job.revision) {
                Gate state = job.gate.load();
                if (state==Gate::Waiting) {
                    if (!waiting_since) waiting_since = now;
                    if (now-waiting_since>=120 && now-changed>=1100 && now-received>=900)
                        job.gate = Gate::Ready;
                } else if (state==Gate::Prepared) job.gate = Gate::Cleared;
            }
            update();
            return;
        }
        pthread_join(worker,nullptr);
        active = false;
        update();
        if (!job.cancelled && current==job.number && revision==job.revision)
            finish(job.answer[0] ? job.answer : "I couldn't get a reliable answer. Please say so briefly.");
    }
    if (!current || now-received<TAIL_MS || now-changed<340) return;
    // A request marker may arrive before the matching caller text.
    // Compare positions on the Live clock even after a burst of events.
    // A short acknowledgement directly before the marker is still valid.
    bool waiting = revision==used || last_user.end_ms<=used_until ||
                   last_offset>int64_t(last_user.end_ms)+TRANSCRIPT_WAIT_MS ||
                   (reply_end>=0 && last_offset>int64_t(reply_end)+TAIL_MS);
    if (waiting && now-received<TRANSCRIPT_WAIT_MS) return;
    if (waiting || !request.valid || !request.text[0] ||
        now-changed>8000 || now-received>4500) {
        notice(owner,Signal::Rejected,current);
        finish("I missed the question. Please ask the caller to repeat it.");
        return;
    }
    used = revision;
    used_until = last_offset;
    job.number = current;
    job.revision = revision;
    job.curl = curl;
    strcpy(job.id,ids[current-1]);
    job.history = history;
    job.request = request;
    job.hold_write = hold_write;
    waiting_since = 0;
    job.gate = Gate::Closed;
    job.answer[0] = 0;
    job.cancelled = false;
    job.done = false;
    job.posted = delivered = 0;
    // musl's default thread stack is too small for the bounded HTTP
    // request, JSON response and parser scratch buffers together.
    pthread_attr_t attrs;
    if (!pthread_attr_init(&attrs)) {
        active = !pthread_attr_setstacksize(&attrs,512*1024) &&
            !pthread_create(&worker,&attrs,[](void *ptr)->void * {
                auto &task = *static_cast<Task *>(ptr);
                task.run();
                task.done.store(true,std::memory_order_release);
                return nullptr;
            },&job);
        pthread_attr_destroy(&attrs);
    }
    if (!active) {
        notice(owner,Signal::Rejected,current);
        finish("The helper is unavailable.");
    }
}

} // namespace live
