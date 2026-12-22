#define _POSIX_C_SOURCE 200809L
#include "detect.h"
#include "stock.h"
#include "../capture.h"
#include "../ring.h"
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t done;

static void stop(int sig)
{
    (void)sig;
    done=1;
}

/* Send one compact v1 request to micd on its own connection. */
static FILE *request(const char *path, const char *cmd, int finite)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path)) return NULL;
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    struct timeval limit = {.tv_sec=1};
    if ((!finite || !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit))) &&
        !connect(fd, (struct sockaddr *)&addr, sizeof(addr)) &&
        write(fd, cmd, strlen(cmd)) == (ssize_t)strlen(cmd)) {
        FILE *file = fdopen(fd, "rb");
        if (file) return file;
    }
    close(fd);
    return NULL;
}

static int hold(void *path, int id, unsigned ms)
{
    char cmd[128];
    snprintf(cmd,sizeof(cmd),"{\"v\":1,\"id\":1,\"cmd\":\"hold_source\","
             "\"args\":{\"id\":%d,\"ms\":%u}}\n",id,ms);
    FILE *reply = request(path,cmd,1);
    if (!reply) return -1;
    int ok = fgetc(reply) == 1;
    fclose(reply);
    return ok ? 0 : -1;
}

static int read_packet(FILE *in, Listener *p, uint64_t expected)
{
    size_t got = fread(p, 1, sizeof(*p), in);
    if (!got && feof(in)) return 0;
    if (got != sizeof(*p) || p->version != LISTENER_V1 ||
        (expected && p->sample != expected) || p->sample%LISTENER_HOP ||
        p->count < 0 || p->count > SOURCES || p->bearing < 0 || p->bearing >= 360) return -1;
    for (int i = 0; i < 3; i++) if (p->growth[i] > 36) return -1;
    for (int i = 0; i < p->count; ++i) {
        if (p->id[i] <= 0 || p->angle[i] < 0 || p->angle[i] >= 360) return -1;
        for (int j = 0; j < i; ++j) if (p->id[i] == p->id[j]) return -1;
    }
    return 1;
}

/* Optional ringd publisher. Only metadata, with no blocking connect or
 * reply. A missing or busy display must never add backpressure to the
 * inference queue. */
typedef struct {
    int fd;
    struct sockaddr_un address;
    RingUpdate latest;
} Display;

static void display_open(Display *r, const char *path)
{
    r->fd = -1;
    if (!path) return;
    r->address.sun_family = AF_UNIX;
    strcpy(r->address.sun_path,path);
    r->latest.version = RING_V2;
    r->fd = socket(AF_UNIX,SOCK_DGRAM,0);
    if (r->fd < 0 || fcntl(r->fd,F_SETFL,O_NONBLOCK)) {
        if (r->fd >= 0) close(r->fd);
        r->fd = -1;
        fputs("waked: directional display unavailable\n",stderr);
    }
}

static void display_send(Display *r, int wake)
{
    if (r->fd < 0) return;
    r->latest.wake = wake;
    r->latest.sent_ms = ring_now();
    (void)sendto(r->fd,&r->latest,sizeof(r->latest),0,
                 (struct sockaddr *)&r->address,sizeof(r->address));
}

/* Snapshot the tracked bearings roughly every 48 ms, and whenever the
 * count or the highlighted source changes. */
static void display_tracks(Display *r, const Listener *p, int focus)
{
    if (r->fd < 0) return;
    int change = r->latest.count != p->count || r->latest.focus != focus;
    r->latest.focus = focus;
    r->latest.count = p->count;
    for (int i = 0; i < SOURCES; ++i)
        r->latest.angle[i] = i < p->count ? p->angle[i] : 0;
    if (change || p->sample%(3*LISTENER_HOP) == 0) display_send(r,0);
}

/* The socket reader must keep up while a model block is being scored.
 * Fail closed on overflow. A disconnect (including mute) discards queued
 * audio and any wake still being computed. */
enum { CAPACITY = 64 };
typedef struct {
    Detector *detector;
    Stock *stock;
    Display display;
    Listener queue[CAPACITY];
    int64_t arrival[CAPACITY];
    Focus standalone;
    uint64_t next_sample;
    int head, count, closed;
    pthread_mutex_t lock;
    pthread_cond_t ready;
    int stats;
    unsigned peak, maximum_ms;
    uint64_t received, processed, over_period;
} Live;

static void *consume(void *opaque)
{
    Live *live = opaque;
    pthread_mutex_lock(&live->lock);
    while (!live->closed) {
        if (!live->count) {
            pthread_cond_wait(&live->ready, &live->lock);
            continue;
        }
        Listener p = live->queue[live->head];
        int64_t arrival = live->arrival[live->head];
        live->head = (live->head+1)%CAPACITY;
        --live->count;
        detector_backlog(live->detector,live->count);
        pthread_mutex_unlock(&live->lock);
        Detection wake;
        int woke = detector_feed(live->detector, &p, &wake);
        pthread_mutex_lock(&live->lock);
        if (live->stats) {
            unsigned ms = (unsigned)(ring_now()-arrival);
            if (ms > live->maximum_ms) live->maximum_ms = ms;
            live->over_period += ms > 80;
            ++live->processed;
        }
        if (live->closed) continue;
        if (live->stock) stock_processed(live->stock,woke ? &wake : NULL);
        if (woke) {
            char line[256];
            detection_json(&wake,line);
            if (!live->stock)
                live->standalone = wake_focus(wake.source_id,live->next_sample);
            /* The next capture hop resolves the new ID against live slots. */
            live->display.latest.focus = 0;
            display_send(&live->display,1);
            fputs(line, stdout);
            fflush(stdout);
        }
    }
    pthread_mutex_unlock(&live->lock);
    return NULL;
}

