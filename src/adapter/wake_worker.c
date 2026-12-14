#define _POSIX_C_SOURCE 200809L

#include "wake_worker.h"

#include "wake_engine.h"
#include "wake_health.h"
#include "wake_model.h"
#include <time.h>
#include <math.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAKE_BLOCK_SAMPLES 1280U
#define WAKE_QUEUE_BLOCKS 8U
#define WAKE_MODEL_DIRECTORY_BYTES 1024U
#define WAKE_MAX_WORDS 2U
#define WAKE_RELOAD_SECONDS 5
/*
 * The bar a neighbouring frame must reach to corroborate a peak.
 *
 * At 0.35 this sat about two thirds of the way to the accept threshold, which
 * asks a detector with a one-frame response to hold near its peak for three
 * frames running. Measured on hardware, a real utterance scored
 *
 *     0.019, 0.864, 0.239, 0.249
 *
 * across four consecutive frames -- the peak beat the 0.533 accept threshold
 * by a wide margin and was still discarded, because neither neighbour reached
 * 0.35. A detection that strong is not a noise spike.
 *
 * 0.20 is the highest value that recovers every real detection in the captures
 * taken from this device, and it adds no false ones: swept from 0.35 down to
 * 0.10 over roughly two and a half minutes of recorded audio -- including a
 * noisy room and a run of failed attempts -- 0.20 and below find all three
 * genuine utterances and nothing else, while 0.25 and above miss one. The
 * accept threshold is untouched and still does the real gating.
 */
#define WAKE_SUPPORT_THRESHOLD 0.20f
#define WAKE_LOCKOUT_SAMPLES 28000ULL
#define WAKE_HISTORY_BLOCKS 16U

struct wake_block {
    int16_t samples[WAKE_BLOCK_SAMPLES];
    struct le_wake_observation observation;
};

struct wake_decoder {
    /* Recent PCM for near-miss clips, owned by the inference thread. */
    int16_t history[WAKE_HISTORY_BLOCKS][WAKE_BLOCK_SAMPLES];
    unsigned int history_next;
    unsigned int history_fill;
    uint64_t near_miss_lockout_until_sample;
    float scores[3];
    /*
     * The observation each score was computed from, carried alongside it so a
     * detection can be attributed to the frame that actually peaked rather
     * than to whichever frame happened to be newest when it was noticed.
     */
    struct le_wake_observation observations[3];
    unsigned int score_count;
    uint64_t lockout_until_sample;
    uint64_t mww_ignore_samples;
};

/* One wake word: its owner-visible name, and its own decoder state over the
 * scores of its classifier. */
struct wake_word {
    /* The stock model is alexa_v0.1; a model folder reports its own name. */
    char name[LE_WAKE_MODEL_NAME_MAX];
    struct wake_decoder decoder;
};

struct wake_worker_impl {
    struct le_wake_engine *engine;
    char model_directory[WAKE_MODEL_DIRECTORY_BYTES];
    char engine_name[32];
    char pending_directory[WAKE_MODEL_DIRECTORY_BYTES];
    char pending_engine[32];
    /* Optional second classifier file, run on the first word's features. */
    char second_classifier[WAKE_MODEL_DIRECTORY_BYTES];
    int has_second;
    struct wake_word words[WAKE_MAX_WORDS];
    unsigned int threads;
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    struct wake_block queue[WAKE_QUEUE_BLOCKS];
    size_t read_position;
    size_t write_position;
    size_t queued;
    int stopping;
    int thread_started;
    int inference_failed;
    int reload_requested;
    int reload_cancelled;
    int reload_result;
    uint64_t last_inference_ns;

    int16_t accumulating[WAKE_BLOCK_SAMPLES];
    size_t accumulated;
    struct le_wake_observation accumulated_observation;

    struct le_wake_worker_metrics metrics;
    float accept_threshold;
    le_wake_event_callback callback;
    void *callback_opaque;
    float near_miss_floor;
    le_wake_near_miss_callback near_miss_callback;
    void *near_miss_opaque;
    int16_t snapshot[LE_WAKE_HISTORY_SAMPLES];
};

/* The history ring and the snapshot must agree on capacity. */
typedef char wake_history_capacity_check
    [(WAKE_HISTORY_BLOCKS * WAKE_BLOCK_SAMPLES == LE_WAKE_HISTORY_SAMPLES) ? 1 : -1];

