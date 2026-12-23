// Private, bounded recordings for completed calls. The Mac consumes a
// committed .json file and its same-named .wav, never a work in progress.
#define _POSIX_C_SOURCE 200809L
#include "agent_archive.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace archive {
constexpr size_t AUDIO_CAP = 64u<<20;
constexpr unsigned KEEP = 20;
constexpr int RATE = 16000;

void Recording::start(int socket, uint64_t id, uint64_t sample)
{
    fd = socket;
    capture = id;
    emitted = sample;
    stereo = static_cast<int16_t *>(calloc(MAX_FRAMES,2*sizeof(int16_t)));
}

void Recording::mic(uint64_t sample, const int16_t *pcm)
{
    // The transport may have a pre-wake history. Do not retain it on disk.
    if (!stereo || sample<emitted || sample-emitted!=frames ||
        frames>MAX_FRAMES-LISTENER_HOP) return;
    for (unsigned i=0;i<LISTENER_HOP;++i) stereo[2*(frames+i)] = pcm[i];
    unsigned hop = frames/LISTENER_HOP;
    if (present[hop/8] & (1u<<(hop%8))) rendered += LISTENER_HOP;
    frames += LISTENER_HOP;
}

void Recording::receive(void (*mark)(int, const char *, int))
{
    // No backpressure on the caller. An unsupported or interrupted tap
    // leaves the mic intact. Missing speaker periods stay silent.
    for (int budget=8;fd>=0 && budget;--budget) {
        ssize_t n = read(fd,reinterpret_cast<char *>(&block)+used,sizeof(block)-used);
        if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) return;
        if (n>0) {
            used += (size_t)n;
            if (used!=sizeof(block)) continue;
            used = 0;
        }
        if (n<=0 || block.magic!=CALL_RENDER_MAGIC || block.capture!=capture ||
            block.sample%LISTENER_HOP || (next && block.sample!=next) ||
            !block.call || block.call>CALL_CENTER || block.mode<CALL_FOLLOW ||
            block.mode>CALL_DISCOVERY || block.render>1 ||
            (block.mode==CALL_MIDDLE)!=(block.call==CALL_CENTER)) {
            close(fd);
            fd = -1;
            mark(frames/16,"speaker.disconnected",-1);
            return;
        }
        next = block.sample+LISTENER_HOP;
        if (block.sample<emitted || block.sample-emitted>MAX_FRAMES-LISTENER_HOP) continue;
        unsigned offset = (unsigned)(block.sample-emitted);
        if (mode!=block.mode || angle!=block.call) {
            static const char *const labels[] = {"","mic.follow","mic.hold","mic.center","mic.discovery"};
            mode = block.mode;
            angle = block.call;
            mark(offset>=LISTENER_HOP ? (offset-LISTENER_HOP)/16 : 0,
                 labels[mode],angle==CALL_CENTER ? -1 : 10*(angle-1));
        }
        if (stereo && block.render) {
            for (unsigned i=0;i<LISTENER_HOP;++i) stereo[2*(offset+i)+1] = block.speaker[i];
            // A speaker period can arrive ahead of the delayed call mic.
            // Count it exactly once, only when both sides have arrived.
            unsigned hop = offset/LISTENER_HOP;
            present[hop/8] |= 1u<<(hop%8);
            if (offset<frames) rendered += LISTENER_HOP;
        }
    }
}

void Recording::stop()
{
    if (fd>=0) close(fd);
    if (stereo) {
        volatile int16_t *p = stereo;
        for (unsigned i=0;i<2*MAX_FRAMES;++i) p[i] = 0;
        free(stereo);
    }
    *this = {};
}

static bool owned(const struct stat &s)
{
    return S_ISREG(s.st_mode) && s.st_nlink==1 && s.st_uid==geteuid() &&
        (s.st_mode&07777)==0600;
}

