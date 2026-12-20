/* Test engine seam, real ttsd prebuffer/resampler/cleanup implementation. */
#define main ttsd_program_main
#include "../src/adapter/ttsd.c"
#undef main
#include <assert.h>

struct tts_engine {
    int rate; size_t frames; int calls; int released;
    size_t second_frames; int fail_second;
};
static short one_sample = 7;
struct tts_engine *tts_engine_init(const char *dir, const char *voice)
{ (void)dir; (void)voice; return NULL; }
int tts_engine_sample_rate(const struct tts_engine *engine)
{ return engine->rate; }
int tts_engine_synthesize(struct tts_engine *engine, const char *text,
                          short **samples, size_t *frames)
{
    (void)text;
    ++engine->calls;
    if (engine->calls == 2 && engine->fail_second)
        return -1;
    *samples = &one_sample;
    *frames = engine->calls == 2 && engine->second_frames ?
              engine->second_frames : engine->frames;
    return 0;
}
static struct tts_engine *active_engine;
void tts_engine_free_samples(short *samples)
{ assert(samples == &one_sample); ++active_engine->released; }
void tts_engine_destroy(struct tts_engine *engine) { (void)engine; }

int main(void)
{
    struct tts_engine engine = { .rate = LE_TTS_BUS_RATE, .frames = 1 };
    int16_t *pcm = NULL;
    size_t frames = 0;
    active_engine = &engine;
    {
        char *phrases[LE_TTS_STREAM_MAX_PHRASES];
        size_t count = split_stream_phrases("x", phrases,
                         sizeof(phrases) / sizeof(phrases[0]));
        assert(count == 1 && !strcmp(phrases[0], "x"));
        free_stream_phrases(phrases, count);
    }
    assert(LE_TTS_LOCAL_MAX_FRAMES == 5760000);
    /* Remaining utterance allowance, native and non-native rates. Oversized
     * declarations must be rejected before even reading the sample pointer. */
    assert(synthesize_bus_pcm_limited(&engine, "x", &pcm, &frames, 1) == 0);
    assert(frames == 1 && pcm[0] == 7 && pcm[1] == 7);
    free(pcm);
    assert(synthesize_bus_pcm_limited(&engine, "x", &pcm, &frames, 0) < 0);
    assert(!pcm && !frames);
    engine.frames = LE_TTS_LOCAL_MAX_FRAMES + 1;
    assert(synthesize_bus_pcm(&engine, "x", &pcm, &frames) < 0);
    engine.frames = SIZE_MAX;
    assert(synthesize_bus_pcm(&engine, "x", &pcm, &frames) < 0);
    engine.rate = 16000;
    engine.frames = LE_TTS_LOCAL_MAX_FRAMES / 3 + 1;
    assert(synthesize_bus_pcm(&engine, "x", &pcm, &frames) < 0);
    engine.rate = 0;
    assert(synthesize_bus_pcm(&engine, "x", &pcm, &frames) < 0);
    assert(engine.calls == engine.released);
    assert(setenv("LE_TTS_STREAM_MAX_GAP_MS", "bogus", 1) == 0);
    assert(stream_gap_budget_ms() == 30000);
    assert(setenv("LE_TTS_STREAM_MAX_GAP_MS", "0", 1) == 0);
    assert(stream_gap_budget_ms() == 30000);
    assert(setenv("LE_TTS_STREAM_MAX_GAP_MS", "100", 1) == 0);
    assert(stream_gap_budget_ms() == 100);
    /* A one-sample first phrase exhausts this artificial remaining budget;
     * next phrase is rejected without touching its pointer. */
    engine.rate = LE_TTS_BUS_RATE;
    engine.frames = LE_TTS_LOCAL_MAX_FRAMES;
    assert(synthesize_bus_pcm_limited(&engine, "next", &pcm, &frames,
                                      LE_TTS_LOCAL_MAX_FRAMES - 1) < 0);
    assert(engine.calls == engine.released);
    /* Exercise the actual aggregate queue and its error cleanup after a
     * successful prefix. The bus must never be opened on preparation error. */
    {
        char directory[PATH_MAX];
        char bus[PATH_MAX];
        const char *tmp = getenv("TMPDIR");
        int n = snprintf(directory, sizeof(directory), "%s/tts-buffer-XXXXXX",
                          tmp && *tmp ? tmp : "/tmp");
        assert(n > 0 && (size_t)n < sizeof(directory));
        assert(mkdtemp(directory));
        n = snprintf(bus, sizeof(bus), "%s/absent.pcm", directory);
        assert(n > 0 && (size_t)n < sizeof(bus));
        assert(setenv("LE_TTS_ANNOUNCEMENT_BUS", bus, 1) == 0);
        engine.calls = engine.released = 0;
        engine.frames = 1;
        engine.second_frames = LE_TTS_LOCAL_MAX_FRAMES;
        assert(synthesize_and_stream(&engine, "Now playing second", "") < 0);
        assert(engine.calls == 2 && engine.released == 2);
        assert(access(bus, F_OK) < 0);
        engine.calls = engine.released = 0;
        engine.fail_second = 1;
        assert(synthesize_and_stream(&engine, "Now playing second", "") < 0);
        assert(engine.calls == 2 && engine.released == 1);
        assert(access(bus, F_OK) < 0);
        assert(rmdir(directory) == 0);
    }
    puts("tts local buffer: native/resampled/overflow/remaining limits and release: ok");
    return 0;
}
