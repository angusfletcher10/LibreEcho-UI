#include "detect.h"
#include "stock.h"
#include "../capture.h"
#include "../ring.h"
#include <condition_variable>
#include <exception>
#include <system_error>
#include <fcntl.h>
#include <inttypes.h>
#include <mutex>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

static volatile sig_atomic_t done;

static void stop(int)
{
    done=1;
}

struct Close { void operator()(FILE *file) const { fclose(file); } };
using File = std::unique_ptr<FILE, Close>;

/* Send one compact v1 request to micd on its own connection. */
static File request(const char *path, const char *cmd, bool finite)
{
    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) return nullptr;
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return nullptr;
    timeval limit = {};
    limit.tv_sec = 1;
    if ((!finite || !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit))) &&
        !connect(fd, (sockaddr *)&addr, sizeof(addr)) &&
        write(fd, cmd, strlen(cmd)) == (ssize_t)strlen(cmd)) {
        FILE *file = fdopen(fd, "rb");
        if (file) return File(file);
    }
    close(fd);
    return nullptr;
}

static bool hold(const char *path, int id, unsigned ms)
{
    char cmd[128];
    snprintf(cmd,sizeof(cmd),"{\"v\":1,\"id\":1,\"cmd\":\"hold_source\","
             "\"args\":{\"id\":%d,\"ms\":%u}}\n",id,ms);
    File reply = request(path,cmd,true);
    return reply && fgetc(reply.get()) == 1;
}

