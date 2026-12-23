#define _POSIX_C_SOURCE 200809L

#include "voice_pipeline.h"

#include "adapter.h"
#include "voice_stream.h"
#include "voice_listening_led.h"
#include "voice_ns.h"
#include "voice_whisper.h"
#include "../json.h"

#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* Three seconds: room for a stop window's replay (below) as well as the
   wake word's own lead-in. */
#define PCM_RING_SAMPLES (16000U * 3U)
#define TRANSCRIPT_MAX 4096U
/*
 * Bounded recognition deadline. sttd itself endpoints at 20 seconds of audio;
 * this is the outer backstop so a wedged recognition becomes a timed-out turn
 * instead of a turn that silently never appears anywhere.
 */
#define RECOGNITION_TIMEOUT_MS 30000U
/*
 * A wake-free stop window is short on purpose. "Stop" is one word: a window
 * still decoding after this long is hearing music, a television or a
 * conversation, none of which is a stop, so it is closed and a fresh one
 * opened. After a stop was heard the next window waits briefly, so the tail
 * of the same word cannot act twice.
 */
#define STOP_WINDOW_MS 8000U
/*
 * A window that reaches its time limit while the recogniser is part way
 * through a word is given this long to endpoint it instead of being cut off:
 * closing the socket throws away the final transcript, so a "stop" spoken
 * across the boundary was otherwise never heard by either window.
 */
#define STOP_WINDOW_GRACE_MS 4000U
/*
 * A word that starts too close to the limit to be decoded in time is not
 * lost either: a window closed by its time limit is followed by one that
 * replays this much of the audio before it, so the whole word is in the next
 * window. Only windows that heard nothing usable are followed this way, so
 * nothing is ever acted on twice. 2.5 s, because the recogniser's first
 * partial comes up to a second after the word starts, and the streaming
 * Zipformer needs about 0.7 s of audio before a word to decode it (a stream
 * that starts closer than that turns "Alexa, stop" into "P").
 */
#define STOP_WINDOW_OVERLAP_SAMPLES (16000U * 5U / 2U)
#define STOP_COOLDOWN_MS 1500U
#define STOP_RETRY_MS 1000U

struct le_voice_pipeline {
    pthread_t capture_thread;
    pthread_t dispatch_thread;
    pthread_mutex_t mutex;
    pthread_cond_t dispatch_ready;
    int running;
    char wake_socket[LE_ADAPTER_PATH_MAX];
    char stt_socket[LE_ADAPTER_PATH_MAX];
    le_agent_session_fn session;
    const char *led;
    const char *curl_path;
    le_voice_pipeline_transcript_fn transcript_callback;
    void *callback_context;
    le_voice_pipeline_outcome_fn outcome_callback;
    void *outcome_context;
    le_voice_pipeline_turn_begin_fn turn_begin_callback;
    void *turn_begin_context;
    le_voice_pipeline_stop_fn stop_callback;
    void *stop_context;
    int stop_listen;
    /* Capture thread only: the open recognition is a wake-free stop window. */
    int stop_window;
    /* Capture thread only: the open stop window has decoded some speech. */
    int stop_window_speech;
    uint64_t recognition_timeout_ms;
    uint64_t stop_window_ms;
    uint64_t stop_window_grace_ms;
    int whisper_detect;
    int16_t whisper_window[PCM_RING_SAMPLES];
    int16_t pcm_ring[PCM_RING_SAMPLES];
    uint64_t ring_first_sample;
    size_t ring_count;
    size_t stt_line_used;
    char stt_line[LE_ADAPTER_MSG_MAX * 2U];
    char pending_transcript[TRANSCRIPT_MAX];
    struct le_voice_pipeline_turn pending_turn;
    int transcript_pending;
    int dispatching;
    int follow_up_pending;
    struct le_voice_pipeline_metrics metrics;
    /* Optional noise suppression on the speech sent to recognition (#401).
     * The flag is shared under mutex; the filter state belongs to the
     * capture thread, which runs it on every frame so the noise estimate is
     * settled before a wake. */
    int noise_suppression;
    int noise_suppression_reset;
    struct le_voice_ns ns;
};

static uint64_t monotonic_milliseconds(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000ULL +
           (uint64_t)now.tv_nsec / 1000000ULL;
}

static int pipeline_running(struct le_voice_pipeline *pipeline)
{
    int value;

    pthread_mutex_lock(&pipeline->mutex);
    value = pipeline->running;
    pthread_mutex_unlock(&pipeline->mutex);
    return value;
}

static void emit_outcome(struct le_voice_pipeline *pipeline, int status,
                         uint64_t detection_sample, int follow_up,
                         uint64_t stt_audio_ms, uint64_t stt_processing_ms,
                         uint64_t stt_total_ms)
{
    le_voice_pipeline_outcome_fn callback;
    void *context;
    struct le_voice_pipeline_outcome outcome;

    pthread_mutex_lock(&pipeline->mutex);
    callback = pipeline->outcome_callback;
    context = pipeline->outcome_context;
    if (status == LE_VOICE_TURN_STT_FAILED)
        ++pipeline->metrics.stt_failures;
    else if (status == LE_VOICE_TURN_CANCELLED)
        ++pipeline->metrics.cancellations;
    else if (status == LE_VOICE_TURN_TIMED_OUT)
        ++pipeline->metrics.timeouts;
    pthread_mutex_unlock(&pipeline->mutex);
    if (!callback)
        return;
    memset(&outcome, 0, sizeof(outcome));
    outcome.status = status;
    outcome.follow_up = follow_up;
    outcome.detection_sample = detection_sample;
    outcome.stt_audio_ms = stt_audio_ms;
    outcome.stt_processing_ms = stt_processing_ms;
    outcome.stt_total_ms = stt_total_ms;
    callback(context, &outcome);
}

