/* Runtime dispatch only: exactly one backend receives PCM per instance. */
#include "wake_engine.h"
#include "wake_engine_et.h"
#include "wake_engine_mww.h"
#include <stdlib.h>
#include <string.h>

struct le_wake_engine {
    int mww;
    union { struct le_wake_et_engine *et; struct le_wake_mww_engine *mww; } impl;
};

struct le_wake_engine *le_wake_engine_create_selected(
    const char *name, const char *directory, unsigned int threads,
    const char *second)
{
    struct le_wake_engine *engine;
    if (!name || !directory || (strcmp(name, "executorch") && strcmp(name, "microwakeword")))
        return NULL;
    engine = calloc(1, sizeof(*engine));
    if (!engine) return NULL;
    engine->mww = !strcmp(name, "microwakeword");
    if (engine->mww) {
        engine->impl.mww = le_wake_mww_engine_create_words(directory, threads, second);
        if (engine->impl.mww) return engine;
    } else {
        engine->impl.et = le_wake_et_engine_create_words(directory, threads, second);
        if (engine->impl.et) return engine;
    }
    free(engine);
    return NULL;
}

struct le_wake_engine *le_wake_engine_create_words(const char *directory,
    unsigned int threads, const char *second)
{
    return le_wake_engine_create_selected("executorch", directory, threads, second);
}
struct le_wake_engine *le_wake_engine_create(const char *directory, unsigned int threads)
{
    return le_wake_engine_create_words(directory, threads, NULL);
}
size_t le_wake_engine_word_count(const struct le_wake_engine *engine)
{
    if (!engine) return 0;
    return engine->mww ? le_wake_mww_engine_word_count(engine->impl.mww) : le_wake_et_engine_word_count(engine->impl.et);
}
int le_wake_engine_feed_words(struct le_wake_engine *engine, const int16_t *samples,
    size_t count, float *scores, size_t slots, int *updated)
{
    if (!engine) return -1;
    return engine->mww ? le_wake_mww_engine_feed_words(engine->impl.mww, samples, count, scores, slots, updated) : le_wake_et_engine_feed_words(engine->impl.et, samples, count, scores, slots, updated);
}
int le_wake_engine_feed(struct le_wake_engine *engine, const int16_t *samples,
    size_t count, float *score, int *updated)
{
    return le_wake_engine_feed_words(engine, samples, count, score, 1, updated);
}
unsigned int le_wake_engine_last_inference_us(const struct le_wake_engine *engine)
{
    if (!engine) return 0;
    return engine->mww ? le_wake_mww_engine_last_inference_us(engine->impl.mww) : le_wake_et_engine_last_inference_us(engine->impl.et);
}
float le_wake_engine_vad_score(const struct le_wake_engine *engine)
{
    return engine && engine->mww ? le_wake_mww_engine_vad_score(engine->impl.mww) : 0.0f;
}
int le_wake_engine_has_vad(const struct le_wake_engine *engine)
{
    return engine && engine->mww ? le_wake_mww_engine_has_vad(engine->impl.mww) : 0;
}
float le_wake_engine_probability_cutoff(const struct le_wake_engine *engine, size_t word)
{
    return engine && engine->mww ? le_wake_mww_engine_probability_cutoff(engine->impl.mww, word) : 1.0f;
}
void le_wake_engine_destroy(struct le_wake_engine *engine)
{
    if (!engine) return;
    if (engine->mww) le_wake_mww_engine_destroy(engine->impl.mww);
    else le_wake_et_engine_destroy(engine->impl.et);
    free(engine);
}