static int read_packet(FILE *in, Listener *p, uint64_t expected)
{
    size_t got = fread(p, 1, sizeof(*p), in);
    if (!got && feof(in)) return 0;
    if (got != sizeof(*p) || p->version != LISTENER_V1 ||
        (expected && p->sample != expected) || p->sample%LISTENER_HOP ||
        p->count < 0 || p->count > SOURCES || p->bearing < 0 || p->bearing >= 360) return -1;
    if (p->call > CALL_CENTER) return -1;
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
class Display {
public:
    explicit Display(const char *path)
    {
        if (!path) return;
        address.sun_family = AF_UNIX;
        strcpy(address.sun_path,path);
        latest.version = RING_V3;
        fd = socket(AF_UNIX,SOCK_DGRAM,0);
        if (fd < 0 || fcntl(fd,F_SETFL,O_NONBLOCK)) {
            if (fd >= 0) close(fd);
            fd = -1;
            fputs("waked: directional display unavailable\n",stderr);
        }
    }
    Display(const Display &) = delete;
    Display &operator=(const Display &) = delete;
    ~Display() { if (fd >= 0) close(fd); }

    /* Snapshot the tracked bearings roughly every 48 ms, and whenever the
     * count or the highlighted source changes. 'focus' is a one-based slot. */
    void tracks(const Listener &p, int focus)
    {
        if (fd < 0) return;
        bool change = latest.count != p.count || latest.focus != focus || latest.call != p.call;
        latest.call = p.call;
        latest.focus = focus;
        latest.count = p.count;
        for (int i = 0; i < SOURCES; ++i)
            latest.angle[i] = i < p.count ? p.angle[i] : 0;
        if (change || p.sample%(3*LISTENER_HOP) == 0) send(false);
    }
    /* Flash for a wake. The next capture hop resolves its source ID
     * against the live slots. */
    void wake()
    {
        if (latest.call) return;
        latest.focus = 0;
        send(true);
    }
    /* The audio session is over. Clear every track. */
    void end()
    {
        latest.count = RING_END;
        latest.call = CALL_IDLE;
        latest.focus = 0;
        send(false);
    }
private:
    void send(bool wake)
    {
        if (fd < 0) return;
        latest.wake = wake;
        latest.sent_ms = ring_now();
        (void)sendto(fd,&latest,sizeof(latest),0,(sockaddr *)&address,sizeof(address));
    }

    int fd = -1;
    sockaddr_un address = {};
    RingUpdate latest = {};
};

/* The socket reader must keep up while a model block is being scored.
 * Fail closed on overflow. A disconnect (including mute) discards queued
 * audio and any wake still being computed. */
constexpr int CAPACITY = 64;
struct Live {
    Live(Detector &detector, Stock *stock, const char *ring, bool stats)
        : detector(detector), stock(stock), display(ring), stats(stats) {}

    Detector &detector;
    Stock *stock;
    Display display;
    Listener queue[CAPACITY];
    int64_t arrival[CAPACITY] = {};
    Focus standalone; /* the highlighted source when no stock endpoint picks one */
    uint64_t next_sample = 0;
    int head = 0, count = 0;
    bool closed = false, in_call = false;
    uint64_t call_epoch = 0;
    std::mutex lock;
    std::condition_variable ready;
    bool stats;
    unsigned peak = 0, maximum_ms = 0;
    uint64_t received = 0, processed = 0, over_period = 0;
};

static void consume(Live &live)
{
    if (live.detector.uses_priority()) pin_inference(1);
    std::unique_lock guard(live.lock);
    while (!live.closed) {
        if (!live.count) {
            live.ready.wait(guard);
            continue;
        }
        Listener p = live.queue[live.head];
        int64_t arrival = live.arrival[live.head];
        live.head = (live.head+1)%CAPACITY;
        --live.count;
        uint64_t epoch = live.call_epoch;
        live.detector.backlog(live.count);
        guard.unlock();
        std::optional<Detection> wake = live.detector.feed(p);
        guard.lock();
        if (live.stats) {
            unsigned ms = (unsigned)(ring_now()-arrival);
            if (ms > live.maximum_ms) live.maximum_ms = ms;
            live.over_period += ms > 80;
            ++live.processed;
        }
        // The microphone can enter a call while this block is in flight.
        if (wake && wake->source_id && !live.closed && epoch == live.call_epoch) {
            // Never block capture on micd's reply. A call can also begin
            // during this request, so recheck before publishing the wake.
            guard.unlock();
            live.detector.retain(*wake);
            guard.lock();
        }
        if (live.closed || epoch != live.call_epoch) {
            if (wake) live.detector.cancel_wake();
            continue;
        }
        if (live.stock) {
            const Detection *hit = wake ? &*wake : nullptr;
            live.stock->processed(hit);
            if (p.sample && p.sample%BLOCK == 0) live.stock->trace(live.detector,hit);
        }
        if (wake) {
            if (!live.stock)
                live.standalone = wake_focus(wake->source_id,live.next_sample);
            live.display.wake();
            fputs(detection_json(*wake).c_str(), stdout);
            fflush(stdout);
        }
    }
}

static int listen_live(Detector &detector, FILE *in, bool stats, const char *ring, Stock *stock)
{
    Live live(detector,stock,ring,stats);
    std::thread worker;
    try {
        worker = std::thread(consume,std::ref(live));
    } catch (const std::system_error &) {
        return -1;
    }
    Listener p;
    int rc;
    for (uint64_t sample = 0;; sample = p.sample+LISTENER_HOP) {
        rc = read_packet(in, &p, sample);
        std::lock_guard guard(live.lock);
        if (done) rc=0;
        if (rc > 0 && p.call && !live.in_call) {
            ++live.call_epoch;
            live.count = 0; // Discard pre-call audio even when the queue was full.
        }
        if (live.count == CAPACITY) {
            fputs("waked: inference queue overrun\n", stderr);
            rc = -1;
        }
        if (rc <= 0) {
            live.closed = true;
            live.display.end();
            if (stock) stock->disconnect();
        } else {
            live.in_call = p.call != CALL_IDLE;
            int slot = stock ? stock->service(&p) : focus_slot(live.standalone,&p);
            live.next_sample = p.sample + LISTENER_HOP;
            live.display.tracks(p,slot);
            int tail = (live.head+live.count)%CAPACITY;
            live.queue[tail] = p;
            if (stats) {
                live.arrival[tail] = ring_now();
                ++live.received;
                if ((unsigned)live.count+1 > live.peak) live.peak = live.count+1;
            }
            ++live.count;
        }
        live.ready.notify_one();
        if (rc <= 0) break;
    }
    worker.join();
    if (stats) {
        Work w = detector.work();
        fprintf(stderr,"received=%" PRIu64 " processed=%" PRIu64 " peak_queue=%u "
                "max_ms=%u over_80ms=%" PRIu64 " discovery=%" PRIu64
                " extra=%" PRIu64 " starts=%" PRIu64 " guarded=%" PRIu64 "\n",
                live.received,live.processed,live.peak,live.maximum_ms,live.over_period,
                w.discovery,w.extra,w.starts,w.guarded);
    }
    return rc;
}

static int usage()
{
    fputs("usage: waked --runtime LIB --models DIR --socket PATH [--ring PATH] "
          "[--libreecho PATH] [--priority] [--stats]\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    char *library = nullptr, *directory = nullptr, *path = nullptr;
    const char *ring = nullptr, *endpoint = nullptr;
    bool stats = false, priority = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--priority")) { priority = true; continue; }
        if (!strcmp(argv[i], "--stats")) { stats = true; continue; }
        if (i+1 == argc) return usage();
        if (!strcmp(argv[i], "--socket")) path = argv[i+1];
        else if (!strcmp(argv[i], "--libreecho")) endpoint = argv[i+1];
        else if (!strcmp(argv[i], "--ring")) {
            ring = argv[i+1];
            if (!*ring || strlen(ring) >= sizeof(sockaddr_un::sun_path)) return usage();
        }
        else if (!strcmp(argv[i], "--runtime")) library = argv[i+1];
        else if (!strcmp(argv[i], "--models")) directory = argv[i+1];
        else return usage();
        ++i;
    }
    if (!library || !directory || !path) return usage();
    signal(SIGPIPE, SIG_IGN);
    if (endpoint) {
        umask(077);
        signal(SIGINT,stop);
        signal(SIGTERM,stop);
    }
    std::unique_ptr<Model> model = model_open(library, directory);
    if (!model) return 1;
    std::unique_ptr<Stock> stock = endpoint ? Stock::open(endpoint,path,ring != nullptr) : nullptr;
    if (endpoint && !stock) { perror("wakeword socket"); return 1; }
    int rc = -1;
    do {
        /* Stay available for health checks during mute. Start with fresh
         * temporal state and a new audio session on unmute. */
        while (stock && !done && !capture_permitted()) {
            for (int i=0; i<5 && !done; i++) {
                stock->service(nullptr);
                timespec pause = {};
                pause.tv_nsec = 50000000;
                nanosleep(&pause,nullptr);
            }
        }
        if (done) { rc=0; break; }
        std::optional<Detector> detector;
        try {
            detector.emplace(*model, [path](int id, unsigned ms) { return hold(path,id,ms); }, priority);
        } catch (const std::exception &) {
            rc=-1; /* no thread for the extra stream */
            break;
        }
        File in = request(path, stock ?
            "{\"v\":1,\"id\":1,\"cmd\":\"subscribe_detector\",\"args\":{}}\n" :
            "{\"v\":1,\"id\":1,\"cmd\":\"subscribe_listener\",\"args\":{}}\n", false);
        if (!in) { rc=-1; break; }
        if (stock) {
            uint64_t id = 0;
            if (fread(&id,sizeof(id),1,in.get()) != 1 || !id) { rc=-1; continue; }
            stock->start_capture(id);
        }
        rc = listen_live(*detector, in.get(), stats, ring, stock.get());
    } while (stock && !done && !capture_permitted());
    if (rc) fputs("waked: stream failure\n", stderr);
    return rc ? 1 : 0;
}
