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

static int history(void *path, uint64_t end, int n, int angle, int16_t *out)
{
    char cmd[192];
    snprintf(cmd, sizeof(cmd), "{\"v\":1,\"id\":1,\"cmd\":\"get_history\","
        "\"args\":{\"samples\":%d,\"azimuth\":%d,\"end\":%" PRIu64 "}}\n", n, angle, end);
    FILE *reply = request(path, cmd, 1);
    if (!reply) return -1;
    int count = (int)fread(out, sizeof(*out), n, reply);
    fclose(reply);
    return count;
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

/* The socket reader must keep up during a burst of retrospective work.
 * Fail closed on overflow. A disconnect (including mute) discards queued
 * audio and any wake still being computed. */
enum { CAPACITY = 64 };
typedef struct {
    Detector *detector;
    Stock *stock;
    Listener queue[CAPACITY];
    int64_t arrival[CAPACITY];
    unsigned peak, maximum_ms;
    uint64_t received, processed, over_period;
    int stats;
    int ring;
    struct sockaddr_un address;
    RingUpdate latest;
    Focus standalone;
    uint64_t next_sample;
    pthread_mutex_t lock;
    pthread_cond_t ready;
    int head, count, closed;
} Live;

/* Publish only metadata, with no blocking connect or reply. A missing or
 * busy display must never add backpressure to the inference queue. */
static void publish(Live *live, int wake)
{
    if (live->ring < 0) return;
    live->latest.wake = wake;
    live->latest.sent_ms = ring_now();
    (void)sendto(live->ring,&live->latest,sizeof(live->latest),0,
                 (struct sockaddr *)&live->address,sizeof(live->address));
}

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
        char event[256];
        detector_feed(live->detector, &p, event);
        pthread_mutex_lock(&live->lock);
        if (live->stats) {
            unsigned ms = (unsigned)(ring_now()-arrival);
            if (ms > live->maximum_ms) live->maximum_ms = ms;
            live->over_period += ms > 80;
            ++live->processed;
        }
        if (live->closed) break;
        Detection hit = detector_last(live->detector);
        if (live->stock) stock_processed(live->stock,*event ? &hit : NULL);
        if (*event) {
            if (!live->stock)
                live->standalone = wake_focus(hit.source_id,live->next_sample);
            /* The next capture hop resolves the new ID against live slots. */
            live->latest.focus = 0;
            publish(live,1);
            fputs(event, stdout);
            fflush(stdout);
        }
    }
    pthread_mutex_unlock(&live->lock);
    return NULL;
}

static int listen_live(Detector *d, FILE *in, int stats, const char *path, Stock *stock)
{
    Live live = {.lock=PTHREAD_MUTEX_INITIALIZER, .ready=PTHREAD_COND_INITIALIZER};
    live.detector = d;
    live.stock = stock;
    live.stats = stats;
    live.ring = -1;
    if (path) {
        live.address.sun_family = AF_UNIX;
        strcpy(live.address.sun_path,path);
        live.latest.version = RING_V2;
        live.ring = socket(AF_UNIX,SOCK_DGRAM,0);
        if (live.ring < 0 || fcntl(live.ring,F_SETFL,O_NONBLOCK)) {
            if (live.ring >= 0) close(live.ring);
            live.ring = -1;
            fputs("waked: directional display unavailable\n",stderr);
        }
    }
    pthread_t worker;
    if (pthread_create(&worker, NULL, consume, &live)) {
        if (live.ring >= 0) close(live.ring);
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
            live.latest.count = RING_END;
            live.latest.focus = 0;
            publish(&live,0);
            if (stock) stock_disconnect(stock);
        } else {
            int slot = stock ? stock_service(stock,&p) : focus_slot(live.standalone,&p);
            if (live.ring >= 0) {
                live.next_sample = p.sample + LISTENER_HOP;
                int change = live.latest.count != p.count || live.latest.focus != slot;
                live.latest.focus = slot;
                live.latest.count = p.count;
                for (int i = 0; i < SOURCES; ++i)
                    live.latest.angle[i] = i < p.count ? p.angle[i] : 0;
                if (change || p.sample%(3*LISTENER_HOP) == 0) publish(&live,0);
            }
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
    if (live.ring >= 0) close(live.ring);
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
    Mode mode = COMBINED;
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
        else if (!strcmp(argv[i], "--mode")) {
            if (!parse_mode(argv[i+1], &mode)) goto usage;
        }
        else goto usage;
        ++i;
    }
    if (!library || !directory || !path || (endpoint && mode!=HYBRID)) goto usage;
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
        Detector *d = detector_new(model, mode, history, path);
        if (!d) { rc=-1; break; }
        detector_set_hold(d,hold);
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
    fputs("usage: waked --runtime LIB --models DIR --socket PATH "
          "[--mode combined|full|tracks|replay|center|spatial|hybrid] [--ring PATH] "
          "[--libreecho PATH (hybrid only)] [--stats]\n", stderr);
    return 2;
}
