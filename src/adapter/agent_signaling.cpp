/* The same private config pipe and curl executable as agentd's providers. */
#include "agent_delegate.h"
extern "C" {
#include "llm_http.h"
}
#include <stdio.h>
#include <string.h>

namespace live {
static bool request_api(const char *curl_path, le_llm_http_request &request,
                        le_llm_http_response &reply, const char *path, Task *task)
{
    snprintf(request.method,sizeof(request.method),"POST");
    snprintf(request.url,sizeof(request.url),"https://api.openai.com/v1/%s",path);
    snprintf(request.content_type,sizeof(request.content_type),"application/json");
    request.timeout_ms = task ? 6500 : 4500;
    constexpr char prefix[] = "Bearer ";
    constexpr size_t key_limit = 600;
    static_assert(sizeof(prefix)-1+key_limit<=sizeof(request.authorization));
    memcpy(request.authorization,prefix,sizeof(prefix));
    auto stopped = [](void *p)->int { return static_cast<Task *>(p)->cancelled.load(); };
    bool ok = read_key(LE_AGENT_KEY,request.authorization+sizeof(prefix)-1,key_limit) &&
        le_llm_http_request_cancelable(curl_path,&request,task ? +stopped : nullptr,task,&reply)==0 &&
        reply.status>=200 && reply.status<300;
    volatile char *auth = request.authorization;
    for (size_t i=0;i<sizeof(request.authorization);++i) auth[i] = 0;
    return ok;
}

bool post(Task &task, Endpoint endpoint, const char *body, char *out, size_t capacity)
{
    le_llm_http_request request{};
    le_llm_http_response reply{};
    if (!body || strlen(body)>=sizeof(request.body)) return false;
    const char *resource = endpoint==Endpoint::Responses ? "responses" : "decisions";
    strcpy(request.body,body);
    if (!request_api(task.curl,request,reply,resource,&task) ||
        strlen(reply.body)>=capacity || task.cancelled) return false;
    strcpy(out,reply.body);
    return true;
}

bool exchange(const char *curl_path, const char *offer, char *answer)
{
    le_llm_http_request request{};
    le_llm_http_response reply{};
    bool ok = request_body(offer,request.body,sizeof(request.body)) &&
        request_api(curl_path,request,reply,"live/sessions",nullptr) &&
        read_answer(reply.body,strlen(reply.body),answer);
    if (!ok) fprintf(stderr,"agentd: Live negotiation failed (HTTP %d)\n",reply.status);
    return ok;
}
} // namespace live
