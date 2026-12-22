/* Single-use HTTPS offer exchange. No URL, proxy or header overrides. */
#include "agent_live.h"
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace live {
namespace {
struct Response {
    char data[65536];
    size_t size;

    static size_t append(char *bytes, size_t width, size_t n, void *context)
    {
        auto &r = *static_cast<Response *>(context);
        if (!width || n>(sizeof(r.data)-r.size)/width) return 0;
        memcpy(r.data+r.size,bytes,width*n);
        r.size += width*n;
        return width*n;
    }
};
}

bool exchange(const char *offer, char *answer)
{
    static Response reply{};
    static char body[SDP_SIZE*2+1024];
    char auth[640] = "Authorization: Bearer ";
    size_t prefix = strlen(auth);
    if (!request_body(offer,body,sizeof(body)) ||
        !read_key(LE_AGENT_KEY,auth+prefix,sizeof(auth)-prefix)) return false;

    CURL *curl = curl_easy_init();
    if (!curl) return false;
    curl_slist *headers = curl_slist_append(nullptr,auth);
    curl_slist *both = headers ? curl_slist_append(headers,"Content-Type: application/json") : nullptr;
    long status = 0;
    const char *bundle = getenv("LE_AGENT_CA_BUNDLE");
    bool ok = both &&
        (!bundle || !curl_easy_setopt(curl,CURLOPT_CAINFO,bundle)) &&
        !curl_easy_setopt(curl,CURLOPT_URL,"https://api.openai.com/v1/live/sessions") &&
        !curl_easy_setopt(curl,CURLOPT_PROXY,"") &&
        !curl_easy_setopt(curl,CURLOPT_HTTPHEADER,both) &&
        !curl_easy_setopt(curl,CURLOPT_POSTFIELDS,body) &&
        !curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L) &&
        !curl_easy_setopt(curl,CURLOPT_TIMEOUT_MS,4500L) &&
        !curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,Response::append) &&
        !curl_easy_setopt(curl,CURLOPT_WRITEDATA,&reply) &&
        !curl_easy_perform(curl) &&
        !curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status) &&
        status>=200 && status<300 && read_answer(reply.data,reply.size,answer);
    curl_slist_free_all(both ? both : headers);
    curl_easy_cleanup(curl);
    if (!ok) fprintf(stderr,"agentd: Live negotiation failed (HTTP %ld)\n",status);
    return ok;
}
} // namespace live