static void push_history(struct wake_decoder *decoder,
                         const struct wake_block *block)
{
    memcpy(decoder->history[decoder->history_next], block->samples,
           sizeof(block->samples));
    decoder->history_next = (decoder->history_next + 1U) % WAKE_HISTORY_BLOCKS;
    if (decoder->history_fill < WAKE_HISTORY_BLOCKS)
        ++decoder->history_fill;
}

/* Copy the retained history oldest-first into the worker's snapshot buffer. */
static size_t history_snapshot(struct wake_worker_impl *worker)
{
    /* The PCM history is shared by every word; it lives in the first one. */
    struct wake_decoder *decoder = &worker->words[0].decoder;
    unsigned int blocks = decoder->history_fill;
    unsigned int start = (decoder->history_next + WAKE_HISTORY_BLOCKS - blocks) %
                         WAKE_HISTORY_BLOCKS;
    unsigned int i;

    for (i = 0; i < blocks; ++i) {
        memcpy(worker->snapshot + (size_t)i * WAKE_BLOCK_SAMPLES,
               decoder->history[(start + i) % WAKE_HISTORY_BLOCKS],
               sizeof(int16_t) * WAKE_BLOCK_SAMPLES);
    }
    return (size_t)blocks * WAKE_BLOCK_SAMPLES;
}

static uint64_t wake_now_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

int le_wake_worker_health(struct le_wake_worker *worker, int *inference_age_ms)
{
    struct wake_worker_impl *impl;
    int loaded;
    *inference_age_ms = -1;
    if (!worker || !worker->implementation) return 0;
    impl = worker->implementation;
    pthread_mutex_lock(&impl->mutex);
    loaded = impl->thread_started && !impl->inference_failed && !impl->stopping;
    *inference_age_ms = le_wake_age_ms(wake_now_ns(), impl->last_inference_ns);
    pthread_mutex_unlock(&impl->mutex);
    return loaded;
}

static void merge_observation(
    struct le_wake_observation *destination,
    const struct le_wake_observation *source)
{
    destination->detection_sample = source->detection_sample;
    if (source->vad_score > destination->vad_score)
        destination->vad_score = source->vad_score;
    if (source->vad_active)
        destination->vad_active = 1;
    if (source->playback_active)
        destination->playback_active = 1;
}