/*
 * Notify the embedder that a turn's recognition is beginning, before any
 * terminal event for that turn can be emitted. The callback runs outside the
 * pipeline mutex so it may take its own locks.
 */
static void emit_turn_begin(struct le_voice_pipeline *pipeline,
                            uint64_t detection_sample)
{
    le_voice_pipeline_turn_begin_fn callback;
    void *context;

    pthread_mutex_lock(&pipeline->mutex);
    callback = pipeline->turn_begin_callback;
    context = pipeline->turn_begin_context;
    pthread_mutex_unlock(&pipeline->mutex);
    if (callback)
        callback(context, detection_sample);
}

static int write_all(int fd, const void *buffer, size_t size)
{
    const unsigned char *position = buffer;

    while (size) {
        ssize_t count = write(fd, position, size);

        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return -1;   /* errno is preserved for the caller to classify */
        position += count;
        size -= (size_t)count;
    }
    return 0;
}

static int read_line(int fd, char *buffer, size_t size)
{
    size_t used = 0;

    while (used + 1 < size) {
        ssize_t count = read(fd, buffer + used, 1);

        if (count < 0 && errno == EINTR)
            continue;
        if (count != 1)
            return -1;
        if (buffer[used++] == '\n') {
            buffer[used - 1] = '\0';
            return 0;
        }
    }
    return -1;
}

static int read_nonblocking_line(
    int fd, char *buffer, size_t size, size_t *used)
{
    while (*used + 1 < size) {
        char character;
        ssize_t count = read(fd, &character, 1);

        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        if (count <= 0)
            return -1;
        buffer[(*used)++] = character;
        if (character == '\n') {
            buffer[*used - 1] = '\0';
            *used = 0;
            return 1;
        }
    }
    return -1;
}