static int listen_live(Detector *d, FILE *in, int stats, const char *ring, Stock *stock)
{
    Live live = {.lock=PTHREAD_MUTEX_INITIALIZER, .ready=PTHREAD_COND_INITIALIZER};
    live.detector = d;
    live.stock = stock;
    live.stats = stats;
    display_open(&live.display,ring);
    pthread_t worker;
    if (pthread_create(&worker, NULL, consume, &live)) {
        if (live.display.fd >= 0) close(live.display.fd);
        return -1;
    }
    Listener p;
    int rc;
    for (uint64_t sample = 0;; sample = p.sample+LISTENER_HOP) {
        rc = read_packet(in, &p, sample);
        pthread_mutex_lock(&live.lock);
        if (done) rc=0;
        if (live.count == CAPACITY) {
            fputs("waked: inference queue overrun\n", stderr);
            rc = -1;
        }
        if (rc <= 0) {
            live.closed = 1;
            live.display.latest.count = RING_END;
            live.display.latest.focus = 0;
            display_send(&live.display,0);
            if (stock) stock_disconnect(stock);
        } else {
            int slot = stock ? stock_service(stock,&p) : focus_slot(live.standalone,&p);
            live.next_sample = p.sample + LISTENER_HOP;
            display_tracks(&live.display,&p,slot);
            int tail = (live.head+live.count)%CAPACITY;
            live.queue[tail] = p;
            if (stats) {
                live.arrival[tail] = ring_now();
                ++live.received;
                if ((unsigned)live.count+1 > live.peak) live.peak = live.count+1;
            }
            ++live.count;
        }
        pthread_cond_signal(&live.ready);
        pthread_mutex_unlock(&live.lock);
        if (rc <= 0) break;
    }
    pthread_join(worker, NULL);
    pthread_cond_destroy(&live.ready);
    pthread_mutex_destroy(&live.lock);
    if (live.display.fd >= 0) close(live.display.fd);
    if (stats) {
        Work w = detector_work(d);
        fprintf(stderr,"received=%" PRIu64 " processed=%" PRIu64 " peak_queue=%u "
                "max_ms=%u over_80ms=%" PRIu64 " discovery=%" PRIu64
                " extra=%" PRIu64 " starts=%" PRIu64 " guarded=%" PRIu64 "\n",
                live.received,live.processed,live.peak,live.maximum_ms,live.over_period,
                w.discovery,w.extra,w.starts,w.guarded);
    }
    return rc;
}

int main(int argc, char **argv)
{
    char *library = NULL, *directory = NULL, *path = NULL;
    const char *ring = NULL, *endpoint = NULL;
    int stats = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--stats")) { stats = 1; continue; }
        if (i+1 == argc) goto usage;
        if (!strcmp(argv[i], "--socket")) path = argv[i+1];
        else if (!strcmp(argv[i], "--libreecho")) endpoint = argv[i+1];
        else if (!strcmp(argv[i], "--ring")) {
            ring = argv[i+1];
            if (!*ring || strlen(ring) >= sizeof(((struct sockaddr_un *)0)->sun_path)) goto usage;
        }
        else if (!strcmp(argv[i], "--runtime")) library = argv[i+1];
        else if (!strcmp(argv[i], "--models")) directory = argv[i+1];
        else goto usage;
        ++i;
    }
    if (!library || !directory || !path) goto usage;
    signal(SIGPIPE, SIG_IGN);
    if (endpoint) {
        umask(077);
        signal(SIGINT,stop);
        signal(SIGTERM,stop);
    }
    Model *model = model_open(library, directory);
    if (!model) return 1;
    Stock *stock = endpoint ? stock_open(endpoint) : NULL;
    if (endpoint && !stock) { perror("wakeword socket"); model_close(model); return 1; }
    int rc = -1;
    do {
        /* Stay available for health checks during mute. Start with fresh
         * temporal state and a new audio session on unmute. */
        while (stock && !done && !capture_permitted()) {
            for (int i=0; i<5 && !done; i++) {
                stock_service(stock,NULL);
                nanosleep(&(struct timespec){.tv_nsec=50000000},NULL);
            }
        }
        if (done) { rc=0; break; }
        Detector *d = detector_new(model, hold, path);
        if (!d) { rc=-1; break; }
        FILE *in = request(path, "{\"v\":1,\"id\":1,\"cmd\":\"subscribe_listener\",\"args\":{}}\n", 0);
        if (!in) { detector_free(d); rc=-1; break; }
        rc = listen_live(d, in, stats, ring, stock);
        fclose(in);
        detector_free(d);
    } while (stock && !done && !capture_permitted());
    if (rc) fputs("waked: stream failure\n", stderr);
    stock_close(stock);
    model_close(model);
    return rc ? 1 : 0;
usage:
    fputs("usage: waked --runtime LIB --models DIR --socket PATH [--ring PATH] "
          "[--libreecho PATH] [--stats]\n", stderr);
    return 2;
}
