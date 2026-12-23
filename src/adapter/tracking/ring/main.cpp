/* Passive direction display for LibreEcho's 12-pixel ring. */
#include "../ring.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

constexpr int PIXELS = 12, TICK_MS = 48, STALE_MS = 250, FLASH_MS = 200;
constexpr size_t REPLY = 8192;
static volatile sig_atomic_t done;

static void stop(int) { done = 1; }

/* A descriptor that closes when it leaves scope. */
struct Socket {
    int fd;
    explicit Socket(int fd) : fd(fd) {}
    ~Socket() { if (fd >= 0) close(fd); }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
};

static int bind_private(const char *path)
{
    sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(a.sun_path)) { errno = ENAMETOOLONG; return -1; }
    strcpy(a.sun_path,path);
    char *slash = strrchr(a.sun_path,'/');
    if (!slash || slash == a.sun_path || !slash[1]) { errno = EINVAL; return -1; }
    *slash = 0;
    struct stat dir;
    if (lstat(a.sun_path,&dir)) return -1;
    if (!S_ISDIR(dir.st_mode) || dir.st_uid != geteuid() || (dir.st_mode & 077)) {
        errno = EACCES;
        return -1;
    }
    *slash = '/';
    int fd = socket(AF_UNIX,SOCK_DGRAM,0);
    if (fd < 0) return -1;
    if (fcntl(fd,F_SETFL,O_NONBLOCK) || bind(fd,(sockaddr *)&a,sizeof(a))) {
        close(fd);
        return -1;
    }
    return fd;
}

class Display {
public:
    int offset = 0, sign = 1;
    bool verbose = false;

    Display() { latest.count = RING_END; }
    /* False when the LED daemon's socket path cannot be an address. */
    bool led_socket(const char *path);
    void render(int64_t now);
    void receive(int fd);
    void release();

private:
    bool rpc(const char *cmd, const char *args, char out[REPLY]) const;
    int available(const char *status) const;
    const char *colour(int pixel, bool flash) const;

    sockaddr_un led = {};
    char owner[32] = "";
    bool active = false;
    RingUpdate latest = {};
    int64_t flash_until = 0;
};

bool Display::led_socket(const char *path)
{
    if (!*path || strlen(path) >= sizeof(led.sun_path)) return false;
    led.sun_family = AF_UNIX;
    strcpy(led.sun_path,path);
    snprintf(owner,sizeof(owner),"micd-ring-%ld",(long)getpid());
    return true;
}

/* A bounded local RPC. Keep partial or late replies out of the next frame. */
bool Display::rpc(const char *cmd, const char *args, char out[REPLY]) const
{
    char line[384];
    int len = snprintf(line,sizeof(line),"{\"v\":1,\"id\":1,\"cmd\":\"%s\",\"args\":%s}\n",
                       cmd,args);
    if (len < 0 || (size_t)len >= sizeof(line)) return false;
    Socket s(socket(AF_UNIX,SOCK_STREAM,0));
    if (s.fd < 0) return false;
    if (fcntl(s.fd,F_SETFL,O_NONBLOCK) ||
        connect(s.fd,(const sockaddr *)&led,sizeof(led)) ||
        write(s.fd,line,len) != len) return false;
    size_t used = 0;
    int64_t deadline = ring_now()+30;
    while (used < REPLY-1) {
        pollfd f = {};
        f.fd = s.fd;
        f.events = POLLIN;
        int left = (int)(deadline-ring_now());
        if (left <= 0 || poll(&f,1,left) != 1 || !(f.revents & POLLIN)) break;
        ssize_t got = read(s.fd,out+used,REPLY-1-used);
        if (got <= 0) break;
        used += (size_t)got;
        out[used] = 0;
        if (strchr(out,'\n'))
            return strchr(out,'\n') == out+used-1 && strstr(out,"\"ok\":true,") != nullptr;
    }
    return false;
}

/* Match the compact v1 status produced by ledd. Never take the ring away
 * from a system pattern, the volume meter, sleep lights or music. Returns
 * the brightness limit, or zero while the ring is not ours to use. */
int Display::available(const char *s) const
{
    char ours[72];
    snprintf(ours,sizeof(ours),"\"visualizer_owner\":\"%s\"",owner);
    if (!strstr(s,"\"visualizer_enabled\":true") ||
        !strstr(s,"\"visualizer_rgb_supported\":true") ||
        strstr(s,"\"listening_direction\":false") ||
        !strstr(s,"\"pattern_active\":false") ||
        !strstr(s,"\"meter_active\":false") ||
        !strstr(s,"\"animation_active\":false") ||
        strstr(s,"\"startup_animation_active\":true") ||
        strstr(s,"\"active\":true") || strstr(s,"\"asleep\":true") ||
        !(strstr(s,"\"visualizer_active\":false") || strstr(s,ours))) return 0;
    const char *field = strstr(s,"\"brightness\":");
    int limit = field ? atoi(field+13) : 0;
    const char *profile = strstr(s,"\"listening\":{");
    if (profile && (field = strstr(profile,"\"brightness\":"))) {
        int listening = atoi(field+13);
        if (listening < limit) limit = listening;
    }
    return limit > 0 && limit <= 100 ? limit : 0;
}