static int connect_socket(const char *path)
{
    struct sockaddr_un address;
    int fd;

    if (!path || strlen(path) >= sizeof(address.sun_path))
        return -1;
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, path);
    if (connect(fd, (struct sockaddr *)&address,
                sizeof(address)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int subscribe(const char *path, const char *command, char *tracking)
{
    char request[192];
    char response[LE_ADAPTER_MSG_MAX];
    int fd = connect_socket(path);
    int length;

    if (fd < 0)
        return -1;
    length = snprintf(
        request, sizeof(request),
        "{\"v\":1,\"id\":1,\"cmd\":\"%s\",\"args\":{}}\n",
        command);
    if (length <= 0 || length >= (int)sizeof(request) ||
        write_all(fd, request, (size_t)length) < 0 ||
        read_line(fd, response, sizeof(response)) < 0 ||
        !strstr(response, "\"ok\":true")) {
        close(fd);
        return -1;
    }
    if (tracking && strstr(response,"\"tracking_socket\"") &&
        (json_get_string(response,"tracking_socket",tracking,LE_ADAPTER_PATH_MAX)!=1 ||
         !tracking[0])) {
        close(fd);
        return -1;
    }
    return fd;
}

static unsigned long long json_unsigned(const char *json,
                                        const char *key,
                                        int *found)
{
    char needle[96];
    const char *position;
    char *end;
    unsigned long long value;

    *found = 0;
    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >=
        (int)sizeof(needle))
        return 0;
    position = strstr(json, needle);
    if (!position || !(position = strchr(position + strlen(needle), ':')))
        return 0;
    errno = 0;
    value = strtoull(position + 1, &end, 10);
    if (errno || end == position + 1)
        return 0;
    *found = 1;
    return value;
}

static void ring_append(struct le_voice_pipeline *pipeline,
                        const struct le_voice_stream_frame *frame)
{
    uint64_t expected =
        pipeline->ring_first_sample + pipeline->ring_count;
    size_t i;

    if (!pipeline->ring_count ||
        frame->first_sample != expected) {
        pipeline->ring_first_sample = frame->first_sample;
        pipeline->ring_count = 0;
    }
    for (i = 0; i < frame->sample_count; ++i) {
        uint64_t sample_index;

        if (pipeline->ring_count == PCM_RING_SAMPLES) {
            ++pipeline->ring_first_sample;
            --pipeline->ring_count;
        }
        sample_index =
            pipeline->ring_first_sample + pipeline->ring_count;
        pipeline->pcm_ring[sample_index % PCM_RING_SAMPLES] =
            frame->samples[i];
        ++pipeline->ring_count;
    }
}

static int ring_write_from(struct le_voice_pipeline *pipeline, int fd,
                           uint64_t first_sample)
{
    int16_t buffer[1024];
    uint64_t available_first = pipeline->ring_first_sample;
    uint64_t available_end = available_first + pipeline->ring_count;

    if (first_sample < available_first)
        first_sample = available_first;
    while (first_sample < available_end) {
        size_t count = (size_t)(available_end - first_sample);
        size_t i;

        if (count > sizeof(buffer) / sizeof(buffer[0]))
            count = sizeof(buffer) / sizeof(buffer[0]);
        for (i = 0; i < count; ++i)
            buffer[i] = pipeline->pcm_ring[
                (first_sample + i) % PCM_RING_SAMPLES];
        if (write_all(fd, buffer, count * sizeof(buffer[0])) < 0)
            return -1;
        first_sample += count;
    }
    return 0;
}

/*
 * Classify the request audio held in the ring from the detection sample to
 * the newest captured sample. Runs on the capture worker, the only writer of
 * the ring, so the ring needs no extra locking here.
 */
static int classify_turn_whisper(struct le_voice_pipeline *pipeline,
                                 uint64_t detection_sample)
{
    uint64_t first = detection_sample;
    uint64_t end = pipeline->ring_first_sample + pipeline->ring_count;
    struct le_voice_whisper_result result;
    size_t count = 0;

    pthread_mutex_lock(&pipeline->mutex);
    if (!pipeline->whisper_detect) {
        pthread_mutex_unlock(&pipeline->mutex);
        return 0;
    }
    pthread_mutex_unlock(&pipeline->mutex);
    if (first < pipeline->ring_first_sample)
        first = pipeline->ring_first_sample;
    for (; first < end; ++first)
        pipeline->whisper_window[count++] =
            pipeline->pcm_ring[first % PCM_RING_SAMPLES];
    if (le_voice_whisper_classify(pipeline->whisper_window, count,
                                  &result) != 0)
        return 0;
    return result.whispered;
}

static int queue_transcript(
    struct le_voice_pipeline *pipeline, const char *text,
    const struct le_voice_pipeline_turn *turn)
{
    int result = -1;

    pthread_mutex_lock(&pipeline->mutex);
    if (!pipeline->transcript_pending && !pipeline->dispatching &&
        strlen(text) < sizeof(pipeline->pending_transcript)) {
        strcpy(pipeline->pending_transcript, text);
        pipeline->pending_turn = *turn;
        pipeline->transcript_pending = 1;
        ++pipeline->metrics.completed_transcripts;
        pipeline->metrics.last_stt_audio_ms = turn->stt_audio_ms;
        pipeline->metrics.last_stt_processing_ms =
            turn->stt_processing_ms;
        pipeline->metrics.last_stt_total_ms =
            turn->stt_total_ms;
        pthread_cond_signal(&pipeline->dispatch_ready);
        result = 0;
    } else {
        ++pipeline->metrics.dropped_turns;
    }
    pthread_mutex_unlock(&pipeline->mutex);
    return result;
}

static int start_recognition(struct le_voice_pipeline *pipeline,
                             uint64_t detection_sample, int stop_window)
{
    int fd;

    /*
     * The turn begins here. Notify before recognition can fail so the embedder
     * captures per-turn context (the voice-history generation) ahead of any
     * clear that might land mid-turn. A stop window is not a turn.
     */
    if (!stop_window)
        emit_turn_begin(pipeline, detection_sample);
    fd = subscribe(pipeline->stt_socket, "recognize_stream", NULL);

    /* Non-blocking: while sttd is busy transcribing it stops reading, and a
       blocking write here would stall the loop that has to collect the
       transcript. */
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFL, 0);

        if (flags >= 0)
            (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    if (fd < 0)
        return -1;
    pipeline->stt_line_used = 0;
    if (ring_write_from(pipeline, fd, detection_sample) < 0) {
        close(fd);
        return -1;
    }
    pipeline->stop_window = stop_window;
    pipeline->stop_window_speech = 0;
    pthread_mutex_lock(&pipeline->mutex);
    if (stop_window)
        pipeline->metrics.stop_listening = 1;
    else
        pipeline->metrics.recognizing = 1;
    pthread_mutex_unlock(&pipeline->mutex);
    /* The listening ring means "your request is being heard". A stop window
       is not a request, and lighting it for a whole alarm would be noise. */
    if (!stop_window)
        le_voice_listening_feedback_set(1);
    return fd;
}

static void close_recognition(struct le_voice_pipeline *pipeline,
                              int *fd)
{
    int stop_window = pipeline->stop_window;
    int was_listening = *fd >= 0;

    if (*fd >= 0)
        close(*fd);
    *fd = -1;
    pipeline->stt_line_used = 0;
    pipeline->stop_window = 0;
    pipeline->stop_window_speech = 0;
    pthread_mutex_lock(&pipeline->mutex);
    if (stop_window)
        pipeline->metrics.stop_listening = 0;
    else
        pipeline->metrics.recognizing = 0;
    pthread_mutex_unlock(&pipeline->mutex);
    if (!stop_window) {
        le_voice_listening_feedback_set(0);
        /* Only a capture that was actually open ends audibly; the idle and
           shutdown calls, and a hidden stop window, must not chime. */
        if (was_listening)
            le_voice_listening_end_sound();
    }
}

/*
 * A stop window's line. Partial results are ignored: "stop" is only acted on
 * once the recogniser has endpointed the whole utterance, so "stop by the
 * shop" never gets as far as its first word. Returns 0 to keep reading, 1 when
 * the window is finished, 2 when it finished with a stop the embedder acted on.
 */
static int handle_stop_line(struct le_voice_pipeline *pipeline,
                            const char *line)
{
    char text[TRANSCRIPT_MAX];
    le_voice_pipeline_stop_fn callback;
    void *context;
    int acted = 0;

    if (strstr(line, "\"event\":\"transcript_partial\"")) {
        /* Something is being said: the window may run into its grace. */
        if (json_get_string(line, "text", text, sizeof(text)) > 0 && text[0])
            pipeline->stop_window_speech = 1;
        return 0;
    }
    if (!strstr(line, "\"event\":\"transcript\""))
        return 0;
    if (json_get_string(line, "text", text, sizeof(text)) < 1 || !text[0])
        return 1;
    pthread_mutex_lock(&pipeline->mutex);
    callback = pipeline->stop_listen ? pipeline->stop_callback : NULL;
    context = pipeline->stop_context;
    pthread_mutex_unlock(&pipeline->mutex);
    if (callback)
        acted = callback(context, text) == 1;
    if (!acted)
        return 1;
    pthread_mutex_lock(&pipeline->mutex);
    ++pipeline->metrics.stops_heard;
    pthread_mutex_unlock(&pipeline->mutex);
    return 2;
}

static int handle_stt_line(struct le_voice_pipeline *pipeline,
                           int stt_fd, const char *line,
                           uint64_t detection_sample, int follow_up)
{
    struct le_voice_pipeline_turn turn;
    char text[TRANSCRIPT_MAX];
    int found;

    (void)stt_fd;
    if (!strstr(line, "\"event\":\"transcript\""))
        return 0;
    if (json_get_string(line, "text", text, sizeof(text)) < 1)
        return -1;
    memset(&turn, 0, sizeof(turn));
    turn.detection_sample = detection_sample;
    turn.transcript_received_ms = monotonic_milliseconds();
    turn.stt_audio_ms = json_unsigned(
        line, "audio_ms", &found);
    if (!found)
        turn.stt_audio_ms = 0;
    turn.stt_processing_ms = json_unsigned(
        line, "processing_ms", &found);
    if (!found)
        turn.stt_processing_ms = 0;
    turn.stt_total_ms = json_unsigned(
        line, "total_ms", &found);
    if (!found)
        turn.stt_total_ms =
            turn.stt_audio_ms + turn.stt_processing_ms;
    turn.endpoint = strstr(line, "\"endpoint\":true") != NULL;
    turn.follow_up = follow_up;
    turn.whispered = classify_turn_whisper(pipeline, detection_sample);
    /* An empty final transcript is a recognition failure, not a turn. */
    if (!text[0])
        return -1;
    if (queue_transcript(pipeline, text, &turn) != 0)
        return 2;   /* recognised, but a turn was already in flight */
    return 1;
}

static void set_connection_metric(struct le_voice_pipeline *pipeline,
                                  int wake, int connected)
{
    pthread_mutex_lock(&pipeline->mutex);
    if (wake)
        pipeline->metrics.wake_connected = connected;
    else
        pipeline->metrics.audio_connected = connected;
    pthread_mutex_unlock(&pipeline->mutex);
}

static void close_connection(struct le_voice_pipeline *pipeline,
                             int *fd, int wake)
{
    if (*fd >= 0)
        close(*fd);
    *fd = -1;
    set_connection_metric(pipeline, wake, 0);
}

static uint64_t env_milliseconds(const char *name, uint64_t fallback,
                                 unsigned long minimum)
{
    const char *override = getenv(name);
    char *end;
    unsigned long value;

    if (!override || !override[0])
        return fallback;
    value = strtoul(override, &end, 10);
    return !*end && value >= minimum && value <= 600000UL ? value : fallback;
}

int le_voice_session_running(struct le_voice_pipeline *pipeline)
{
    return pipeline_running(pipeline);
}

void le_voice_session_audio(struct le_voice_pipeline *pipeline, int active)
{
    pthread_mutex_lock(&pipeline->mutex);
    pipeline->metrics.audio_connected = active;
    if (active) ++pipeline->metrics.wake_events;
    pthread_mutex_unlock(&pipeline->mutex);
}

static void *capture_worker(void *opaque)
{
    struct le_voice_pipeline *pipeline = opaque;
    int wake_fd = -1;
    int audio_fd = -1;
    int stt_fd = -1;
    uint64_t detection_sample = 0;
    int recognition_follow_up = 0;
    uint64_t recognition_started_ms = 0;
    uint64_t recognition_audio_ms = 0;
    uint64_t recognition_processing_ms = 0;
    uint64_t recognition_total_ms = 0;
    int recognition_active = 0;
    uint64_t stop_window_started_ms = 0;
    uint64_t stop_window_not_before_ms = 0;
    int stop_window_overlap = 0;

    while (pipeline_running(pipeline)) {
        struct pollfd descriptors[3];
        int poll_result;

        if (wake_fd < 0) {
            char tracking[LE_ADAPTER_PATH_MAX] = {0};
            wake_fd = subscribe(pipeline->wake_socket, "subscribe", tracking);
            set_connection_metric(pipeline, 1, wake_fd >= 0);
            if (wake_fd >= 0 && tracking[0] && pipeline->session) {
                close_connection(pipeline, &audio_fd, 0);
                if (stt_fd >= 0) close_recognition(pipeline, &stt_fd);
                recognition_active = 0;
                pipeline->ring_count = 0;
                memset(pipeline->pcm_ring, 0, sizeof(pipeline->pcm_ring));
                pipeline->session(wake_fd, tracking, pipeline->led,
                                  pipeline->curl_path, pipeline);
                close_connection(pipeline, &wake_fd, 1);
                continue;
            }
        }
        if (wake_fd >= 0 && audio_fd < 0) {
            audio_fd = subscribe(
                pipeline->wake_socket, "stream_audio", NULL);
            set_connection_metric(pipeline, 0, audio_fd >= 0);
        }
        if (wake_fd < 0 || audio_fd < 0) {
            struct timespec delay = {0, 250000000L};

            nanosleep(&delay, NULL);
            continue;
        }
        descriptors[0].fd = wake_fd;
        descriptors[0].events = POLLIN;
        descriptors[0].revents = 0;
        descriptors[1].fd = audio_fd;
        descriptors[1].events = POLLIN;
        descriptors[1].revents = 0;
        descriptors[2].fd = stt_fd;
        descriptors[2].events = stt_fd >= 0 ? POLLIN : 0;
        descriptors[2].revents = 0;
        poll_result = poll(descriptors, stt_fd >= 0 ? 3 : 2, 250);
        if (poll_result < 0 && errno == EINTR)
            continue;
        if (poll_result < 0)
            break;
        if ((descriptors[0].revents &
             (POLLERR | POLLHUP | POLLNVAL)) &&
            !(descriptors[0].revents & POLLIN)) {
            close_connection(pipeline, &wake_fd, 1);
            continue;
        }
        if ((descriptors[1].revents &
             (POLLERR | POLLHUP | POLLNVAL)) &&
            !(descriptors[1].revents & POLLIN)) {
            close_connection(pipeline, &audio_fd, 0);
            continue;
        }
        if (stt_fd >= 0 &&
            (descriptors[2].revents &
             (POLLERR | POLLHUP | POLLNVAL)) &&
            !(descriptors[2].revents & POLLIN)) {
            /* The recogniser closed without a usable transcript. */
            if (recognition_active)
                emit_outcome(pipeline, LE_VOICE_TURN_STT_FAILED,
                             detection_sample, recognition_follow_up,
                             recognition_audio_ms, recognition_processing_ms,
                             recognition_total_ms);
            recognition_active = 0;
            close_recognition(pipeline, &stt_fd);
            continue;
        }
        if (descriptors[1].revents & POLLIN) {
            struct le_voice_stream_frame frame;

            if (le_voice_stream_read_frame(audio_fd, &frame) != 1) {
                close_connection(pipeline, &audio_fd, 0);
                continue;
            }
            {
                int suppress, reset;

                pthread_mutex_lock(&pipeline->mutex);
                suppress = pipeline->noise_suppression;
                reset = pipeline->noise_suppression_reset;
                pipeline->noise_suppression_reset = 0;
                pthread_mutex_unlock(&pipeline->mutex);
                /* A gap in the sample index is a new stream: start over. */
                if (reset || (pipeline->ring_count &&
                              frame.first_sample !=
                                  pipeline->ring_first_sample +
                                      pipeline->ring_count))
                    le_voice_ns_reset(&pipeline->ns);
                if (suppress)
                    le_voice_ns_process(&pipeline->ns, frame.samples,
                                        frame.sample_count);
            }
            ring_append(pipeline, &frame);
            if (stt_fd >= 0 &&
                frame.first_sample + frame.sample_count >
                    detection_sample) {
                size_t offset = frame.first_sample < detection_sample
                    ? (size_t)(detection_sample - frame.first_sample) : 0;

                /* sttd stops draining this socket the moment its engine
                   endpoints, because it then blocks waiting for the STT
                   backend to transcribe.  We keep streaming into a socket
                   nobody is reading, and when sttd finally publishes the
                   transcript and closes, the write fails -- and tearing the
                   recognition down here discarded the transcript that had
                   already been sent.  Audio after the endpoint is useless
                   anyway, so drop it and leave the socket open for the poll
                   loop to deliver the result. */
                if (offset < frame.sample_count &&
                    write_all(stt_fd, frame.samples + offset,
                              (frame.sample_count - offset) *
                                  sizeof(frame.samples[0])) < 0 &&
                    errno != EAGAIN && errno != EWOULDBLOCK &&
                    errno != EPIPE && errno != ECONNRESET)
                    close_recognition(pipeline, &stt_fd);
            }
        }
        if (descriptors[0].revents & POLLIN) {
            char line[LE_ADAPTER_MSG_MAX];
            int found;
            uint64_t sample;

            if (read_line(wake_fd, line, sizeof(line)) < 0) {
                close_connection(pipeline, &wake_fd, 1);
                continue;
            }
            if (!strstr(line, "\"event\":\"wake_detected\""))
                continue;
            sample = json_unsigned(
                line, "detection_sample", &found);
            if (!found)
                continue;
            pthread_mutex_lock(&pipeline->mutex);
            ++pipeline->metrics.wake_events;
            if (pipeline->dispatching ||
                pipeline->transcript_pending ||
                (stt_fd >= 0 && !pipeline->stop_window)) {
                ++pipeline->metrics.dropped_turns;
                pthread_mutex_unlock(&pipeline->mutex);
                /* A wake that could not start a turn is a cancelled turn, not
                   a silent drop. */
                emit_outcome(pipeline, LE_VOICE_TURN_CANCELLED,
                             sample, 0, 0, 0, 0);
                continue;
            }
            pthread_mutex_unlock(&pipeline->mutex);
            /* The wake word always wins over a stop window. */
            if (stt_fd >= 0 && pipeline->stop_window)
                close_recognition(pipeline, &stt_fd);
            stop_window_overlap = 0;
            detection_sample = sample;
            recognition_follow_up = 0;
            recognition_started_ms = monotonic_milliseconds();
            recognition_audio_ms = 0;
            recognition_processing_ms = 0;
            recognition_total_ms = 0;
            stt_fd = start_recognition(
                pipeline, detection_sample, 0);
            if (stt_fd < 0) {
                pthread_mutex_lock(&pipeline->mutex);
                ++pipeline->metrics.dropped_turns;
                pthread_mutex_unlock(&pipeline->mutex);
                emit_outcome(pipeline, LE_VOICE_TURN_STT_FAILED,
                             detection_sample, 0, 0, 0, 0);
                recognition_active = 0;
            } else {
                recognition_active = 1;
            }
        }
        if (stt_fd >= 0 && descriptors[2].revents & POLLIN) {
            char line[LE_ADAPTER_MSG_MAX * 2U];
            int result;
            int line_result = read_nonblocking_line(
                stt_fd, pipeline->stt_line, sizeof(pipeline->stt_line),
                &pipeline->stt_line_used);

            if (line_result < 0) {
                if (recognition_active)
                    emit_outcome(pipeline, LE_VOICE_TURN_STT_FAILED,
                                 detection_sample, recognition_follow_up,
                                 recognition_audio_ms,
                                 recognition_processing_ms,
                                 recognition_total_ms);
                recognition_active = 0;
                close_recognition(pipeline, &stt_fd);
                continue;
            }
            if (line_result == 0)
                continue;
            snprintf(line, sizeof(line), "%s", pipeline->stt_line);
            if (pipeline->stop_window) {
                result = handle_stop_line(pipeline, line);
                if (result == 2)
                    stop_window_not_before_ms =
                        monotonic_milliseconds() + STOP_COOLDOWN_MS;
                if (result != 0)
                    close_recognition(pipeline, &stt_fd);
                continue;
            }
            result = handle_stt_line(
                pipeline, stt_fd, line, detection_sample,
                recognition_follow_up);
            if (result == 1) {
                recognition_active = 0;   /* transcript dispatched */
            } else if (result == -1) {
                if (recognition_active)
                    emit_outcome(pipeline, LE_VOICE_TURN_STT_FAILED,
                                 detection_sample, recognition_follow_up,
                                 recognition_audio_ms,
                                 recognition_processing_ms,
                                 recognition_total_ms);
                recognition_active = 0;
            } else if (result == 2) {
                if (recognition_active)
                    emit_outcome(pipeline, LE_VOICE_TURN_CANCELLED,
                                 detection_sample, recognition_follow_up,
                                 recognition_audio_ms,
                                 recognition_processing_ms,
                                 recognition_total_ms);
                recognition_active = 0;
            }
            if (result != 0)
                close_recognition(pipeline, &stt_fd);
        }
        if (stt_fd >= 0 && recognition_active &&
            recognition_started_ms &&
            monotonic_milliseconds() - recognition_started_ms >=
                pipeline->recognition_timeout_ms) {
            emit_outcome(pipeline, LE_VOICE_TURN_TIMED_OUT,
                         detection_sample, recognition_follow_up,
                         recognition_audio_ms, recognition_processing_ms,
                         recognition_total_ms);
            recognition_active = 0;
            close_recognition(pipeline, &stt_fd);
        }
        if (stt_fd >= 0 && pipeline->stop_window) {
            int keep;
            uint64_t open_ms =
                monotonic_milliseconds() - stop_window_started_ms;

            pthread_mutex_lock(&pipeline->mutex);
            keep = pipeline->stop_listen && !pipeline->follow_up_pending;
            pthread_mutex_unlock(&pipeline->mutex);
            if (!keep) {
                close_recognition(pipeline, &stt_fd);
            } else if (open_ms >= pipeline->stop_window_ms &&
                       (!pipeline->stop_window_speech ||
                        open_ms >= pipeline->stop_window_ms +
                                       pipeline->stop_window_grace_ms)) {
                close_recognition(pipeline, &stt_fd);
                stop_window_overlap = 1;
            }
        }
        if (stt_fd < 0) {
            int start_follow_up = 0;

            pthread_mutex_lock(&pipeline->mutex);
            if (pipeline->follow_up_pending &&
                !pipeline->dispatching &&
                !pipeline->transcript_pending &&
                pipeline->ring_count) {
                pipeline->follow_up_pending = 0;
                pipeline->metrics.follow_up_pending = 0;
                detection_sample =
                    pipeline->ring_first_sample + pipeline->ring_count;
                start_follow_up = 1;
            }
            pthread_mutex_unlock(&pipeline->mutex);
            if (start_follow_up) {
                recognition_follow_up = 1;
                recognition_started_ms = monotonic_milliseconds();
                recognition_audio_ms = 0;
                recognition_processing_ms = 0;
                recognition_total_ms = 0;
                stt_fd = start_recognition(
                    pipeline, detection_sample, 0);
                if (stt_fd < 0) {
                    pthread_mutex_lock(&pipeline->mutex);
                    ++pipeline->metrics.dropped_turns;
                    pthread_mutex_unlock(&pipeline->mutex);
                    emit_outcome(pipeline, LE_VOICE_TURN_STT_FAILED,
                                 detection_sample, 1, 0, 0, 0);
                    recognition_active = 0;
                } else {
                    recognition_active = 1;
                }
            }
        }
        if (stt_fd < 0) {
            uint64_t now = monotonic_milliseconds();
            int start_stop = 0;

            pthread_mutex_lock(&pipeline->mutex);
            if (pipeline->stop_listen && pipeline->stop_callback &&
                !pipeline->follow_up_pending &&
                !pipeline->transcript_pending && pipeline->ring_count &&
                now >= stop_window_not_before_ms) {
                /* From now on, never older audio: only a window following
                   one that ran out of time starts a little earlier. */
                uint64_t back = stop_window_overlap
                    ? (pipeline->ring_count < STOP_WINDOW_OVERLAP_SAMPLES
                           ? pipeline->ring_count
                           : STOP_WINDOW_OVERLAP_SAMPLES)
                    : 0;

                detection_sample =
                    pipeline->ring_first_sample + pipeline->ring_count - back;
                ++pipeline->metrics.stop_windows;
                start_stop = 1;
            }
            pthread_mutex_unlock(&pipeline->mutex);
            if (start_stop) {
                stop_window_overlap = 0;
                recognition_active = 0;
                stt_fd = start_recognition(pipeline, detection_sample, 1);
                stop_window_started_ms = now;
                if (stt_fd < 0)
                    stop_window_not_before_ms = now + STOP_RETRY_MS;
            }
        }
    }
    close_connection(pipeline, &wake_fd, 1);
    close_connection(pipeline, &audio_fd, 0);
    close_recognition(pipeline, &stt_fd);
    return NULL;
}

static void *dispatch_worker(void *opaque)
{
    struct le_voice_pipeline *pipeline = opaque;

    pthread_mutex_lock(&pipeline->mutex);
    while (pipeline->running) {
        char text[TRANSCRIPT_MAX];
        struct le_voice_pipeline_turn turn;

        while (pipeline->running && !pipeline->transcript_pending)
            pthread_cond_wait(
                &pipeline->dispatch_ready, &pipeline->mutex);
        if (!pipeline->running)
            break;
        strcpy(text, pipeline->pending_transcript);
        turn = pipeline->pending_turn;
        pipeline->transcript_pending = 0;
        pipeline->dispatching = 1;
        pipeline->metrics.dispatching = 1;
        pthread_mutex_unlock(&pipeline->mutex);
        pipeline->transcript_callback(
            pipeline->callback_context, text, &turn);
        pthread_mutex_lock(&pipeline->mutex);
        pipeline->dispatching = 0;
        pipeline->metrics.dispatching = 0;
    }
    pthread_mutex_unlock(&pipeline->mutex);
    return NULL;
}

struct le_voice_pipeline *le_voice_pipeline_start(
    const char *wake_socket, const char *stt_socket,
    le_voice_pipeline_transcript_fn transcript, void *context)
{
    return le_voice_pipeline_start_agent(wake_socket, stt_socket, transcript,
                                         context, NULL, NULL, NULL);
}

struct le_voice_pipeline *le_voice_pipeline_start_agent(
    const char *wake_socket, const char *stt_socket,
    le_voice_pipeline_transcript_fn transcript, void *context,
    le_agent_session_fn session, const char *led, const char *curl_path)
{
    struct le_voice_pipeline *pipeline;

    if (!wake_socket || !stt_socket || !transcript ||
        strlen(wake_socket) >= LE_ADAPTER_PATH_MAX ||
        strlen(stt_socket) >= LE_ADAPTER_PATH_MAX)
        return NULL;
    pipeline = calloc(1, sizeof(*pipeline));
    if (!pipeline)
        return NULL;
    strcpy(pipeline->wake_socket, wake_socket);
    strcpy(pipeline->stt_socket, stt_socket);
    pipeline->transcript_callback = transcript;
    pipeline->session = session;
    pipeline->led = led;
    pipeline->curl_path = curl_path;
    pipeline->callback_context = context;
    pipeline->recognition_timeout_ms = RECOGNITION_TIMEOUT_MS;
    /* Tests shorten the stop window and its grace to exercise the
       boundary. */
    pipeline->stop_window_ms =
        env_milliseconds("LE_VOICE_STOP_WINDOW_MS", STOP_WINDOW_MS, 1);
    pipeline->stop_window_grace_ms =
        env_milliseconds("LE_VOICE_STOP_GRACE_MS", STOP_WINDOW_GRACE_MS, 0);
    if (le_voice_ns_init(&pipeline->ns,
                         LE_VOICE_NS_DEFAULT_ATTENUATION_DB) < 0) {
        free(pipeline);
        return NULL;
    }
    {
        const char *override = getenv("LE_VOICE_STT_TIMEOUT_MS");

        if (override && override[0]) {
            char *end;
            unsigned long value = strtoul(override, &end, 10);

            if (!*end && value > 0 && value <= 600000UL)
                pipeline->recognition_timeout_ms = value;
        }
    }
    if (pthread_mutex_init(&pipeline->mutex, NULL) != 0)
        goto fail_mutex;
    if (pthread_cond_init(&pipeline->dispatch_ready, NULL) != 0)
        goto fail_condition;
    pipeline->running = 1;
    pipeline->metrics.running = 1;
    if (pthread_create(
            &pipeline->dispatch_thread, NULL,
            dispatch_worker, pipeline) != 0)
        goto fail_threads;
    if (pthread_create(
            &pipeline->capture_thread, NULL,
            capture_worker, pipeline) != 0) {
        pthread_mutex_lock(&pipeline->mutex);
        pipeline->running = 0;
        pthread_cond_broadcast(&pipeline->dispatch_ready);
        pthread_mutex_unlock(&pipeline->mutex);
        pthread_join(pipeline->dispatch_thread, NULL);
        goto fail_threads;
    }
    return pipeline;

fail_threads:
    pthread_cond_destroy(&pipeline->dispatch_ready);
fail_condition:
    pthread_mutex_destroy(&pipeline->mutex);
fail_mutex:
    free(pipeline);
    return NULL;
}

int le_voice_pipeline_request_follow_up(
    struct le_voice_pipeline *pipeline)
{
    int result = -1;

    if (!pipeline)
        return -1;
    pthread_mutex_lock(&pipeline->mutex);
    if (pipeline->running && !pipeline->follow_up_pending) {
        pipeline->follow_up_pending = 1;
        pipeline->metrics.follow_up_pending = 1;
        ++pipeline->metrics.follow_up_listens;
        result = 0;
    }
    pthread_mutex_unlock(&pipeline->mutex);
    return result;
}

void le_voice_pipeline_set_stop_callback(
    struct le_voice_pipeline *pipeline,
    le_voice_pipeline_stop_fn stop, void *context)
{
    if (!pipeline)
        return;
    pthread_mutex_lock(&pipeline->mutex);
    pipeline->stop_callback = stop;
    pipeline->stop_context = context;
    pthread_mutex_unlock(&pipeline->mutex);
}

void le_voice_pipeline_set_stop_listen(
    struct le_voice_pipeline *pipeline, int active)
{
    if (!pipeline)
        return;
    pthread_mutex_lock(&pipeline->mutex);
    pipeline->stop_listen = active ? 1 : 0;
    pipeline->metrics.stop_listen_requested = pipeline->stop_listen;
    pthread_mutex_unlock(&pipeline->mutex);
}

void le_voice_pipeline_set_outcome_callback(
    struct le_voice_pipeline *pipeline,
    le_voice_pipeline_outcome_fn outcome, void *context)
{
    if (!pipeline)
        return;
    pthread_mutex_lock(&pipeline->mutex);
    pipeline->outcome_callback = outcome;
    pipeline->outcome_context = context;
    pthread_mutex_unlock(&pipeline->mutex);
}

void le_voice_pipeline_set_noise_suppression(
    struct le_voice_pipeline *pipeline, int enabled)
{
    if (!pipeline)
        return;
    pthread_mutex_lock(&pipeline->mutex);
    if (enabled && !pipeline->noise_suppression)
        pipeline->noise_suppression_reset = 1;
    pipeline->noise_suppression = enabled ? 1 : 0;
    pipeline->metrics.noise_suppression = pipeline->noise_suppression;
    pthread_mutex_unlock(&pipeline->mutex);
}

void le_voice_pipeline_set_whisper_detection(
    struct le_voice_pipeline *pipeline, int enabled)
{
    if (!pipeline)
        return;
    pthread_mutex_lock(&pipeline->mutex);
    pipeline->whisper_detect = enabled ? 1 : 0;
    pthread_mutex_unlock(&pipeline->mutex);
}

void le_voice_pipeline_set_turn_begin_callback(
    struct le_voice_pipeline *pipeline,
    le_voice_pipeline_turn_begin_fn turn_begin, void *context)
{
    if (!pipeline)
        return;
    pthread_mutex_lock(&pipeline->mutex);
    pipeline->turn_begin_callback = turn_begin;
    pipeline->turn_begin_context = context;
    pthread_mutex_unlock(&pipeline->mutex);
}

void le_voice_pipeline_get_metrics(
    struct le_voice_pipeline *pipeline,
    struct le_voice_pipeline_metrics *metrics)
{
    if (!pipeline || !metrics)
        return;
    pthread_mutex_lock(&pipeline->mutex);
    *metrics = pipeline->metrics;
    pthread_mutex_unlock(&pipeline->mutex);
}

void le_voice_pipeline_stop(struct le_voice_pipeline *pipeline)
{
    if (!pipeline)
        return;
    pthread_mutex_lock(&pipeline->mutex);
    pipeline->running = 0;
    pipeline->metrics.running = 0;
    pthread_cond_broadcast(&pipeline->dispatch_ready);
    pthread_mutex_unlock(&pipeline->mutex);
    pthread_join(pipeline->capture_thread, NULL);
    pthread_join(pipeline->dispatch_thread, NULL);
    pthread_cond_destroy(&pipeline->dispatch_ready);
    pthread_mutex_destroy(&pipeline->mutex);
    free(pipeline);
}
