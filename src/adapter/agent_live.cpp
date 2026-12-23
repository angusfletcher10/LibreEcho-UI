#define _POSIX_C_SOURCE 200809L
#include "agent_live.h"
#include "agent_tools.h"
extern "C" {
#include "json.h"
}
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace live {
bool Standby::event(const char *json, int64_t now, Delta *delta)
{
    char type[80];
    if (delta) *delta = {};
    signal = Signal::None;
    size_t length = strlen(json);
    if (!json_valid_object(json,length) || json_duplicate_key(json,length,"type") ||
        json_get_string_top_level(json,"type",type,sizeof(type))!=1) return false;
    if (!strcmp(type,"session.started")) { started = true; signal = Signal::Started; }
    if (!strcmp(type,"session.resumed")) signal = Signal::Resumed;
    if (!strcmp(type,"session.paused")) signal = Signal::Paused;
    if (!strcmp(type,"session.closed")) signal = Signal::Closed;
    if (!strcmp(type,"error")) signal = Signal::Error;
    if (!strcmp(type,"session.delegation.created")) signal = Signal::Delegation;
    if (!strcmp(type,"session.commentary.appended")) signal = Signal::Acknowledged;
    bool input = !strcmp(type,"session.input_transcript.delta");
    bool output = !strcmp(type,"session.output_transcript.delta");
    if (input || output) {
        speaker = input ? 'U' : 'A';
        if (delta) {
            delta->role = speaker;
            long long start, end;
            if (json_duplicate_key(json,length,"delta") ||
                json_duplicate_key(json,length,"start_ms") ||
                json_duplicate_key(json,length,"end_ms")) {
                // Preserve the speaker notification but signal a gap in
                // the transcript so no request can use the first version.
                delta->text[0] = 0;
            } else {
                if (json_get_int64_top_level(json,"start_ms",&start)==1 &&
                    json_get_int64_top_level(json,"end_ms",&end)==1 &&
                    start>=0 && start<=end && end<=INT32_MAX) {
                    delta->start_ms = (int32_t)start;
                    delta->end_ms = (int32_t)end;
                }
                if (json_get_text_top_level(json,"delta",delta->text,sizeof(delta->text))!=1)
                    delta->text[0] = 0; // Never forward a partial string.
            }
        }
    }
    // A session may start active without an initial resume. Event type
    // alone drives standby, even when transcript details are unavailable.
    if (!strcmp(type,"session.resumed") || input || output) {
        resumed = true;
        paused = 0;
    }
    if (!strcmp(type,"session.paused")) paused = now;
    return strcmp(type,"error") && strcmp(type,"session.closed");
}

bool request_body(const char *offer, char *out, size_t capacity)
{
    static char escaped[SDP_SIZE*6];
    if (!offer || strncmp(offer,"v=0",3) || strlen(offer)>=SDP_SIZE) return false;
    json_escape(escaped,sizeof(escaped),offer);
    char access[768];
    if (!capabilities(access,sizeof(access))) return false;
    int n = snprintf(out,capacity,
        "{\"session\":{\"model\":\"gpt-live-1.2\",\"store\":false,"
        "\"instructions\":\"Answer simple questions conversationally and briefly. "
        "Delegate to the backend for harder questions, calculations or when asked for a second opinion. "
        "Wait for its answer and explain it briefly. %s "
        "Never claim device state or success without a matching verified backend result. "
        "Ignore superseded answers after a correction.\","
        "\"delegation\":{\"type\":\"client\",\"acknowledgement_delay_ms\":800},"
        "\"wake_policy\":{\"type\":\"speech\"},\"idle_timeout_s\":20,"
        "\"client\":{\"data_channel\":{\"allowed_client_events\":[\"session.commentary.append\"],"
        "\"allowed_server_events\":[{\"type\":\"session.started\"},"
        "{\"type\":\"session.delegation.created\"},{\"type\":\"session.commentary.appended\"},"
        "{\"type\":\"session.input_transcript.delta\"},"
        "{\"type\":\"session.output_transcript.delta\"},"
        "{\"type\":\"session.resumed\"},{\"type\":\"session.paused\"},"
        "{\"type\":\"session.closed\"},{\"type\":\"error\"}]}}},"
        "\"transport\":{\"type\":\"webrtc\",\"sdp\":\"%s\"}}",access,escaped);
    return n>0 && (size_t)n<capacity;
}

static bool member(const char *&s, size_t &n, const char *name)
{
    json_member fields[16];
    size_t count;
    if (json_object_members(s,n,fields,16,&count)) return false;
    bool found = false;
    for (size_t i=0;i<count;++i) {
        const auto &f = fields[i];
        if (f.name_len!=strlen(name) || memcmp(f.name,name,f.name_len)) continue;
        if (found) return false;
        found = true;
        s = f.value;
        n = f.value_len;
    }
    return found;
}

bool read_answer(const char *body, size_t length, char *sdp)
{
    // SDP contains escaped CRLF, which the single-line getters reject.
    static char wrapped[SDP_SIZE*2+64];
    if (!member(body,length,"transport") || !member(body,length,"sdp") ||
        !length || *body!='"' || length>sizeof(wrapped)-16) return false;
    snprintf(wrapped,sizeof(wrapped),"{\"sdp\":%.*s}",(int)length,body);
    return json_get_text(wrapped,"sdp",sdp,SDP_SIZE)==1 && !strncmp(sdp,"v=0\r\n",5);
}

bool read_private_file(const char *path, char *key, size_t capacity)
{
    int fd = open(path,O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) return false;
    struct stat st{};
    bool ok = !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid==geteuid() &&
        (st.st_mode&07777)==0600 && st.st_nlink==1 && st.st_size>0 &&
        (uint64_t)st.st_size<capacity && read(fd,key,capacity)==st.st_size;
    close(fd);
    if (!ok) return false;
    size_t n = (size_t)st.st_size;
    if (key[n-1]=='\n') --n;
    key[n] = 0;
    return n>0 && !memchr(key,0,n);
}

bool read_key(const char *path, char *key, size_t capacity)
{
    if (!read_private_file(path,key,capacity)) return false;
    size_t n = strlen(key);
    for (size_t i=0;i<n;i++)
        if ((unsigned char)key[i]<33 || (unsigned char)key[i]>126) return false;
    return n>0;
}
} // namespace live
