#include "agent_actions.h"
extern "C" {
#include "llm_http.h"
}
#include <stdio.h>
#include <string.h>
#include <strings.h>

namespace live {
namespace {
constexpr char LOWER[] = "abcdefghijklmnopqrstuvwxyz";
constexpr char LETTERS[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";

bool origin_ok(const char *origin)
{
    // No URL paths, credentials, escapes, wildcards, query or fragments.
    if (strncmp(origin,"https://",8)) return false;
    const char *p = origin+8;
    for (;;) {
        size_t n = strspn(p,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-");
        if (!n || n>63 || p[0]=='-' || p[n-1]=='-') return false;
        p += n;
        if (*p!='.') break;
        ++p;
    }
    if (!*p) return true;
    if (*p++!=':' || !*p || *p=='0') return false;
    int port = 0;
    for (;*p;++p) {
        if (*p<'0' || *p>'9') return false;
        port = port*10+*p-'0';
        if (port>65535) return false;
    }
    return true;
}

bool target_ok(const Light &item)
{
    const char *name = item.alias;
    const char *id = item.entity;
    return *name && strchr(LETTERS,*name) && name[strlen(name)-1]!=' ' &&
        !name[strspn(name,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 -")] &&
        !strstr(name,"  ") && strcasecmp(name,"unknown") &&
        !strncmp(id,"light.",6) && id[6] && strchr(LOWER,id[6]) &&
        !id[6+strspn(id+6,"abcdefghijklmnopqrstuvwxyz0123456789_")] &&
        strcmp(id,"light.all") && strcmp(id,"light.none");
}

struct Credential {
    char value[2048]{};
    bool load() {
        return read_key(LE_AGENT_HOME_TOKEN,value,sizeof(value)) &&
            !value[strspn(value,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")];
    }
    ~Credential() {
        volatile char *p = value;
        for (size_t i=0;i<sizeof(value);++i) p[i] = 0;
    }
};

bool configured(Home &out)
{
    char body[4096];
    json_span entries[8];
    size_t count;
    if (!read_private_file(LE_AGENT_HOME,body,sizeof(body)) ||
        !Value(body).get("origin").string(out.origin) || !origin_ok(out.origin) ||
        !Value(body).get("lights").array(entries,count) || !count) return false;
    for (size_t i=0;i<count;++i) {
        auto &item = out.lights[i];
        if (!Value(entries[i]).get("alias").string(item.alias) ||
            !Value(entries[i]).get("entity").string(item.entity) || !target_ok(item)) return false;
        for (size_t j=0;j<i;++j)
            if (!strcasecmp(item.alias,out.lights[j].alias) ||
                !strcmp(item.entity,out.lights[j].entity)) return false;
    }
    out.count = count;
    return true;
}

bool request(Task &task, const Action &a, bool write, le_llm_http_response &reply)
{
    // Reload the exact light mapping and token after the final media
    // grant. A different but valid allowlist must not authorise an old ID.
    if (task.cancelled || (a.tool!=Tool::LightOn && a.tool!=Tool::LightOff) ||
        (write && !task.prepare_dispatch()) || !permits(a.tool)) return false;
    Home current;
    if (!configured(current) || strcmp(current.origin,a.origin)) return false;
    bool allowed = false;
    for (size_t i=0;i<current.count;++i) {
        const auto &light = current.lights[i];
        if (!strcmp(light.alias,a.target.alias) && !strcmp(light.entity,a.target.entity))
            allowed = true;
    }
    Credential token;
    if (!allowed || !token.load()) return false;
    le_llm_http_request req{};
    req.timeout_ms = 1800;
    if (write) {
        if (!task.claim_dispatch()) return false;
        strcpy(req.method,"POST");
        strcpy(req.content_type,"application/json");
        snprintf(req.url,sizeof(req.url),"%s/api/services/light/%s",a.origin,
                 a.tool==Tool::LightOn ? "turn_on" : "turn_off");
        snprintf(req.body,sizeof(req.body),"{\"entity_id\":\"%s\"}",a.target.entity);
    } else {
        strcpy(req.method,"GET");
        snprintf(req.url,sizeof(req.url),"%s/api/states/%s",a.origin,a.target.entity);
    }
    snprintf(req.authorization,sizeof(req.authorization),"Bearer %s",token.value);
    auto stopped = [](void *p)->int { return static_cast<Task *>(p)->cancelled.load(); };
    bool ok = le_llm_http_request_cancelable(task.curl,&req,stopped,&task,&reply)==0 &&
        reply.status>=200 && reply.status<300;
    volatile char *auth = req.authorization;
    for (size_t i=0;i<sizeof(req.authorization);++i) auth[i] = 0;
    return ok;
}
} // namespace

bool load_home(Home &out)
{
    Credential token;
    return configured(out) && token.load();
}

bool light_state(Task &task, const Action &a, bool &on)
{
    le_llm_http_response reply{};
    if (!request(task,a,false,reply)) return false;
    Value state(reply.body);
    if (!state.get("entity_id").is(a.target.entity)) return false;
    if (state.get("state").is("on")) on = true;
    else if (state.get("state").is("off")) on = false;
    else return false;
    return true;
}

bool light_command(Task &task, const Action &a)
{
    le_llm_http_response reply{};
    return request(task,a,true,reply);
}
} // namespace live
