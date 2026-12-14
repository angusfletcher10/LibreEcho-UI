/* Real dispatcher, worker thread and waked IPC; inference is deliberately
 * fake. These tests prove control/rollback, not model recognition accuracy. */
#define _POSIX_C_SOURCE 200809L
#define main waked_unused_main
#include "../src/adapter/waked.c"
#undef main
#include "adapter/wake_engine_et.h"
#include "adapter/wake_engine_mww.h"
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>

static pthread_mutex_t fake_mutex = PTHREAD_MUTEX_INITIALIZER;
static int feed_count, last_kind, fail_feed, callbacks, live, max_live;
static float fake_score = 0.8f;
static void pause_ms(long ms)
{
    struct timespec delay = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
}
struct fake { int kind, calls; };
struct le_wake_et_engine { struct fake value; };
struct le_wake_mww_engine { struct fake value; };
static void *fake_create(const char *directory, int kind)
{
    struct fake *fake;
    if (strstr(directory, "invalid")) return NULL;
    if (strstr(directory, "slow")) pause_ms(6200);
    fake = calloc(1, sizeof(*fake));
    assert(fake);
    fake->kind = kind;
    pthread_mutex_lock(&fake_mutex);
    ++live;
    if (live > max_live) max_live = live;
    pthread_mutex_unlock(&fake_mutex);
    return fake;
}
static int fake_feed(struct fake *fake, float *scores, size_t slots, int *updated)
{
    size_t i;
    int fail;
    pthread_mutex_lock(&fake_mutex);
    ++feed_count;
    last_kind = fake->kind;
    fail = fail_feed;
    fail_feed = 0;
    for (i = 0; i < slots; ++i) scores[i] = fake_score;
    pthread_mutex_unlock(&fake_mutex);
    *updated = fake->calls++ != 0; /* First call accumulates frontend history. */
    return fail ? -1 : 0;
}
static void fake_destroy(void *fake)
{
    pthread_mutex_lock(&fake_mutex);
    --live;
    pthread_mutex_unlock(&fake_mutex);
    free(fake);
}
#define BACKEND(prefix, kind) \
struct prefix *prefix##_create_words(const char *dir, unsigned int threads, const char *second) \
{ (void)threads; (void)second; return fake_create(dir, kind); } \
size_t prefix##_word_count(const struct prefix *engine) { return engine ? 1 : 0; } \
int prefix##_feed_words(struct prefix *engine, const int16_t *samples, size_t count, float *scores, size_t slots, int *updated) \
{ (void)samples; (void)count; return fake_feed(&engine->value, scores, slots, updated); } \
unsigned int prefix##_last_inference_us(const struct prefix *engine) { (void)engine; return 5; } \
void prefix##_destroy(struct prefix *engine) { fake_destroy(engine); }
BACKEND(le_wake_et_engine, 0)
BACKEND(le_wake_mww_engine, 1)
float le_wake_mww_engine_vad_score(const struct le_wake_mww_engine *engine) { (void)engine; return 1.0f; }
int le_wake_mww_engine_has_vad(const struct le_wake_mww_engine *engine) { (void)engine; return 1; }
float le_wake_mww_engine_probability_cutoff(const struct le_wake_mww_engine *engine, size_t word) { (void)engine; (void)word; return 0.5f; }
static void captured(const struct le_wake_event *event, void *opaque)
{
    (void)event; (void)opaque;
    pthread_mutex_lock(&fake_mutex);
    ++callbacks;
    pthread_mutex_unlock(&fake_mutex);
}
static int counter(int *value)
{
    int result;
    pthread_mutex_lock(&fake_mutex);
    result = *value;
    pthread_mutex_unlock(&fake_mutex);
    return result;
}
static void submit(struct le_wake_worker *worker, uint64_t sample)
{
    int16_t pcm[1280] = {0};
    struct le_wake_observation observation = {0};
    int before = counter(&feed_count), i;
    observation.detection_sample = sample;
    observation.vad_active = 1;
    observation.vad_score = 1.0f;
    assert(le_wake_worker_submit(worker, pcm, 1280, &observation) == 0);
    for (i = 0; i < 200 && counter(&feed_count) == before; ++i) pause_ms(5);
    assert(counter(&feed_count) == before + 1);
    pause_ms(5); /* Wait for decode/health publication after fake_feed returns. */
}
static void control(struct waked_ipc *ipc, struct le_wake_worker *worker,
                    const char *request, char *response, size_t size)
{
    struct waked_metrics metrics = {0};
    int pair[2];
    ssize_t n;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    assert(write(pair[0], request, strlen(request)) == (ssize_t)strlen(request));
    handle_control_client(ipc, worker, &metrics, pair[1]);
    n = read(pair[0], response, size - 1);
    assert(n > 0);
    response[n] = '\0';
    close(pair[0]); /* handler closes pair[1] for ordinary commands */
}
static void check_saved_config(void)
{
    char path[1024], engine[32];
    int values[2] = {68, 50}, fd;
    struct waked_config config = {0};
    const char *tmp = getenv("TMPDIR");
    const char *document = "{\"wake_engine\":\"microwakeword\",\"executorch_sensitivity\":72,\"microwakeword_sensitivity\":25,\"wake_sensitivity\":30}";
    if (!tmp) tmp = "build";
    assert(snprintf(path, sizeof(path), "%s/wake-config-XXXXXX", tmp) < (int)sizeof(path));
    fd = mkstemp(path);
    assert(fd >= 0);
    assert(write(fd, document, strlen(document)) == (ssize_t)strlen(document));
    config.engine = "executorch";
    config.config_path = path;
    assert(configured_engine(&config, engine, values) == 0);
    assert(!strcmp(engine, "microwakeword") && values[0] == 72 && values[1] == 30);
    document = "{\"wake_engine\":\"executorch\",\"wake_engine\":\"microwakeword\"}";
    assert(ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0);
    assert(write(fd, document, strlen(document)) == (ssize_t)strlen(document));
    assert(configured_engine(&config, engine, values) < 0);
    document = "{\"wake_sensitivity\":69}";
    assert(ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0);
    assert(write(fd, document, strlen(document)) == (ssize_t)strlen(document));
    assert(configured_engine(&config, engine, values) == 0);
    assert(!strcmp(engine, "executorch") && values[0] == 69);
    close(fd);
    assert(unlink(path) == 0);
}

