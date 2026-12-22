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

static int ready(int fd, short event, int ms)
{
    struct pollfd p = {.fd = fd, .events = event};
    return poll(&p,1,ms) == 1 && (p.revents & event);
}

/* Same two mute authorities as LibreEcho buttond. Fail closed on a missing
 * latch, timeout, truncated response or an unknown software mute state. */
int capture_permitted(void)
{
    int fd = open(PATH_ROOT "/sys/devices/platform/amz_privacy/privacy_state",O_RDONLY);
    if (fd < 0)
        fd = open(PATH_ROOT "/sys/devices/platform/amz-privacy/privacy_state",O_RDONLY);
    if (fd < 0) return 0;
    char buf[4096];
    ssize_t n = read(fd,buf,sizeof(buf));
    close(fd);
    if (!((n == 1 || (n == 2 && buf[1] == '\n')) && buf[0] == '0')) return 0;

    struct sockaddr_un addr = {.sun_family = AF_UNIX,
        .sun_path = PATH_ROOT "/run/libreecho/audio.sock"};
    fd = socket(AF_UNIX,SOCK_STREAM,0);
    if (fd < 0) return 0;
    int ok = 0;
    const char query[] = "{\"v\":1,\"id\":1,\"cmd\":\"status\",\"args\":{}}\n";
    if (fcntl(fd,F_SETFL,O_NONBLOCK) < 0 ||
        connect(fd,(struct sockaddr *)&addr,sizeof(addr)) < 0 ||
        write(fd,query,sizeof(query)-1) != (ssize_t)sizeof(query)-1) goto done;
    size_t used = 0;
    for (int part = 0; part < 4 && used < sizeof(buf)-1; part++) {
        if (!ready(fd,POLLIN,25)) goto done;
        n = read(fd,buf+used,sizeof(buf)-1-used);
        if (n <= 0) goto done;
        used += n;
        buf[used] = '\0';
        if (strchr(buf,'\n')) {
            const char *flag = strstr(buf,"\"muted\"");
            const char unmuted[] = "\"muted\":false";
            ok = used >= 3 && buf[0] == '{' && buf[used-2] == '}' &&
                strchr(buf,'\n') == buf+used-1 && strstr(buf,"\"ok\":true,") &&
                !strstr(buf,"\"ok\":false") && flag && !strstr(flag+1,"\"muted\"") &&
                !strncmp(flag,unmuted,sizeof(unmuted)-1) &&
                (flag[sizeof(unmuted)-1] == ',' || flag[sizeof(unmuted)-1] == '}');
            break;
        }
    }
done:
    close(fd);
    return ok;
}

int capture_start(Capture *c, const char *binary)
{
    int fds[2];
    if (!capture_permitted()) {
        fputs("Capture refused: muted or mute state unavailable.\n",stderr);
        return -1;
    }
    if (pipe(fds)) { perror("pipe"); return -1; }
    c->pid = fork();
    if (!c->pid) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(126);
        close(fds[1]);
        /* LibreEcho's tinycap streams headerless packed 24-bit words. */
        execl(binary, "tinycap", "--", "-D","0","-d","24","-c","9","-r","16000",
              "-b","24","-p","640","-n","4",(char *)NULL);
        perror("tinycap");
        _exit(127);
    }
    close(fds[1]);
    if (c->pid < 0) { close(fds[0]); perror("fork"); return -1; }
    c->fd = fds[0];
    return 0;
}

int capture_read(Capture *c, uint8_t *dest, int size)
{
    if (!ready(c->fd,POLLIN,1200)) return -1;
    ssize_t n = read(c->fd,dest,size);
    if (n <= 0) return -1;
    if (!capture_permitted()) {
        fputs("Mute engaged or status unavailable. Discarding session.\n",stderr);
        return -1;
    }
    return (int)n;
}

void capture_stop(Capture *c)
{
    close(c->fd);
    kill(c->pid,SIGTERM);
    for (int i = 0; i < 25; i++) {
        if (waitpid(c->pid,NULL,WNOHANG) == c->pid) return;
        nanosleep(&(struct timespec){.tv_nsec=10000000},NULL);
    }
    kill(c->pid,SIGKILL);
    while (waitpid(c->pid,NULL,0) < 0 && errno == EINTR) {}
}
