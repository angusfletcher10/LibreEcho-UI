/* The same private config pipe and curl executable as agentd's providers. */
#include "agent_live.h"
extern "C" {
#include "llm_http.h"
}
#include <stdio.h>
#include <string.h>

namespace live {
bool exchange(const char *curl_path, const char *offer, char *answer)
{
    le_llm_http_request request{};
    le_llm_http_response reply{};
    snprintf(request.method,sizeof(request.method),"POST");
    snprintf(request.url,sizeof(request.url),"https://api.openai.com/v1/live/sessions");
    snprintf(request.content_type,sizeof(request.content_type),"application/json");
    request.timeout_ms = 4500;
    constexpr char prefix[] = "Bearer ";
    constexpr size_t key_limit = 600;
    static_assert(sizeof(prefix)-1+key_limit<=sizeof(request.authorization));
    memcpy(request.authorization,prefix,sizeof(prefix));
    bool ok = request_body(offer,request.body,sizeof(request.body)) &&
        read_key(LE_AGENT_KEY,request.authorization+sizeof(prefix)-1,key_limit) &&
        le_llm_http_execute(curl_path,&request,nullptr,nullptr,&reply)==0 &&
        reply.status>=200 && reply.status<300 &&
        read_answer(reply.body,strlen(reply.body),answer);
    volatile char *auth = request.authorization;
    for (size_t i=0;i<sizeof(request.authorization);++i) auth[i] = 0;
    if (!ok) fprintf(stderr,"agentd: Live negotiation failed (HTTP %d)\n",reply.status);
    return ok;
}
} // namespace live
