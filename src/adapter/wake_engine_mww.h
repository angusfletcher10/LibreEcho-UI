#ifndef LIBREECHO_WAKE_ENGINE_MWW_H
#define LIBREECHO_WAKE_ENGINE_MWW_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct le_wake_mww_engine;

struct le_wake_mww_engine *le_wake_mww_engine_create(const char *model_directory,
                                             unsigned int threads);

/* Private microWakeWord backend ABI. Each classifier path is a per-word
 * directory with a manifest and TFLite model. A second word shares the
 * microfrontend but owns its streaming inference state and tensor arena. */
struct le_wake_mww_engine *le_wake_mww_engine_create_words(
    const char *model_directory,
    unsigned int threads,
    const char *second_classifier);

/* Number of classifiers the engine runs: 1, or 2 with a second word. */
size_t le_wake_mww_engine_word_count(const struct le_wake_mww_engine *engine);

/*
 * Feed continuous mono S16_LE/16 kHz audio.  A new classifier score per word
 * is produced on the model stride (normally 30 ms).  scores[0] is the first word and
 * scores[1] the second; slots beyond the engine's word count are set to zero.
 * `new_score` is zero when this call only accumulated history and one when
 * the scores were updated.
 */
int le_wake_mww_engine_feed_words(struct le_wake_mww_engine *engine,
                              const int16_t *samples,
                              size_t count,
                              float *scores,
                              size_t score_slots,
                              int *new_score);

/* Single-word form of le_wake_mww_engine_feed_words. */
int le_wake_mww_engine_feed(struct le_wake_mww_engine *engine,
                        const int16_t *samples,
                        size_t count,
                        float *score,
                        int *new_score);

unsigned int le_wake_mww_engine_last_inference_us(
    const struct le_wake_mww_engine *engine);

float le_wake_mww_engine_vad_score(const struct le_wake_mww_engine *engine);
int le_wake_mww_engine_has_vad(const struct le_wake_mww_engine *engine);
float le_wake_mww_engine_probability_cutoff(const struct le_wake_mww_engine *engine, size_t word);
void le_wake_mww_engine_destroy(struct le_wake_mww_engine *engine);

#ifdef __cplusplus
}
#endif

#endif