static void decode_word(struct wake_worker_impl *worker,
                        struct wake_word *word,
                        const struct wake_block *block,
                        float score,
                        float accept_threshold)
{
    struct wake_decoder *decoder = &word->decoder;
    float near_floor;
    le_wake_near_miss_callback near_callback;
    void *near_opaque;
    unsigned int support = 0;
    unsigned int peak;
    unsigned int i;

    decoder->scores[0] = decoder->scores[1];
    decoder->scores[1] = decoder->scores[2];
    decoder->scores[2] = score;
    decoder->observations[0] = decoder->observations[1];
    decoder->observations[1] = decoder->observations[2];
    decoder->observations[2] = block->observation;
    if (decoder->score_count < 3)
        ++decoder->score_count;
    if (score > worker->metrics.max_score)
        worker->metrics.max_score = score;
    for (i = 3 - decoder->score_count; i < 3; ++i) {
        if (decoder->scores[i] >= WAKE_SUPPORT_THRESHOLD)
            ++support;
    }
    pthread_mutex_lock(&worker->mutex);
    near_floor = worker->near_miss_floor;
    near_callback = worker->near_miss_callback;
    near_opaque = worker->near_miss_opaque;
    pthread_mutex_unlock(&worker->mutex);

    /*
     * Judge the window by its peak rather than by its newest frame.
     *
     * The support rule exists so that a single noisy frame cannot wake the
     * device, and that is worth keeping. But testing it against the newest
     * score alone made it unsatisfiable for any detection that rises quickly:
     * the two frames it looks back at are, by definition, the approach to the
     * peak and still low. Measured on hardware, an utterance scored
     * 0.083, 0.102, 0.554 across three consecutive frames -- the 0.554
     * cleared the 0.533 accept threshold, and was thrown away because the two
     * frames before it sat under the 0.35 support line. One frame later the
     * support was there and the score had already fallen to 0.414, under the
     * threshold. The window it needed never existed.
     *
     * Taking the peak of the three lets the corroboration come from either
     * side of it, which is what "two of the last three" was meant to mean. A
     * lone idle spike is still rejected. During playback, an above-threshold
     * VAD-positive peak can have only one supporting frame after echo
     * cancellation; the playback observation must belong to the peak itself,
     * not a later frame. Hardware false-activation acceptance remains required.
     * The cost is 80 ms of latency on the
     * detection, one frame, since the peak is confirmed only once the frame
     * after it has been scored.
     */
    peak = 0;
    for (i = 3 - decoder->score_count; i < 3; ++i) {
        if (decoder->scores[i] > decoder->scores[peak])
            peak = i;
    }
    /*
     * Near miss: speech was present and the peak reached the floor but not
     * the accept threshold. It is reported beside the decision below, never
     * instead of it, and has its own lockout so one utterance yields one clip.
     */
    if (near_callback && near_floor > 0.0f && near_floor < accept_threshold &&
        decoder->scores[peak] >= near_floor &&
        decoder->scores[peak] < accept_threshold &&
        decoder->observations[peak].vad_active &&
        decoder->observations[peak].detection_sample >=
            decoder->near_miss_lockout_until_sample) {
        struct le_wake_near_miss miss;
        size_t count;

        decoder->near_miss_lockout_until_sample =
            decoder->observations[peak].detection_sample + WAKE_LOCKOUT_SAMPLES;
        ++worker->metrics.near_misses;
        miss.detection_sample = decoder->observations[peak].detection_sample;
        miss.score = decoder->scores[peak];
        miss.accept_threshold = accept_threshold;
        miss.vad_score = decoder->observations[peak].vad_score;
        miss.playback_active = decoder->observations[peak].playback_active;
        count = history_snapshot(worker);
        near_callback(&miss, worker->snapshot, count, near_opaque);
    }

    if (decoder->observations[peak].detection_sample <
            decoder->lockout_until_sample ||
        !decoder->observations[peak].vad_active ||
        decoder->scores[peak] < accept_threshold || support < (decoder->observations[peak].playback_active ? 1U : 2U))
        return;

    ++worker->metrics.events;
    decoder->lockout_until_sample =
        decoder->observations[peak].detection_sample +
        WAKE_LOCKOUT_SAMPLES;
    if (worker->callback) {
        struct le_wake_event event = {
            decoder->observations[peak].detection_sample,
            decoder->scores[peak],
            decoder->observations[peak].vad_score,
            decoder->observations[peak].playback_active,
            ""
        };

        /* The event names the word that fired, at most 23 characters. */
        snprintf(event.model_name, sizeof(event.model_name), "%.*s", (int)(sizeof(event.model_name) - 1), word->name);
        worker->callback(&event, worker->callback_opaque);
    }
}

#ifdef LE_WAKE_DUAL_ENGINE
static void decode_mww(struct wake_worker_impl *worker, const struct wake_block *block,
    float score, float threshold)
{
    struct wake_decoder *decoder = &worker->words[0].decoder;
    float cutoff = le_wake_engine_probability_cutoff(worker->engine, 0);
    float vad = le_wake_engine_has_vad(worker->engine)
        ? le_wake_engine_vad_score(worker->engine) : 1.0f;
    int sensitivity = (int)((0.85f - threshold) / 0.0044f + 0.5f);
    cutoff += (float)(50 - sensitivity) * 0.004f;
    if (cutoff < 0.01f) cutoff = 0.01f;
    if (cutoff > 0.99f) cutoff = 0.99f;
    if (score > worker->metrics.max_score) worker->metrics.max_score = score;
    /* Re-arm only after one second of observed below-cutoff audio; a
     * discontinuity or sustained high window is not evidence of quiet. */
    if (decoder->mww_ignore_samples) {
        if (score < cutoff) decoder->mww_ignore_samples =
            decoder->mww_ignore_samples > WAKE_BLOCK_SAMPLES
                ? decoder->mww_ignore_samples - WAKE_BLOCK_SAMPLES : 0;
        return;
    }
    if (score >= cutoff && vad >= 0.5f) {
        struct le_wake_event event = { block->observation.detection_sample,
            score, vad, block->observation.playback_active, "alexa" };
        decoder->mww_ignore_samples = 16000U;
        ++worker->metrics.events;
        if (worker->callback) worker->callback(&event, worker->callback_opaque);
    } else {
        float floor;
        le_wake_near_miss_callback callback;
        void *opaque;
        pthread_mutex_lock(&worker->mutex);
        floor = worker->near_miss_floor;
        callback = worker->near_miss_callback;
        opaque = worker->near_miss_opaque;
        pthread_mutex_unlock(&worker->mutex);
        if (callback && floor > 0.0f && floor < cutoff && score >= floor &&
            score < cutoff && vad >= 0.5f && block->observation.detection_sample >= decoder->near_miss_lockout_until_sample) {
            struct le_wake_near_miss miss = { block->observation.detection_sample,
                score, cutoff, vad, block->observation.playback_active };
            decoder->near_miss_lockout_until_sample = block->observation.detection_sample + WAKE_LOCKOUT_SAMPLES;
            ++worker->metrics.near_misses;
            callback(&miss, worker->snapshot, history_snapshot(worker), opaque);
        }
    }
}
#endif

