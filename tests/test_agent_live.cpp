#include "agent_live.h"
extern "C" {
#include "json.h"
}
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace live;
int main()
{
    const char *offer = "v=0\r\na=sendrecv\r\n";
    char request[2048], sdp[SDP_SIZE];
    assert(!request_body(offer,request,16));
    assert(request_body(offer,request,sizeof(request)));
    assert(json_valid_object(request,strlen(request)));
    assert(json_get_text(request,"sdp",sdp,sizeof(sdp))==1 && !strcmp(sdp,offer));
    assert(strstr(request,"\"idle_timeout_s\":20") && strstr(request,"\"type\":\"speech\""));
    assert(!strstr(request,"delegation") && !strstr(request,"\"tools\""));
    auto parse = [&](const char *body) { return read_answer(body,strlen(body),sdp); };
    assert(parse("{\"session\":{\"id\":\"test\"},\"transport\":{\"type\":\"webrtc\","
                 "\"sdp\":\"v=0\\r\\na=sendrecv\\r\\n\"}}"));
    assert(!strcmp(sdp,offer));
    assert(!parse("{\"sdp\":\"v=0\\r\\n\"}"));
    assert(!parse("{\"transport\":{\"sdp\":\"v=0\\r\\n\",\"sdp\":\"bad\"}}"));
    assert(!parse("{\"error\":{\"message\":\"unauthorized\"}}"));

    Standby state{};
    state.first_deadline = 20000;
    assert(state.event("{\"type\":\"session.started\"}",50) && state.started);
    assert(!state.expired(19999,0) && state.expired(20000,0));
    assert(state.event("{\"type\":\"session.resumed\"}",4000));
    assert(!state.expired(45000,0));
    assert(state.event("{\"type\":\"session.paused\"}",46000));
    assert(!state.expired(46400,47000));
    assert(state.event("{\"type\":\"session.resumed\"}",46500));
    assert(!state.expired(68000,47000));
    assert(state.event("{\"type\":\"session.paused\"}",69000));
    assert(!state.expired(69299,47000) && state.expired(69300,47000));
    assert(!state.event("{\"type\":\"error\"}",70000));
    assert(!state.event("{\"type\":\"session.closed\"}",70000));

    char path[] = "agent-key-XXXXXX", key[32];
    int fd = mkstemp(path);
    assert(fd>=0 && write(fd,"fixture\n",8)==8);
    assert(read_key(path,key,sizeof(key)) && !strcmp(key,"fixture"));
    assert(!read_key(path,key,4));
    assert(!fchmod(fd,0644) && !read_key(path,key,sizeof(key)));
    assert(!fchmod(fd,0600) && write(fd,"extra",5)==5);
    assert(!read_key(path,key,sizeof(key)));
    close(fd);
    assert(!unlink(path) && !read_key(path,key,sizeof(key)));
    puts("agentd signalling, credential restrictions, first-speech and idle drain: ok");
}