static int directory()
{
    constexpr char path[] = LE_AGENT_CONVERSATIONS ".d";
    struct stat st{};
    char parent[sizeof(path)];
    memcpy(parent,path,sizeof(path));
    char *end = strrchr(parent,'/');
    if (!end) return -1;
    *end = 0;
    if (lstat(parent,&st) || !S_ISDIR(st.st_mode) || st.st_uid!=geteuid() ||
        (st.st_mode&0022)) return -1;
    if (mkdir(path,0700) && errno!=EEXIST) return -1;
    int fd = open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) return -1;
    if (!fstat(fd,&st) && st.st_uid==geteuid() && (st.st_mode&07777)==0700) return fd;
    close(fd);
    return -1;
}

struct Name {
    char stem[64]{};
    bool parse(const char *name, const char *ext) {
        const char *p = name;
        for (int i=0;i<3;++i) {
            size_t n = strspn(p,"0123456789");
            if (!n || n>19 || (n>1 && *p=='0')) return false;
            p += n;
            if (i<2 && *p++!='-') return false;
        }
        if (strcmp(p,ext)) return false;
        memcpy(stem,name,(size_t)(p-name));
        stem[p-name] = 0;
        return true;
    }
    struct File { char text[80]; };
    File file(const char *suffix) const {
        File f{};
        snprintf(f.text,sizeof(f.text),"%s%s",stem,suffix);
        return f;
    }
    bool exists(int dir, const char *suffix) const {
        struct stat st{};
        return !fstatat(dir,file(suffix).text,&st,AT_SYMLINK_NOFOLLOW) || errno!=ENOENT;
    }
    bool move(int dir, const char *from, const char *to) const {
        struct stat st{};
        auto source = file(from);
        return !fstatat(dir,source.text,&st,AT_SYMLINK_NOFOLLOW) && owned(st) &&
            !exists(dir,to) && !renameat(dir,source.text,dir,file(to).text);
    }
    // Publish the audio before the descriptor. Readers discover only .json.
    bool publish(int dir) const {
        if (exists(dir,".pcm") && !move(dir,".pcm",".wav")) return false;
        return !fsync(dir) && move(dir,".ready",".json") && !fsync(dir);
    }
};

static DIR *scan(int dir)
{
    int fd = openat(dir,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd<0) return nullptr;
    DIR *result = fdopendir(fd);
    if (!result) close(fd);
    return result;
}

static void recover(int dir);

static bool space(int dir, size_t bytes)
{
    struct statvfs fs{};
    if (fstatvfs(dir,&fs) || !fs.f_frsize ||
        (uint64_t)fs.f_bavail<=((128u<<20)+bytes+262144)/fs.f_frsize) return false;
    DIR *d = scan(dir);
    if (!d) return false;
    unsigned count = 0;
    bool ok = true;
    for (;;) {
        errno = 0;
        auto item = readdir(d);
        if (!item) { if (errno) ok=false; break; }
        Name key;
        const char *name = item->d_name;
        if (!key.parse(name,".wav") && !key.parse(name,".pcm")) continue;
        struct stat st{};
        if (fstatat(dir,name,&st,AT_SYMLINK_NOFOLLOW)) {
            if (errno!=ENOENT) ok = false;
        } else if (!owned(st) || ++count>=KEEP || st.st_size<0 ||
                   (uint64_t)st.st_size>AUDIO_CAP-bytes) ok = false;
        else bytes += (size_t)st.st_size;
    }
    closedir(d);
    return ok;
}

