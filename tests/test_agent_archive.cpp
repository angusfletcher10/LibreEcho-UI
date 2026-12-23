#include "agent_archive.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace archive;

static int changes;
static void watch(int ms, const char *type, int angle)
{
    if (!changes) {
        assert(ms==0 && !strcmp(type,"mic.follow") && angle==350);
    } else {
        assert(!strcmp(type,"speaker.disconnected"));
    }
    ++changes;
}

static void contains(const char *path, const char *text)
{
    char data[1024]{};
    int fd = open(path,O_RDONLY);
    assert(fd>=0 && read(fd,data,sizeof(data)-1)>0);
    assert(!close(fd) && strstr(data,text));
}

int main()
{
    int fds[2];
    assert(!pipe(fds) && !fcntl(fds[0],F_SETFL,O_NONBLOCK));
    Recording r;
    r.start(fds[0],1234,256);
    int16_t mic[256]{};
    mic[0] = 11;
    r.mic(0,mic); // discard pre-roll
    assert(r.frames==0);
    r.mic(256,mic);
    mic[0] = 22;
    r.mic(512,mic);
    CallRender b{};
    b.sample = 512;
    b.capture = 1234;
    b.magic = CALL_RENDER_MAGIC;
    b.call = 36;
    b.mode = CALL_FOLLOW;
    b.render = 1;
    b.speaker[0] = -222;
    const char *p = reinterpret_cast<const char *>(&b);
    assert(write(fds[1],p,17)==17);
    r.receive(watch);
    assert(!changes && !r.rendered);
    assert(write(fds[1],p+17,sizeof(b)-17)==(ssize_t)sizeof(b)-17);
    r.receive(watch);
    assert(changes==1 && r.rendered==256 && r.frames==512);
    b.sample += 256;
    assert(write(fds[1],p,sizeof(b))==(ssize_t)sizeof(b));
    r.receive(watch);
    assert(r.rendered==256); // Speaker beyond our last complete mic hop.
    b.capture = 1235;
    b.sample += 256;
    assert(write(fds[1],p,sizeof(b))==(ssize_t)sizeof(b));
    r.receive(watch);
    assert(changes==2 && r.fd<0 && r.rendered==256);
    close(fds[1]);

    Entry entry{1001,1234,0,"{}","","",0,0,0,nullptr};
    assert(!symlink(".","timeline.d") && !save(entry,r));
    assert(!unlink("timeline.d") && save(entry,r));
    const char *wave = "timeline.d/1001-1234-0.wav";
    const char *json = "timeline.d/1001-1234-0.json";
    int fd = open(wave,O_RDONLY);
    int16_t audio[1024];
    assert(fd>=0 && lseek(fd,44,SEEK_SET)==44);
    assert(read(fd,audio,sizeof(audio))==(ssize_t)sizeof(audio));
    assert(audio[0]==11 && audio[1]==0 && audio[512]==22 && audio[513]==-222);
    assert(!close(fd) && !save(entry,r));
    contains(json,"\"audio_status\":\"stereo\"");
    // Simulate a crash after fsync and before the commit marker.
    assert(!rename(wave,"timeline.d/1001-1234-0.pcm"));
    assert(!rename(json,"timeline.d/1001-1234-0.ready"));
    ++entry.started;
    assert(save(entry,r));
    assert(!access(wave,R_OK) && !access(json,R_OK));
    // Fail the descriptor replacement while the final hop is short. Recovery
    // must never present padding as a complete recording after a second try.
    const char *draft = "timeline.d/1001-1234-0.part";
    assert(!rename(wave,"timeline.d/1001-1234-0.pcm"));
    assert(!rename(json,"timeline.d/1001-1234-0.ready"));
    assert(!truncate("timeline.d/1001-1234-0.pcm",44+1500));
    assert(!mkdir(draft,0700));
    recover();
    assert(access(json,F_OK) && !rmdir(draft));
    recover();
    contains(json,"\"audio_status\":\"partial\"");
    contains(json,"\"audio_frames\":512");
    // An interrupted audio write still has a durable descriptor. Keep its
    // valid samples, adjust the WAV and show that the copy is incomplete.
    assert(!rename(wave,"timeline.d/1001-1234-0.pcm"));
    assert(!rename(json,"timeline.d/1001-1234-0.ready"));
    assert(!truncate("timeline.d/1001-1234-0.pcm",44+600));
    recover();
    contains(json,"\"audio_status\":\"partial\"");
    contains(json,"\"audio_frames\":256");
    fd = open(wave,O_RDONLY);
    uint32_t header[11];
    assert(fd>=0 && read(fd,header,44)==44);
    assert(header[1]==1060 && header[10]==1024);
    assert(lseek(fd,0,SEEK_END)==1068 && !close(fd));
    assert(!rename("timeline.d/1002-1234-0.json","timeline.d/1002-1234-0.ready"));
    assert(!unlink("timeline.d/1002-1234-0.wav"));
    recover();
    contains("timeline.d/1002-1234-0.json","\"audio_status\":\"failed\"");
    assert(!truncate(wave,64*1024*1024));
    for (int i=0;i<26;++i) {
        ++entry.started;
        assert(save(entry,r));
    }
    contains("timeline.d/1028-1234-0.json","\"audio_status\":\"quota\"");
    assert(access("timeline.d/1028-1234-0.wav",F_OK));
    assert(access("timeline.d/1003-1234-0.json",F_OK));
    assert(!access(wave,R_OK) && !access(json,R_OK));
    // A conflicting symlink cannot replace a private file or redirect output.
    assert(!symlink(wave,"timeline.d/1029-1234-0.json"));
    ++entry.started;
    assert(!save(entry,r));
    r.stop();
    puts("agentd call audio, partial taps, quota, recovery and file isolation: ok");
}