static void decode_score(struct wake_worker_impl *worker,
                         const struct wake_block *block,
                         const float *scores)
{
    float accept_threshold;
    unsigned int i;

    ++worker->metrics.scores;
    pthread_mutex_lock(&worker->mutex);
    accept_threshold = worker->accept_threshold;
    pthread_mutex_unlock(&worker->mutex);
#ifdef LE_WAKE_DUAL_ENGINE
    if (!strcmp(worker->engine_name, "microwakeword")) {
        decode_mww(worker, block, scores[0], accept_threshold);
        return;
    }
#endif
    for (i = 0; i < (worker->has_second ? WAKE_MAX_WORDS : 1U); ++i)
        decode_word(worker, &worker->words[i], block, scores[i],
                    accept_threshold);
}

static void *wake_thread(void *opaque)
{
    struct wake_worker_impl *worker = opaque;
    unsigned int i;

    for (;;) {
        struct wake_block block;
        float scores[WAKE_MAX_WORDS] = {0.0f, 0.0f};
        int new_score = 0;
        unsigned int inference_us;

        pthread_mutex_lock(&worker->mutex);
        while ((worker->queued == 0 || worker->inference_failed) &&
               !worker->stopping && !worker->reload_requested)
            pthread_cond_wait(&worker->condition, &worker->mutex);
        if (worker->reload_requested) {
            struct le_wake_engine *replacement, *retired;

            /* No feed can compete with model initialization/warmup: this is
             * the same inference thread. Retain the old engine until load
             * succeeds, including on a cancelled/late initialization. */
            pthread_mutex_unlock(&worker->mutex);
#ifdef LE_WAKE_DUAL_ENGINE
            replacement = le_wake_engine_create_selected(
                worker->pending_engine, worker->pending_directory, worker->threads,
                worker->has_second && !strcmp(worker->pending_engine, "executorch")
                    ? worker->second_classifier : NULL);
#else
            replacement = !strcmp(worker->pending_engine, "executorch")
                ? le_wake_engine_create_words(worker->pending_directory, worker->threads,
                    worker->has_second ? worker->second_classifier : NULL) : NULL;
#endif
            pthread_mutex_lock(&worker->mutex);
            retired = replacement;
            worker->reload_result = -1;
            if (replacement && !worker->reload_cancelled && !worker->stopping) {
                retired = worker->engine;
                worker->engine = replacement;
                snprintf(worker->engine_name, sizeof(worker->engine_name), "%s", worker->pending_engine);
                snprintf(worker->model_directory, sizeof(worker->model_directory), "%s", worker->pending_directory);
                {
                    char phrase[LE_WAKE_MODEL_NAME_MAX];
                    (void)le_wake_model_label(worker->model_directory, phrase, sizeof(phrase),
                        worker->words[0].name, sizeof(worker->words[0].name));
                }
                worker->read_position = worker->write_position = worker->queued = 0;
                worker->accumulated = 0;
                memset(&worker->accumulated_observation, 0,
                       sizeof(worker->accumulated_observation));
                for (i = 0; i < WAKE_MAX_WORDS; ++i)
                    memset(&worker->words[i].decoder, 0,
                           sizeof(worker->words[i].decoder));
                if (!strcmp(worker->engine_name, "microwakeword"))
                    worker->words[0].decoder.mww_ignore_samples = 16000U;
                worker->inference_failed = 0;
                worker->last_inference_ns = 0;
                worker->reload_result = 0;
            }
            pthread_mutex_unlock(&worker->mutex);
            if (retired) le_wake_engine_destroy(retired);
            pthread_mutex_lock(&worker->mutex);
            worker->reload_requested = 0;
            pthread_cond_broadcast(&worker->condition);
            pthread_mutex_unlock(&worker->mutex);
            continue;
        }
        if ((worker->queued == 0 || worker->inference_failed) && worker->stopping) {
            pthread_mutex_unlock(&worker->mutex);
            break;
        }
        block = worker->queue[worker->read_position];
        worker->read_position =
            (worker->read_position + 1U) % WAKE_QUEUE_BLOCKS;
        --worker->queued;
        pthread_mutex_unlock(&worker->mutex);

        if (le_wake_engine_feed_words(
                worker->engine, block.samples, WAKE_BLOCK_SAMPLES,
                scores, WAKE_MAX_WORDS, &new_score) < 0) {
            worker->metrics.failed = 1;
            pthread_mutex_lock(&worker->mutex);
            worker->inference_failed = 1;
            pthread_mutex_unlock(&worker->mutex);
            /* Keep the existing worker dormant so a later reload can recover
             * without adding a second inference thread. No more PCM is fed
             * to the failed engine unless reinitialization succeeds. */
            continue;
        }
        if (!new_score) continue; /* Frontend history accumulation is not failure. */
        pthread_mutex_lock(&worker->mutex);
        worker->last_inference_ns = wake_now_ns();
        pthread_mutex_unlock(&worker->mutex);
        inference_us =
            le_wake_engine_last_inference_us(worker->engine);
        if (inference_us > worker->metrics.max_inference_us)
            worker->metrics.max_inference_us = inference_us;
        push_history(&worker->words[0].decoder, &block);
        decode_score(worker, &block, scores);
    }
    return NULL;
}