// Keep the newest summaries and every one with audio waiting for the Mac.
// Prefer file modification time and use the call ID to break ties.
static void prune(int dir)
{
    DIR *d = scan(dir);
    if (!d) return;
    struct Recent { Name key; time_t modified; } recent[KEEP]{};
    unsigned n = 0;
    while (auto item = readdir(d)) {
        Recent candidate{};
        struct stat st{};
        if (!candidate.key.parse(item->d_name,".json") ||
            fstatat(dir,item->d_name,&st,AT_SYMLINK_NOFOLLOW) || !owned(st)) continue;
        candidate.modified = st.st_mtime;
        for (unsigned i=0;i<n;++i) {
            if (candidate.modified<recent[i].modified ||
                (candidate.modified==recent[i].modified &&
                 strcmp(candidate.key.stem,recent[i].key.stem)<=0)) continue;
            Recent tmp = recent[i];
            recent[i] = candidate;
            candidate = tmp;
        }
        if (n<KEEP) recent[n++] = candidate;
        else if (!candidate.key.exists(dir,".wav") && !candidate.key.exists(dir,".pcm"))
            (void)unlinkat(dir,candidate.key.file(".json").text,0);
    }
    closedir(d);
}

static bool write_all(int fd, const void *data, size_t size)
{
    auto p = static_cast<const char *>(data);
    while (size) {
        ssize_t n = write(fd,p,size);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static bool store(int dir, const char *name, const void *head, size_t first,
                  const void *tail = nullptr, size_t rest = 0)
{
    int fd = openat(dir,name,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if (fd<0) return false;
    bool ok = !fchmod(fd,0600) && write_all(fd,head,first) &&
        write_all(fd,tail,rest) && !fsync(fd);
    if (!close(fd) && ok) return true;
    if (!rest) unlinkat(dir,name,0); // Partial WAVs are recovered from .ready.
    return false;
}

static char body[128*1024];

// Make the loss durable before changing the file length. A second recovery
// must not mistake a padded final hop for a complete recording.
static bool shorten(int dir, const Name &key, char *tail, unsigned available, unsigned rendered)
{
    size_t prefix = (size_t)(tail-body);
    int size = snprintf(tail,sizeof(body)-prefix,
        ",\"audio_frames\":%u,\"rendered_frames\":%u,\"audio_status\":\"%s\"}\n",
        available,rendered<available ? rendered : available,available ? "partial" : "failed");
    auto part = key.file(".part");
    return size>0 && (size_t)size<sizeof(body)-prefix &&
        store(dir,part.text,body,prefix+(size_t)size) &&
        !renameat(dir,part.text,dir,key.file(".ready").text) && !fsync(dir);
}

// A durable .ready descriptor precedes the first audio byte. If we lost
// power during a write, keep complete PCM periods, round the final period
// up with silence and mark the clip as incomplete. Never replace a .wav.
static bool repair(int dir, const Name &key)
{
    if (key.exists(dir,".wav")) return key.publish(dir);
    auto ready = key.file(".ready");
    int fd = openat(dir,ready.text,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0) return false;
    struct stat st{};
    ssize_t n = !fstat(fd,&st) && owned(st) && st.st_size>0 && st.st_size<(off_t)sizeof(body) ?
        read(fd,body,(size_t)st.st_size) : -1;
    close(fd);
    if (n<=0 || n!=st.st_size) return false;
    body[n] = 0;
    char *tail = strstr(body,",\"audio_frames\":");
    unsigned frames = 0, rendered = 0;
    if (!tail || sscanf(tail,",\"audio_frames\":%u,\"rendered_frames\":%u,",&frames,&rendered)!=2 ||
        frames>MAX_FRAMES || frames%LISTENER_HOP || rendered>frames) return false;
    if (!frames && !key.exists(dir,".pcm")) return key.publish(dir);
    auto pcm = key.file(".pcm");
    int file = openat(dir,pcm.text,O_RDWR|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (file>=0) {
        if (fstat(file,&st) || !owned(st) || st.st_size<0 || st.st_size>44+4*(off_t)frames) {
            close(file);
            return false;
        }
        if (st.st_size>44) {
            constexpr unsigned period = 4*LISTENER_HOP;
            unsigned available = ((unsigned)st.st_size-44+period-1)/period*LISTENER_HOP;
            uint32_t bytes = 4*available, riff = bytes+36;
            // Repeat header repair even if a crash left exactly the new
            // number of frames on disk with the old RIFF lengths.
            bool ok = (st.st_size==44+4*(off_t)frames ||
                       shorten(dir,key,tail,available,rendered)) &&
                pwrite(file,&riff,4,4)==4 && pwrite(file,&bytes,4,40)==4 &&
                !ftruncate(file,44+bytes) && !fsync(file);
            close(file);
            return ok && key.publish(dir);
        } else {
            close(file);
            if (unlinkat(dir,pcm.text,0)) return false; // No audio samples.
        }
    } else if (errno!=ENOENT) return false;
    return shorten(dir,key,tail,0,0) && key.publish(dir);
}

static void recover(int dir)
{
    DIR *d = scan(dir);
    if (!d) return;
    // A discarded descriptor draft has no audio associated with it. The
    // preceding .ready, if any, is authoritative until the atomic rename.
    while (auto item = readdir(d)) {
        Name key;
        struct stat st{};
        if (key.parse(item->d_name,".part") &&
            (!key.exists(dir,".pcm") || key.exists(dir,".ready")) &&
            !fstatat(dir,item->d_name,&st,AT_SYMLINK_NOFOLLOW) && owned(st))
            (void)unlinkat(dir,item->d_name,0);
    }
    rewinddir(d);
    while (auto item = readdir(d)) {
        Name key;
        if (key.parse(item->d_name,".ready") && !key.exists(dir,".json")) (void)repair(dir,key);
    }
    closedir(d);
}

void recover()
{
    if (access(LE_AGENT_CONVERSATIONS ".d",F_OK)) return;
    int dir = directory();
    if (dir<0) return;
    recover(dir);
    prune(dir);
    close(dir);
}

bool save(const Entry &entry, const Recording &recording)
{
    Name key;
    snprintf(key.stem,sizeof(key.stem),"%lld-%lld-%lld",
             entry.started,entry.capture,entry.trigger);
    int dir = directory();
    if (dir<0) return false;
    recover(dir);
    if (recording.frames>MAX_FRAMES || entry.started<=0 || entry.capture<=0 || entry.trigger<0 ||
        key.exists(dir,".json") || key.exists(dir,".wav") || key.exists(dir,".ready") ||
        key.exists(dir,".pcm") || key.exists(dir,".part")) {
        close(dir);
        return false;
    }
    const char *status = entry.omit;
    uint32_t bytes = recording.frames*4;
    bool room = space(dir,bytes+44);
    if (!status && (!recording.stereo || !bytes)) status = "unavailable";
    if (!status && !room) status = "quota";
    bool audio = !status;
    unsigned rendered = recording.rendered<recording.frames ? recording.rendered : recording.frames;
    if (audio) status = rendered ? "stereo" : "mic";
    int n = snprintf(body,sizeof(body),
        "{\"v\":1,\"summary\":%s,\"deltas\":[%.*s],\"events\":[%.*s],"
        "\"events_dropped\":%u,\"audio_frames\":%u,\"rendered_frames\":%u,"
        "\"audio_status\":\"%s\"}\n",entry.summary,(int)entry.delta_bytes,entry.deltas,
        (int)entry.event_bytes,entry.events,entry.dropped,
        audio ? recording.frames : 0,audio ? rendered : 0,status);
    bool ready = n>0 && (size_t)n<sizeof(body) &&
        store(dir,key.file(".part").text,body,(size_t)n) && key.move(dir,".part",".ready");
    bool ok = ready && !fsync(dir);
    if (ok && audio) {
        // Both supported targets and the private PCM wire are little endian.
        const uint32_t wav[] = {0x46464952,36+bytes,0x45564157,0x20746d66,16,
            0x00020001,RATE,4*RATE,0x00100004,0x61746164,bytes};
        static_assert(sizeof(wav)==44);
        if (!store(dir,key.file(".pcm").text,wav,sizeof(wav),recording.stereo,bytes))
            ok = repair(dir,key);
        else ok = key.publish(dir);
    } else if (ok) ok = key.publish(dir);
    if (ok) prune(dir);
    close(dir);
    return ok;
}
} // namespace archive