int main(void)
{
    check_saved_config();
    struct le_wake_worker worker = {0};
    struct le_wake_worker_metrics metrics;
    struct waked_ipc ipc = {0};
    struct waked_config config = {0};
    char response[2048];
    int age, before;
    config.engine = "executorch";
    config.config_path = "/nonexistent-libreecho-wake-test-config";
    config.wake_threads = 1;
    config.model_directory = "openwakeword";
    config.mww_directory = "microwakeword/alexa";
    ipc.config = &config;
    ipc.engine_sensitivity[0] = ipc.engine_sensitivity[1] = 50;
    snprintf(ipc.engine, sizeof(ipc.engine), "executorch");
    snprintf(ipc.wake_phrase, sizeof(ipc.wake_phrase), "Alexa");
    snprintf(ipc.wake_model, sizeof(ipc.wake_model), "alexa_v0.1");
    le_wake_arbiter_init(&ipc.arbiter, config.config_path, "/nonexistent-peer-key", 1);
    snprintf(ipc.engine, sizeof(ipc.engine), "microwakeword");
    config.mww_directory = "invalid-mww";
    ipc.sensitivity = 50;
    assert(start_selected_worker(&config, &ipc, &worker, NULL, NULL, captured, NULL) == 0);
    assert(!strcmp(ipc.engine, "executorch") && ipc.engine_fallback);
    submit(&worker, 1280);
    assert(counter(&last_kind) == 0);
    le_wake_worker_stop(&worker, &metrics);
    config.model_directory = "invalid-et";
    snprintf(ipc.engine, sizeof(ipc.engine), "microwakeword");
    assert(start_selected_worker(&config, &ipc, &worker, NULL, NULL, captured, NULL) < 0);
    assert(!worker.implementation);
    config.model_directory = "openwakeword";
    config.mww_directory = "microwakeword/alexa";
    snprintf(ipc.engine, sizeof(ipc.engine), "executorch");
    ipc.engine_fallback = 0;
    assert(le_wake_worker_start_selected(&worker, "invalid", "unused", 1, .63f, NULL, NULL, captured, NULL) < 0);
    assert(le_wake_worker_start_selected(&worker, "executorch", "openwakeword", 1, .63f, NULL, NULL, captured, NULL) == 0);
    submit(&worker, 1280);
    assert(le_wake_worker_health(&worker, &age) == 1); /* no new score is not failure */
    submit(&worker, 2560);
    assert(age == -1 || age >= 0);
    assert(counter(&last_kind) == 0);
    control(&ipc, &worker, "{\"v\":1,\"id\":1,\"cmd\":\"set_engine\",\"args\":{\"wake_engine\":\"microwakeword\"}}\n", response, sizeof(response));
    assert(strstr(response, "\"ok\":true"));
    assert(!strcmp(ipc.engine, "microwakeword"));
    pthread_mutex_lock(&fake_mutex); fake_score = 0.1f; pthread_mutex_unlock(&fake_mutex);
    { unsigned int i; for (i = 1; i <= 14; ++i) submit(&worker, 2560 + i * 1280); }
    pthread_mutex_lock(&fake_mutex); fake_score = 0.8f; pthread_mutex_unlock(&fake_mutex);
    before = counter(&callbacks);
    submit(&worker, 21280);
    assert(counter(&last_kind) == 1);
    assert(counter(&callbacks) == before + 1);
    submit(&worker, 50000); /* Even a gap does not establish observed quiet. */
    assert(counter(&callbacks) == before + 1);
    before = counter(&callbacks);
    submit(&worker, 51280);
    assert(counter(&callbacks) == before);
    config.mww_directory = "invalid-mww";
    control(&ipc, &worker, "{\"v\":1,\"id\":2,\"cmd\":\"set_engine\",\"args\":{\"wake_engine\":\"microwakeword\"}}\n", response, sizeof(response));
    assert(strstr(response, "\"ok\":false"));
    assert(!strcmp(ipc.engine, "microwakeword") && ipc.engine_fallback);
    submit(&worker, 52560);
    assert(counter(&last_kind) == 1); /* Failed replacement retained the live backend. */
    control(&ipc, &worker, "{\"v\":1,\"id\":3,\"cmd\":\"status\",\"args\":{}}\n", response, sizeof(response));
    assert(strstr(response, "\"wake_engine\":\"microwakeword\""));
    assert(strstr(response, "\"engine_fallback\":true"));
    control(&ipc, &worker, "{\"v\":1,\"id\":4,\"cmd\":\"set_engine\",\"args\":{\"wake_engine\":\"executorch\"}}\n", response, sizeof(response));
    assert(strstr(response, "\"ok\":true"));
    control(&ipc, &worker, "{\"v\":1,\"id\":5,\"cmd\":\"set_word\",\"args\":{\"word\":\"Alexa\"}}\n", response, sizeof(response));
    assert(strstr(response, "\"ok\":true"));
    assert(!strcmp(ipc.engine, "executorch"));
    control(&ipc, &worker, "{\"v\":1,\"id\":6,\"cmd\":\"set_engine\",\"args\":{\"wake_engine\":\"bad\"}}\n", response, sizeof(response));
    assert(strstr(response, "\"ok\":false"));
    pthread_mutex_lock(&fake_mutex); fail_feed = 1; pthread_mutex_unlock(&fake_mutex);
    submit(&worker, 53840);
    assert(le_wake_worker_health(&worker, &age) == 0);
    assert(le_wake_worker_reload(&worker) == 0);
    assert(le_wake_worker_health(&worker, &age) == 1);
    assert(le_wake_worker_reload_selected(&worker, "microwakeword", "slow/alexa") < 0);
    assert(le_wake_worker_reload(&worker) < 0); /* late loader still owns the slot */
    pause_ms(1500);
    submit(&worker, 55120);
    assert(counter(&last_kind) == 0); /* timed-out load was not published */
    assert(le_wake_worker_reload(&worker) == 0);
    le_wake_worker_stop(&worker, &metrics);
    assert(counter(&live) == 0 && counter(&max_live) <= 2);
    puts("dual wake runtime: dispatch, IPC, rollback, health, cancellation passed (fake inference)");
    return 0;
}
