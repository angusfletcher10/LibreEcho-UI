#define _POSIX_C_SOURCE 200809L
#include "capture.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_ROOT
#define PATH_ROOT ""
#endif

static bool ready(int fd, short event, int ms)
{
    pollfd p = {};
    p.fd = fd;
    p.events = event;
    return poll(&p,1,ms) == 1 && (p.revents & event);
}

/* Ask LibreEcho's audio service on a connected, nonblocking socket. */
static bool software_unmuted(int fd)
{
    char buf[4096];
    const char query[] = "{\"v\":1,\"id\":1,\"cmd\":\"status\",\"args\":{}}\n";
    if (write(fd,query,sizeof(query)-1) != (ssize_t)sizeof(query)-1) return false;
    size_t used = 0;
    for (int part = 0; part < 4 && used < sizeof(buf)-1; part++) {
        if (!ready(fd,POLLIN,25)) return false;
        ssize_t n = read(fd,buf+used,sizeof(buf)-1-used);
        if (n <= 0) return false;
        used += n;
        buf[used] = '\0';
        if (strchr(buf,'\n')) {
            const char *flag = strstr(buf,"\"muted\"");
            const char unmuted[] = "\"muted\":false";
            return used >= 3 && buf[0] == '{' && buf[used-2] == '}' &&
                strchr(buf,'\n') == buf+used-1 && strstr(buf,"\"ok\":true,") &&
                !strstr(buf,"\"ok\":false") && flag && !strstr(flag+1,"\"muted\"") &&
                !strncmp(flag,unmuted,sizeof(unmuted)-1) &&
                (flag[sizeof(unmuted)-1] == ',' || flag[sizeof(unmuted)-1] == '}');
        }
    }
    return false;
}

/* Same two mute authorities as LibreEcho buttond. Fail closed on a missing
 * latch, timeout, truncated response or an unknown software mute state. */
bool capture_permitted()
{
    int fd = open(PATH_ROOT "/sys/devices/platform/amz_privacy/privacy_state",O_RDONLY);
    if (fd < 0)
        fd = open(PATH_ROOT "/sys/devices/platform/amz-privacy/privacy_state",O_RDONLY);
    if (fd < 0) return false;
    char latch[4096];
    ssize_t n = read(fd,latch,sizeof(latch));
    close(fd);
    if (!((n == 1 || (n == 2 && latch[1] == '\n')) && latch[0] == '0')) return false;

    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    static const char path[] = PATH_ROOT "/run/libreecho/audio.sock";
    static_assert(sizeof(path) <= sizeof(addr.sun_path), "audio socket path");
    memcpy(addr.sun_path,path,sizeof(path));
    fd = socket(AF_UNIX,SOCK_STREAM,0);
    if (fd < 0) return false;
    bool ok = fcntl(fd,F_SETFL,O_NONBLOCK) >= 0 &&
        connect(fd,(sockaddr *)&addr,sizeof(addr)) >= 0 && software_unmuted(fd);
    close(fd);
    return ok;
}

int Capture::start(const char *binary)
{
    int fds[2];
    if (!capture_permitted()) {
        fputs("Capture refused: muted or mute state unavailable.\n",stderr);
        return -1;
    }
    if (pipe(fds)) { perror("pipe"); return -1; }
    pid = fork();
    if (!pid) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(126);
        close(fds[1]);
        /* LibreEcho's tinycap streams headerless packed 24-bit words. */
        execl(binary, "tinycap", "--", "-D","0","-d","24","-c","9","-r","16000",
              "-b","24","-p","640","-n","4",(char *)nullptr);
        perror("tinycap");
        _exit(127);
    }
    close(fds[1]);
    if (pid < 0) { close(fds[0]); perror("fork"); return -1; }
    fd = fds[0];
    return 0;
}

int Capture::read(uint8_t *dest, int size)
{
    if (!ready(fd,POLLIN,1200)) return -1;
    ssize_t n = ::read(fd,dest,size);
    if (n <= 0) return -1;
    if (!capture_permitted()) {
        fputs("Mute engaged or status unavailable. Discarding session.\n",stderr);
        return -1;
    }
    return (int)n;
}

void Capture::stop()
{
    if (fd < 0) return;
    close(fd);
    fd = -1;
    kill(pid,SIGTERM);
    for (int i = 0; i < 25; i++) {
        if (waitpid(pid,nullptr,WNOHANG) == pid) return;
        timespec pause = {};
        pause.tv_nsec = 10000000;
        nanosleep(&pause,nullptr);
    }
    kill(pid,SIGKILL);
    while (waitpid(pid,nullptr,0) < 0 && errno == EINTR) {}
}
