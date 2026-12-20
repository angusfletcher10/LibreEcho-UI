/* Drive the actual agent completion loop with a virtual clock and TTS peer. */
#define _POSIX_C_SOURCE 200809L
#define main agent_program_main
#define clock_gettime test_clock_gettime
#define nanosleep test_nanosleep
#include "../src/adapter/agentd.c"
#undef main
#undef clock_gettime
#undef nanosleep
#include <assert.h>

static uint64_t elapsed, idle_at, cancel_at;
static int stopped;
static const char *engine_name = "sherpa-onnx";
int test_clock_gettime(clockid_t id, struct timespec *t)
{
    (void)id;
    t->tv_sec = elapsed / 1000;
    t->tv_nsec = (elapsed % 1000) * 1000000;
    return 0;
}
int test_nanosleep(const struct timespec *t, struct timespec *rem)
{
    (void)rem;
    elapsed += t->tv_sec * 1000 + t->tv_nsec / 1000000;
    assert(elapsed <= 181000);
    return 0;
}
struct le_adapter { int dummy; };
struct le_adapter *le_adapter_connect(const char *path, int timeout_ms)
{
    static struct le_adapter peer;
    (void)path; (void)timeout_ms;
    return &peer;
}
void le_adapter_close(struct le_adapter *a) { (void)a; }
int le_adapter_call(struct le_adapter *a, const char *cmd, const char *args,
                    char *out, size_t n)
{
    (void)a; (void)args;
    if (!strcmp(cmd, "stop_speech")) ++stopped;
    snprintf(out, n, "{\"speaking\":%s,\"engine\":\"%s\"}",
             elapsed < idle_at ? "true" : "false", engine_name);
    return LE_ADAPTER_OK;
}
int le_voice_playback_cancelled(struct le_voice_playback *p)
{
    (void)p;
    return elapsed >= cancel_at;
}
int main(void)
{
    static struct agent_state s;
    pthread_mutex_init(&s.metrics_mutex, NULL);
    strcpy(s.tts_socket, "/dev/null");
    idle_at = 36000; /* preparation plus paced playback exceeds old 30 s */
    cancel_at = UINT64_MAX;
    assert(play_sentence_internal(&s, "A long reply, then the ending.", 1) == 0);
    assert(elapsed == idle_at && !s.turn_tts_failed && !stopped);
    elapsed = 0; cancel_at = 31000;
    assert(play_sentence_internal(&s, "Cancel this, please.", 1) == 0);
    assert(stopped == 1 && elapsed == cancel_at && !s.turn_tts_failed);
    elapsed = 0; cancel_at = idle_at = UINT64_MAX;
    assert(play_sentence_internal(&s, "Stalled reply", 1) == -1);
    assert(s.turn_tts_failed && elapsed == 180000);
    elapsed = 0; s.turn_tts_failed = 0; engine_name = "wyoming";
    assert(play_sentence_internal(&s, "Remote stall", 1) == -1);
    assert(s.turn_tts_failed && elapsed == 30000);
    pthread_mutex_destroy(&s.metrics_mutex);
    puts("agent TTS: long playback, cancellation and finite timeout: ok");
    return 0;
}