int le_wake_worker_start(struct le_wake_worker *worker,
                         const char *model_directory,
                         unsigned int threads,
                         float accept_threshold,
                         le_wake_event_callback callback,
                         void *callback_opaque)
{
    return le_wake_worker_start_words(
        worker, model_directory, threads, accept_threshold, NULL, NULL,
        callback, callback_opaque);
}

int le_wake_worker_start_words(struct le_wake_worker *worker,
    const char *directory, unsigned int threads, float threshold,
    const char *second, const char *second_name,
    le_wake_event_callback callback, void *opaque)
{
    return le_wake_worker_start_selected(worker, "executorch", directory, threads,
        threshold, second, second_name, callback, opaque);
}

int le_wake_worker_start_selected(struct le_wake_worker *worker,
                               const char *engine_name,
                               const char *model_directory,
                               unsigned int threads,
                               float accept_threshold,
                               const char *second_classifier,
                               const char *second_name,
                               le_wake_event_callback callback,
                               void *callback_opaque)
{
    struct wake_worker_impl *impl;
    pthread_condattr_t condition_attributes;

    if (!engine_name || (strcmp(engine_name, "executorch") && strcmp(engine_name, "microwakeword"))) return -1;
    if (!worker || worker->implementation ||
        !model_directory ||
        strnlen(model_directory, WAKE_MODEL_DIRECTORY_BYTES) >= WAKE_MODEL_DIRECTORY_BYTES ||
        !isfinite(accept_threshold) || accept_threshold <= 0.0f ||
        accept_threshold >= 1.0f)
        return -1;
    if (second_classifier &&
        (!second_name || !le_wake_model_name_valid(second_name) ||
         strnlen(second_classifier, WAKE_MODEL_DIRECTORY_BYTES) >=
             WAKE_MODEL_DIRECTORY_BYTES))
        return -1;
    impl = calloc(1, sizeof(*impl));
    if (!impl)
        return -1;
    memcpy(impl->model_directory, model_directory, strlen(model_directory) + 1);
    {
        char phrase[LE_WAKE_MODEL_NAME_MAX];

        if (le_wake_model_label(model_directory, phrase, sizeof(phrase),
                                impl->words[0].name, sizeof(impl->words[0].name)) < 0)
            snprintf(impl->words[0].name, sizeof(impl->words[0].name), "%s",
                     LE_WAKE_MODEL_STOCK_NAME);
    }
    if (second_classifier) {
        memcpy(impl->second_classifier, second_classifier,
               strlen(second_classifier) + 1);
        snprintf(impl->words[1].name, sizeof(impl->words[1].name), "%s",
                 second_name);
        impl->has_second = 1;
    }
    snprintf(impl->engine_name, sizeof(impl->engine_name), "%s", engine_name);
    if (!strcmp(engine_name, "microwakeword"))
        impl->words[0].decoder.mww_ignore_samples = 16000U;
    impl->threads = threads;
    impl->accept_threshold = accept_threshold;
    impl->callback = callback;
    impl->callback_opaque = callback_opaque;
    if (pthread_mutex_init(&impl->mutex, NULL) != 0)
        goto fail;
    if (pthread_condattr_init(&condition_attributes) != 0)
        goto fail_mutex;
    if (pthread_condattr_setclock(&condition_attributes, CLOCK_MONOTONIC) != 0) {
        pthread_condattr_destroy(&condition_attributes);
        goto fail_mutex;
    }
    if (pthread_cond_init(&impl->condition, &condition_attributes) != 0) {
        pthread_condattr_destroy(&condition_attributes);
        goto fail_mutex;
    }
    pthread_condattr_destroy(&condition_attributes);
#ifdef LE_WAKE_DUAL_ENGINE
    impl->engine = le_wake_engine_create_selected(engine_name, model_directory, threads,
        impl->has_second ? impl->second_classifier : NULL);
#else
    impl->engine = !strcmp(engine_name, "executorch") ? le_wake_engine_create_words(
        model_directory, threads, impl->has_second ? impl->second_classifier : NULL) : NULL;
#endif
    if (!impl->engine)
        goto fail_condition;
    if (pthread_create(&impl->thread, NULL, wake_thread, impl) != 0)
        goto fail_engine;
    impl->thread_started = 1;
    worker->implementation = impl;
    return 0;

fail_engine:
    le_wake_engine_destroy(impl->engine);
fail_condition:
    pthread_cond_destroy(&impl->condition);
fail_mutex:
    pthread_mutex_destroy(&impl->mutex);
fail:
    free(impl);
    return -1;
}