void Display::release()
{
    if (!active) return;
    char args[128], out[REPLY];
    snprintf(args,sizeof(args),"{\"action\":\"stop\",\"owner\":\"%s\"}",owner);
    rpc("visualizer",args,out);
    active = false;
    if (verbose) fprintf(stderr,"ring released\n");
}

/* The nearest pixel owns each direction. At a boundary (including the
 * front seam) light both neighbours. Green wins shared pixels. */
const char *Display::colour(int pixel, bool flash) const
{
    const char *blue = "6b98b3"; /* #99d9ff at 70% */
    const char *red = "ff0000", *green = "00ff00", *yellow = "ffff00";
    if (flash) return green;
    int center = (offset+sign*(30*pixel+45)+1080)%360;
    auto covers = [center](int angle) {
        int delta = abs(angle-center);
        return delta <= 15 || delta >= 345;
    };
    if (latest.call && latest.call != CALL_CENTER && covers(10*(latest.call-1)))
        return green;
    bool tracked = false;
    for (int i = 0; i < latest.count; ++i) {
        if (!covers(latest.angle[i])) continue;
        if (!latest.call && latest.focus == i+1) return green;
        tracked = true;
    }
    if (tracked) return red;
    return latest.call ? yellow : blue;
}

void Display::render(int64_t now)
{
    char out[REPLY], args[200], hex[6*PIXELS+1];
    int cap = 0;
    if (latest.count >= 0 && now-latest.sent_ms <= STALE_MS && rpc("status","{}",out))
        cap = available(out);
    if (!cap) {
        flash_until = 0;
        release();
        return;
    }
    bool flash = now < flash_until;
    for (int i = 0; i < PIXELS; ++i)
        memcpy(hex+6*i,colour(i,flash),6);
    hex[6*PIXELS] = 0;
    snprintf(args,sizeof(args),"{\"action\":\"rgb\",\"owner\":\"%s\","
             "\"brightness\":%d,\"pixels\":\"%s\"}",owner,cap,hex);
    active = true;
    if (rpc("visualizer",args,out) && strstr(out,"\"accepted\":true")) {
        if (verbose)
            fprintf(stderr,"sources=%d focus=%d flash=%d pixels=%s brightness=%d\n",
                    latest.count,latest.focus,flash,hex,cap);
    } else release();
}

void Display::receive(int fd)
{
    /* Drain to the newest snapshot without losing a wake in the middle. */
    for (int n = 0; n < 32; ++n) {
        unsigned char buf[sizeof(RingUpdate)+1];
        ssize_t size = recv(fd,buf,sizeof(buf),0);
        if (size < 0) break;
        if (size != sizeof(RingUpdate) && size != offsetof(RingUpdate,call)) continue;
        RingUpdate p = {};
        memcpy(&p,buf,size);
        if (p.version != (size == sizeof(p) ? RING_V3 : RING_V2)) continue;
        int64_t now = ring_now();
        if (p.count < RING_END || p.count > SOURCES || p.reserved ||
            p.call < CALL_IDLE || p.call > CALL_CENTER ||
            p.focus < 0 || (p.focus && p.focus > p.count) ||
            (p.wake != 0 && p.wake != 1) || p.sent_ms > now ||
            p.sent_ms < now-STALE_MS || p.sent_ms < latest.sent_ms) continue;
        bool valid = true;
        for (int j = 0; j < p.count; ++j)
            if (p.angle[j] < 0 || p.angle[j] >= 360) valid = false;
        if (!valid) continue;
        if (p.call || p.count == RING_END || p.sent_ms-latest.sent_ms > STALE_MS)
            flash_until = 0;
        latest = p;
        if (p.count == RING_END) release();
        else if (p.wake && !p.call) flash_until = p.sent_ms + FLASH_MS;
    }
}

static int usage()
{
    fputs("usage: ringd --socket PRIVATE_DIR/ring.sock [--led PATH] "
          "[--offset DEGREES] [--reverse] [--verbose]\n",stderr);
    return 2;
}

int main(int argc, char **argv)
{
    Display d;
    const char *path = nullptr, *led = "/run/libreecho/led.sock";
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i],"--reverse")) d.sign = -1;
        else if (!strcmp(argv[i],"--verbose")) d.verbose = true;
        else if (i+1 == argc) return usage();
        else if (!strcmp(argv[i],"--socket")) path = argv[++i];
        else if (!strcmp(argv[i],"--led")) led = argv[++i];
        else if (!strcmp(argv[i],"--offset")) {
            char *end;
            long value = strtol(argv[++i],&end,10);
            if (!*argv[i] || *end || value < -359 || value > 359) return usage();
            d.offset = (int)value;
        } else return usage();
    }
    if (!path || !d.led_socket(led)) return usage();
    signal(SIGPIPE,SIG_IGN);
    signal(SIGINT,stop);
    signal(SIGTERM,stop);
    umask(077);
    Socket input(bind_private(path));
    if (input.fd < 0) { perror("ringd socket"); return 1; }
    int64_t next = ring_now();
    while (!done) {
        int64_t now = ring_now();
        if (now >= next) {
            d.render(now);
            next = now+TICK_MS;
        }
        pollfd f = {};
        f.fd = input.fd;
        f.events = POLLIN;
        int wait = (int)(next-ring_now());
        if (poll(&f,1,wait > 0 ? wait : 0) < 0 && errno != EINTR) break;
        if (f.revents & POLLIN) d.receive(input.fd);
    }
    d.release();
    unlink(path);
    return 0;
}