int le_wake_worker_submit(
    struct le_wake_worker *worker,
    const int16_t *samples,
    size_t count,
    const struct le_wake_observation *observation)
{
    struct wake_worker_impl *impl;
    size_t offset = 0;
    int dropped = 0;

    if (!worker || !worker->implementation ||
        !samples || !observation)
        return -1;
    impl = worker->implementation;
    while (offset < count) {
        size_t copying =
            WAKE_BLOCK_SAMPLES - impl->accumulated;

        if (copying > count - offset)
            copying = count - offset;
        memcpy(impl->accumulating + impl->accumulated,
               samples + offset, copying * sizeof(samples[0]));
        merge_observation(
            &impl->accumulated_observation, observation);
        impl->accumulated += copying;
        offset += copying;
        if (impl->accumulated == WAKE_BLOCK_SAMPLES) {
            pthread_mutex_lock(&impl->mutex);
            if (impl->queued == WAKE_QUEUE_BLOCKS) {
                ++impl->metrics.dropped_blocks;
                dropped = 1;
            } else {
                struct wake_block *block =
                    &impl->queue[impl->write_position];

                memcpy(block->samples, impl->accumulating,
                       sizeof(block->samples));
                block->observation =
                    impl->accumulated_observation;
                impl->write_position =
                    (impl->write_position + 1U) %
                    WAKE_QUEUE_BLOCKS;
                ++impl->queued;
                pthread_cond_signal(&impl->condition);
            }
            pthread_mutex_unlock(&impl->mutex);
            impl->accumulated = 0;
            memset(&impl->accumulated_observation, 0,
                   sizeof(impl->accumulated_observation));
        }
    }
    return dropped;
}

int le_wake_worker_set_near_miss(
    struct le_wake_worker *worker, float floor,
    le_wake_near_miss_callback callback, void *callback_opaque)
{
    struct wake_worker_impl *impl;

    if (!worker || !worker->implementation ||
        !(floor >= 0.0f && floor < 1.0f) ||
        (floor > 0.0f && !callback))
        return -1;
    impl = worker->implementation;
    pthread_mutex_lock(&impl->mutex);
    impl->near_miss_floor = floor;
    impl->near_miss_callback = floor > 0.0f ? callback : NULL;
    impl->near_miss_opaque = callback_opaque;
    pthread_mutex_unlock(&impl->mutex);
    return 0;
}

int le_wake_worker_set_threshold(
    struct le_wake_worker *worker, float accept_threshold)
{
    struct wake_worker_impl *impl;

    if (!worker || !worker->implementation ||
        !isfinite(accept_threshold) || accept_threshold <= 0.0f || accept_threshold >= 1.0f)
        return -1;
    impl = worker->implementation;
    pthread_mutex_lock(&impl->mutex);
    impl->accept_threshold = accept_threshold;
    pthread_mutex_unlock(&impl->mutex);
    return 0;
}

int le_wake_worker_reload(struct le_wake_worker *worker)
{
    return le_wake_worker_reload_selected(worker, NULL, NULL);
}

int le_wake_worker_reload_selected(struct le_wake_worker *worker,
    const char *engine, const char *directory)
{
    struct wake_worker_impl *impl;
    struct timespec deadline;
    int result;

    if (!worker || !worker->implementation ||
        clock_gettime(CLOCK_MONOTONIC, &deadline) != 0)
        return -1;
    deadline.tv_sec += WAKE_RELOAD_SECONDS;
    impl = worker->implementation;
    pthread_mutex_lock(&impl->mutex);
    if (!impl->thread_started || impl->stopping || impl->reload_requested) {
        pthread_mutex_unlock(&impl->mutex);
        return -1;
    }
    if ((engine && strcmp(engine, "executorch") && strcmp(engine, "microwakeword")) ||
        (directory && strnlen(directory, sizeof(impl->pending_directory)) >= sizeof(impl->pending_directory))) {
        pthread_mutex_unlock(&impl->mutex);
        return -1;
    }
    snprintf(impl->pending_engine, sizeof(impl->pending_engine), "%s", engine ? engine : impl->engine_name);
    snprintf(impl->pending_directory, sizeof(impl->pending_directory), "%s", directory ? directory : impl->model_directory);
    impl->reload_requested = 1;
    impl->reload_cancelled = 0;
    impl->reload_result = -1;
    pthread_cond_signal(&impl->condition);
    while (impl->reload_requested) {
        if (pthread_cond_timedwait(&impl->condition, &impl->mutex, &deadline) != 0 &&
            impl->reload_requested) {
            /* Publication is already irrevocable once reload_result is zero.
             * Slow retirement must not turn a committed success into a failure. */
            if (impl->reload_result == 0) {
                pthread_mutex_unlock(&impl->mutex);
                return 0;
            }
            /* ONNX initialization itself cannot be interrupted. Cancel its
             * publication, retain the current model and refuse another load
             * until this one retires on the worker. */
            impl->reload_cancelled = 1;
            pthread_mutex_unlock(&impl->mutex);
            return -1;
        }
    }
    result = impl->reload_result;
    pthread_mutex_unlock(&impl->mutex);
    return result;
}

void le_wake_worker_stop(
    struct le_wake_worker *worker,
    struct le_wake_worker_metrics *metrics)
{
    struct wake_worker_impl *impl;

    if (metrics)
        memset(metrics, 0, sizeof(*metrics));
    if (!worker || !worker->implementation)
        return;
    impl = worker->implementation;
    pthread_mutex_lock(&impl->mutex);
    impl->stopping = 1;
    pthread_cond_signal(&impl->condition);
    pthread_mutex_unlock(&impl->mutex);
    if (impl->thread_started)
        pthread_join(impl->thread, NULL);
    if (metrics)
        *metrics = impl->metrics;
    le_wake_engine_destroy(impl->engine);
    pthread_cond_destroy(&impl->condition);
    pthread_mutex_destroy(&impl->mutex);
    free(impl);
    worker->implementation = NULL;
}
