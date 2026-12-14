#define _POSIX_C_SOURCE 200809L

#include "adapter.h"
#include "clap_detector.h"
#include "smoke_alarm_detector.h"
#include "voice_aec.h"
#include "voice_aec_guard.h"
#include "voice_dsp.h"
#include "voice_reference.h"
#include "voice_stream.h"
#include "wake_arbiter.h"
#include "wake_led.h"
#include "wake_worker.h"
#include "wake_model.h"
#include "voice_clip_store.h"
#include "../json.h"

#include "wake_health.h"
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_MIC_SOCKET "/run/libreecho/mic.sock"
#define DEFAULT_WAKE_SOCKET LE_ADAPTER_WAKEWORD_SOCK
#define DEFAULT_LED_SOCKET LE_ADAPTER_LED_SOCK
#define DEFAULT_REFERENCE_SOCKET \
    "/run/libreecho-audio/aec-reference.sock"
#ifdef LE_WAKE_DUAL_ENGINE
#define WAKE_MODEL_ROOT "/usr/local/share/libreecho/wakeword"
#define DEFAULT_MODEL_DIRECTORY WAKE_MODEL_ROOT "/openwakeword"
#define DEFAULT_MWW_DIRECTORY WAKE_MODEL_ROOT "/microwakeword/alexa"
#else
#define DEFAULT_MODEL_DIRECTORY "/usr/share/libreecho/openwakeword"
#endif
#define MIC_BUFFER_BYTES (LE_VOICE_AEC_FRAME_SAMPLES * 2U * 8U)
#define PREROLL_SAMPLES (LE_VOICE_AEC_RATE * 3U)
#define REFERENCE_TIMEOUT_NS 250000000ULL
#define WAKE_ACCEPT_THRESHOLD 0.55f
/* The classifier of a model folder: the one file a second word needs. */
#define WAKE_CLASSIFIER_FILE "alexa_v0.1.onnx"
/* Reported in the startup line; the device build links ExecuTorch, the host
 * voice-e2e harness links the ONNX Runtime reference engine. */
#ifndef LE_WAKE_ENGINE_LABEL
#define LE_WAKE_ENGINE_LABEL "openwakeword-onnx"
#endif
#define WAKE_SECOND_PATH_BYTES 1024U
#define MAX_WAKE_SUBSCRIBERS 4U
#define MAX_AUDIO_SUBSCRIBERS 2U
/* Nearest-device answering (#408): the owner's switch is in the web config,
 * the house key beside it. Fixed paths, not arguments: the init script ships
 * in the ramdisk and must work with older waked payloads. */
#define DEFAULT_WEB_CONFIG "/data/libreecho/config/web-config.json"
#define DEFAULT_PEER_KEY "/data/libreecho/config/peer.key"
/* The wake word's level is measured over this much audio before detection. */
#define ARB_LEVEL_SAMPLES (LE_VOICE_AEC_RATE * 8U / 10U)

struct waked_config {
    const char *socket_path;
    const char *led_socket;
    const char *mic_socket;
    const char *reference_socket;
    const char *model_directory;
    const char *dump_path;
    unsigned int dump_seconds;
    unsigned int wake_threads;
    unsigned int vad_floor_rms;
    float wake_threshold;
    /* Optional second wake word: a model folder whose classifier runs on the
     * first model's features. Its folder name is the word's name. */
    const char *second_model_directory;
#ifdef LE_WAKE_DUAL_ENGINE
    const char *engine;
    const char *mww_directory;
    const char *config_path;
#endif
};

struct waked_ipc {
    int listen_fd;
    int event_pipe[2];
    int subscribers[MAX_WAKE_SUBSCRIBERS];
    int audio_subscribers[MAX_AUDIO_SUBSCRIBERS];
    unsigned int detected_count;
    unsigned int clap_count;
    unsigned int smoke_alarm_count;
    int sensitivity;
#ifdef LE_WAKE_DUAL_ENGINE
    const struct waked_config *config;
    char engine[32];
    int engine_fallback;
    int engine_sensitivity[2];
#endif
    struct le_wake_event last_event;
    /* The phrase and model name of the model this process runs. */
    char wake_phrase[LE_WAKE_MODEL_NAME_MAX];
    char wake_model[LE_WAKE_MODEL_NAME_MAX];
    struct le_wake_led led;
    struct le_clap_detector clap;
    struct le_smoke_alarm_detector smoke_alarm;
    struct le_wake_arbiter arbiter;
    /* A detection waiting for the other devices' claims. */
    int arb_pending;
    struct le_wake_event arb_event;
    /* The preroll ring, to measure how loud the wake word was. */
    const int16_t *preroll;
    const size_t *preroll_position;
    uint64_t samples_written;
};

struct waked_metrics {
    uint64_t processed_frames;
    uint64_t last_capture_ns;
    uint64_t aec_frames;
    uint64_t vad_active_frames;
    uint64_t vad_noise_energy;
    uint64_t dump_samples;
    uint64_t wake_scores;
    uint64_t wake_events;
    unsigned int max_inference_us;
    float max_wake_score;
    int vad_active;
    int playback_active;
    unsigned int vad_floor_rms;
};

#ifdef LE_WAKE_DUAL_ENGINE
/* Read the same persisted field as the API; absent legacy fields mean ET.
 * Runtime switches use this only when the caller did not send an engine. */
static int configured_engine(const struct waked_config *config, char out[32], int sensitivities[2])
{
    char document[32769];
    FILE *file;
    size_t length;
    int result;
    snprintf(out, 32, "%s", config->engine);
    file = fopen(config->config_path, "rb");
    if (!file) return errno == ENOENT ? 0 : -1;
    length = fread(document, 1, sizeof(document) - 1, file);
    result = ferror(file) || !feof(file);
    fclose(file);
    document[length] = '\0';
    if (result || !json_valid_object(document, length) ||
        json_duplicate_key(document, length, "wake_engine")) return -1;
    result = json_get_string_top_level(document, "wake_engine", out, 32);
    if (result < 0 || (strcmp(out, "executorch") && strcmp(out, "microwakeword"))) return -1;
    {
        const char *keys[] = { "executorch_sensitivity", "microwakeword_sensitivity", "wake_sensitivity" };
        unsigned int i;
        for (i = 0; i < 3; ++i) {
            long long value = 0;
            result = json_get_int64_top_level(document, keys[i], &value);
            if (result < 0 || json_duplicate_key(document, length, keys[i]) ||
                (result > 0 && (value < 0 || value > 100))) return -1;
            if (result > 0) sensitivities[i < 2 ? i : (unsigned int)!strcmp(out, "microwakeword")] = (int)value;
        }
    }
    return 0;
}
#endif

static volatile sig_atomic_t running = 1;

static void signal_handler(int signo)
{
    (void)signo;
    running = 0;
}

static uint64_t monotonic_nanoseconds(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000000000ULL +
           (uint64_t)now.tv_nsec;
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);

    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int write_all(int fd, const void *buffer, size_t size)
{
    const unsigned char *p = buffer;

    while (size > 0) {
        ssize_t count = write(fd, p, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return -1;
        p += count;
        size -= (size_t)count;
    }
    return 0;
}

static int read_request_line(int fd, char *buffer, size_t size)
{
    size_t used = 0;

    while (used + 1 < size) {
        struct pollfd descriptor;
        ssize_t count;

        descriptor.fd = fd;
        descriptor.events = POLLIN;
        descriptor.revents = 0;
        if (poll(&descriptor, 1, 250) <= 0)
            return -1;
        count = read(fd, buffer + used, 1);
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

static int respond(int fd, unsigned long id, int ok,
                   const char *payload)
{
    char response[LE_ADAPTER_MSG_MAX];
    int length = ok
        ? le_adapter_respond_ok(
              response, sizeof(response), id, payload)
        : le_adapter_respond_err(
              response, sizeof(response), id, payload);

    return length < 0
        ? -1 : write_all(fd, response, (size_t)length);
}

static int connect_mic_stream(const char *socket_path)
{
    static const char request[] =
        "{\"v\":1,\"id\":1,\"cmd\":\"stream_mono\",\"args\":{}}\n";
    struct sockaddr_un address;
    char response[1024];
    size_t used = 0;
    int fd;

    if (strlen(socket_path) >= sizeof(address.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, socket_path);
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        write_all(fd, request, sizeof(request) - 1) < 0)
        goto fail;
    while (used + 1 < sizeof(response)) {
        ssize_t count = read(fd, response + used, 1);

        if (count < 0 && errno == EINTR)
            continue;
        if (count != 1)
            goto fail;
        if (response[used++] == '\n')
            break;
    }
    response[used] = '\0';
    if (!strstr(response, "\"ok\":true") ||
        !strstr(response, "\"format\":\"pcm_s16_le\"") ||
        !strstr(response, "\"calibration_applied\":true")) {
        errno = EPROTO;
        goto fail;
    }
    if (set_nonblocking(fd) < 0)
        goto fail;
    return fd;

fail:
    close(fd);
    return -1;
}

static void preroll_write(int16_t *preroll, size_t *position,
                          const int16_t *samples, size_t count)
{
    size_t i;

    for (i = 0; i < count; ++i) {
        preroll[*position] = samples[i];
        *position = (*position + 1) % PREROLL_SAMPLES;
    }
}

#ifdef LE_WAKE_ENGINE_ONNX
static float sensitivity_threshold(int sensitivity)
{
    float threshold = 0.85f - (float)sensitivity * 0.0044f;

    if (threshold < 0.30f)
        threshold = 0.30f;
    if (threshold > 0.85f)
        threshold = 0.85f;
    return threshold;
}
#endif

static int threshold_sensitivity(float threshold)
{
    int sensitivity =
        (int)((0.85f - threshold) / 0.0044f + 0.5f);

    if (sensitivity < 0)
        sensitivity = 0;
    if (sensitivity > 100)
        sensitivity = 100;
    return sensitivity;
}

static void send_to_wake_subscribers(struct waked_ipc *ipc,
                                     const char *message, int length)
{
    size_t i;

    for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
        int fd = ipc->subscribers[i];

        if (fd < 0)
            continue;
        if (send(fd, message, (size_t)length,
                 MSG_DONTWAIT | MSG_NOSIGNAL) != length) {
            close(fd);
            ipc->subscribers[i] = -1;
        }
    }
}

/*
 * Clap events travel on the wake subscriber stream as their own event type.
 * Existing consumers select on wake_detected and ignore anything else, so a
 * clap never starts a voice turn.
 */
static void publish_clap_event(struct waked_ipc *ipc,
                               const struct le_clap_event *event)
{
    char data[128];
    char message[LE_ADAPTER_MSG_MAX];
    int length;

    ++ipc->clap_count;
    if (snprintf(
            data, sizeof(data),
            "{\"detection_sample\":%llu,\"claps\":%u}",
            (unsigned long long)event->detection_sample,
            event->claps) >= (int)sizeof(data))
        return;
    length = le_adapter_format_event(
        message, sizeof(message), "clap_detected", data);
    if (length < 0)
        return;
    send_to_wake_subscribers(ipc, message, length);
}

/*
 * Smoke alarm T3 events use the same subscriber stream as claps. They are
 * reported as smoke_alarm_detected and never start a voice turn.
 */
static void publish_smoke_alarm_event(
    struct waked_ipc *ipc, const struct le_smoke_alarm_event *event)
{
    char data[128];
    char message[LE_ADAPTER_MSG_MAX];
    int length;

    ++ipc->smoke_alarm_count;
    if (snprintf(
            data, sizeof(data),
            "{\"detection_sample\":%llu,\"pulses\":%u}",
            (unsigned long long)event->detection_sample,
            event->pulses) >= (int)sizeof(data))
        return;
    length = le_adapter_format_event(
        message, sizeof(message), "smoke_alarm_detected", data);
    if (length < 0)
        return;
    send_to_wake_subscribers(ipc, message, length);
}

#ifdef LE_WAKE_ENGINE_ONNX
/* Wake near-miss floor. Peaks at or above this, with speech, that stay under
 * the accept threshold are kept as clips when the owner has enabled them. */
#define WAKE_NEAR_MISS_FLOOR 0.35f

/*
 * Runs on the wake inference thread. Each near miss is one bounded clip write,
 * taken only when the owner has enabled clip capture; the settings file is
 * read here, so a change applies on the next near miss without a restart.
 */
static void wake_near_miss_received(
    const struct le_wake_near_miss *miss,
    const int16_t *samples, size_t count, void *opaque)
{
    struct le_voice_clip_settings settings;
    const char *directory = le_voice_clip_directory();

    (void)opaque;
    (void)miss;
    if (le_voice_clip_settings_load(directory, &settings) != 0 ||
        !settings.near_miss_enabled)
        return;
    if (count > LE_VOICE_CLIP_MAX_SAMPLES)
        count = LE_VOICE_CLIP_MAX_SAMPLES;
    if (le_voice_clip_write(directory, "near", samples, count,
                            (long long)time(NULL)) < 0)
        fprintf(stderr, "waked: near-miss clip not stored\n");
}
#endif

static void publish_wake_event(struct waked_ipc *ipc,
                               const struct le_wake_event *event)
{
    char data[512];
    char message[LE_ADAPTER_MSG_MAX];
    int length;

    ++ipc->detected_count;
    ipc->last_event = *event;
    fprintf(stderr,
            "waked: wake_event sample=%llu score=%.6f "
            "vad_score=%.3f playback=%s model=%s\n",
            (unsigned long long)event->detection_sample,
            event->score, event->vad_score,
            event->playback_active ? "true" : "false",
            event->model_name);
    if (snprintf(
            data, sizeof(data),
            "{\"detection_sample\":%llu,\"score\":%.6f,"
            "\"vad_score\":%.3f,\"playback_active\":%s,"
            "\"model\":\"%s\"}",
            (unsigned long long)event->detection_sample,
            event->score, event->vad_score,
            event->playback_active ? "true" : "false",
            event->model_name) < (int)sizeof(data)) {
        length = le_adapter_format_event(
            message, sizeof(message), "wake_detected", data);
        if (length >= 0)
            send_to_wake_subscribers(ipc, message, length);
    }
    /*
     * The LED cue comes after the event is out.  With the direction ring
     * enabled it asks micd for the talker beam, a bounded but blocking
     * socket round trip; HA and agentd start capture on this event, so a
     * slow micd must delay only the light, never the turn.
     */
    if (le_wake_led_trigger(
            &ipc->led, monotonic_nanoseconds()) != LE_ADAPTER_OK)
        fprintf(stderr,
                "waked: warning: unable to start wake LED indicator\n");
}

static uint64_t monotonic_milliseconds(void)
{
    return monotonic_nanoseconds() / 1000000ULL;
}

/* Level of the ARB_LEVEL_SAMPLES before the detection, from the preroll. */
static int wake_level(const struct waked_ipc *ipc, uint64_t detection_sample)
{
    static int16_t window[ARB_LEVEL_SAMPLES];
    uint64_t end = detection_sample, start, held;
    size_t count, i, position;

    if (!ipc->preroll || !ipc->samples_written)
        return LE_WAKE_ARB_LEVEL_MIN;
    if (end > ipc->samples_written)
        end = ipc->samples_written;
    held = ipc->samples_written < PREROLL_SAMPLES
        ? ipc->samples_written : PREROLL_SAMPLES;
    start = end > ARB_LEVEL_SAMPLES ? end - ARB_LEVEL_SAMPLES : 0;
    if (start < ipc->samples_written - held)
        start = ipc->samples_written - held;
    if (end <= start)
        return LE_WAKE_ARB_LEVEL_MIN;
    count = (size_t)(end - start);
    /* *preroll_position is where sample samples_written goes next. */
    position = (*ipc->preroll_position + PREROLL_SAMPLES -
                (size_t)(ipc->samples_written - start)) % PREROLL_SAMPLES;
    for (i = 0; i < count; ++i)
        window[i] = ipc->preroll[(position + i) % PREROLL_SAMPLES];
    return le_wake_level(window, count);
}

/* A wake was detected here. With nearest-device answering on, it is held
 * until the other devices' claims are in; otherwise it goes out at once. */
static void wake_detected_here(struct waked_ipc *ipc,
                               const struct le_wake_event *event)
{
    int level, rc;

    if (ipc->arb_pending) {
        fprintf(stderr, "waked: wake ignored: the previous one is "
                "still being settled\n");
        return;
    }
    level = wake_level(ipc, event->detection_sample);
    rc = le_wake_arbiter_claim(&ipc->arbiter, monotonic_milliseconds(),
                               (long long)time(NULL), level,
                               le_wake_score_milli(event->score));
    if (rc == LE_WAKE_ARB_OFF) {
        publish_wake_event(ipc, event);
    } else if (rc == LE_WAKE_ARB_PENDING) {
        ipc->arb_pending = 1;
        ipc->arb_event = *event;
    }
}

static void arbiter_tick(struct waked_ipc *ipc)
{
    int rc = le_wake_arbiter_tick(&ipc->arbiter, monotonic_milliseconds(),
                                  (long long)time(NULL));

    if (!ipc->arb_pending || rc == LE_WAKE_ARB_PENDING)
        return;
    ipc->arb_pending = 0;
    /* WON, or switched off mid-window (IDLE): answer as before. */
    if (rc != LE_WAKE_ARB_LOST)
        publish_wake_event(ipc, &ipc->arb_event);
}

#ifdef LE_WAKE_ENGINE_ONNX
static void wake_event_received(
    const struct le_wake_event *event, void *opaque)
{
    struct waked_ipc *ipc = opaque;

    if (write(ipc->event_pipe[1], event, sizeof(*event)) < 0 &&
        errno != EAGAIN && errno != EWOULDBLOCK)
        running = 0;
}
#endif

static int parse_sensitivity(const char *args, int *sensitivity)
{
    const char *value = strstr(args, "\"sensitivity\"");
    char *end;
    long parsed;

    if (!value || !(value = strchr(value, ':')))
        return -1;
    errno = 0;
    parsed = strtol(value + 1, &end, 10);
    if (errno || end == value + 1 || parsed < 0 || parsed > 100)
        return -1;
    *sensitivity = (int)parsed;
    return 0;
}

/*
 * Free the slot of any subscriber that has hung up. A slot was otherwise
 * freed only when a send to it failed, and event sends happen only on a wake
 * word: a client that subscribed and went away while the room was quiet held
 * its slot indefinitely, and a few of those made every later subscriber --
 * including the satellite's wake path -- fail with "subscriber limit
 * reached". Subscribers never send after subscribing, so an orderly EOF or a
 * socket error on a non-blocking peek means the peer is gone.
 */
static int subscriber_gone(int fd)
{
    char byte;
    ssize_t count = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);

    if (count == 0)
        return 1;
    if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
        errno != EINTR)
        return 1;
    return 0;
}

static void reap_subscribers(struct waked_ipc *ipc)
{
    size_t i;

    for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
        if (ipc->subscribers[i] >= 0 && subscriber_gone(ipc->subscribers[i])) {
            close(ipc->subscribers[i]);
            ipc->subscribers[i] = -1;
        }
    }
    for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
        if (ipc->audio_subscribers[i] >= 0 &&
            subscriber_gone(ipc->audio_subscribers[i])) {
            close(ipc->audio_subscribers[i]);
            ipc->audio_subscribers[i] = -1;
        }
    }
}

static int add_subscriber(struct waked_ipc *ipc, int client_fd)
{
    size_t i;

    for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
        if (ipc->subscribers[i] < 0) {
            ipc->subscribers[i] = client_fd;
            return 0;
        }
    }
    return -1;
}

static int add_audio_subscriber(struct waked_ipc *ipc, int client_fd)
{
    size_t i;

    if (set_nonblocking(client_fd) < 0)
        return -1;
    for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
        if (ipc->audio_subscribers[i] < 0) {
            ipc->audio_subscribers[i] = client_fd;
            return 0;
        }
    }
    return -1;
}

static void publish_audio_frame(struct waked_ipc *ipc,
                                uint64_t first_sample,
                                const int16_t *samples,
                                size_t count)
{
    size_t i;

    for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
        int fd = ipc->audio_subscribers[i];

        if (fd < 0)
            continue;
        if (le_voice_stream_write_frame(
                fd, first_sample, samples, count, 0) < 0) {
            close(fd);
            ipc->audio_subscribers[i] = -1;
        }
    }
}

static void handle_control_client(
    struct waked_ipc *ipc,
    struct le_wake_worker *wake_worker,
    const struct waked_metrics *metrics,
    int client_fd)
{
    char message[LE_ADAPTER_MSG_MAX];
    char command[64];
    char status[1280];
    char arbitration[192];
    char *args = NULL;
    unsigned long id = 0;

#ifndef LE_WAKE_ENGINE_ONNX
    (void)wake_worker;
#endif
    if (read_request_line(
            client_fd, message, sizeof(message)) < 0 ||
        le_adapter_parse_request(
            message, command, sizeof(command), &args, &id) < 0) {
        (void)respond(client_fd, id, 0, "malformed request");
        close(client_fd);
        return;
    }
    if (!strcmp(command, "status")) {
        int model_loaded = 0, inference_age_ms = -1;
        int capture_age_ms = le_wake_age_ms(monotonic_nanoseconds(), metrics->last_capture_ns);
#ifdef LE_WAKE_ENGINE_ONNX
        model_loaded = le_wake_worker_health(wake_worker, &inference_age_ms);
#endif
        if (le_wake_arbiter_status_json(&ipc->arbiter, arbitration,
                                        sizeof(arbitration)) < 0)
            snprintf(arbitration, sizeof(arbitration), "null");
        snprintf(
            status, sizeof(status),
            "{\"enabled\":true,\"wake_word\":\"%s\","
            "\"model_status\":\"%s\",\"sensitivity\":%d,"
            "\"cooldown_ms\":1750,\"detected_count\":%u,"
            "\"cpu_cost\":17,\"memory_cost_mb\":6,"
            "\"vad_active\":%s,\"vad_floor_rms\":%u,"
            "\"vad_noise_energy\":%llu,\"aec_active\":%s,"
            "\"model_loaded\":%s,\"processed_frames\":%llu,"
            "\"capture_active\":%s,\"capture_age_ms\":%d,"
            "\"inference_active\":%s,\"inference_age_ms\":%d,"
            "\"clap_enabled\":%s,\"clap_count\":%u,"
            "\"smoke_alarm_enabled\":%s,\"smoke_alarm_count\":%u,"
            "\"nearest_answers\":%s,"
#ifdef LE_WAKE_DUAL_ENGINE
            "\"wake_engine\":\"%s\",\"engine_fallback\":%s,"
#endif
            "\"model\":\"%s\"}",
            ipc->wake_phrase,
            model_loaded ? "loaded" : "unavailable", ipc->sensitivity, ipc->detected_count,
            metrics->vad_active ? "true" : "false",
            metrics->vad_floor_rms,
            (unsigned long long)metrics->vad_noise_energy,
            metrics->playback_active ? "true" : "false",
            model_loaded ? "true" : "false", (unsigned long long)metrics->processed_frames,
            metrics->processed_frames && le_wake_recent(capture_age_ms, LE_WAKE_CAPTURE_STALE_MS) ? "true" : "false", capture_age_ms,
            model_loaded && le_wake_recent(inference_age_ms, LE_WAKE_INFERENCE_STALE_MS) ? "true" : "false", inference_age_ms,
            ipc->clap.enabled ? "true" : "false", ipc->clap_count,
            ipc->smoke_alarm.enabled ? "true" : "false",
            ipc->smoke_alarm_count,
            arbitration,
#ifdef LE_WAKE_DUAL_ENGINE
            ipc->engine, ipc->engine_fallback ? "true" : "false",
#endif
            ipc->wake_model);
        (void)respond(client_fd, id, 1, status);
    } else if (!strcmp(command, "subscribe")) {
        if (add_subscriber(ipc, client_fd) < 0) {
            (void)respond(client_fd, id, 0,
                          "subscriber limit reached");
            close(client_fd);
            return;
        }
        if (respond(client_fd, id, 1,
                    "{\"subscribed\":true}") < 0) {
            size_t i;
            for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
                if (ipc->subscribers[i] == client_fd)
                    ipc->subscribers[i] = -1;
            }
            close(client_fd);
        }
        return;
    } else if (!strcmp(command, "stream_audio")) {
        if (add_audio_subscriber(ipc, client_fd) < 0) {
            (void)respond(client_fd, id, 0,
                          "audio subscriber limit reached");
            close(client_fd);
            return;
        }
        if (respond(
                client_fd, id, 1,
                "{\"streaming\":true,\"format\":\"pcm_s16_le\","
                "\"sample_rate\":16000,\"channels\":1,"
                "\"frame_header_bytes\":24,"
                "\"sample_indexed\":true}") < 0) {
            size_t i;

            for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
                if (ipc->audio_subscribers[i] == client_fd)
                    ipc->audio_subscribers[i] = -1;
            }
            close(client_fd);
        }
        return;
    } else if (!strcmp(command, "set_sensitivity")) {
        int sensitivity;

        if (parse_sensitivity(args, &sensitivity) < 0
#ifdef LE_WAKE_ENGINE_ONNX
            ||
            le_wake_worker_set_threshold(
                wake_worker,
                sensitivity_threshold(sensitivity)) < 0
#endif
        )
            (void)respond(client_fd, id, 0,
                          "invalid sensitivity");
        else {
            ipc->sensitivity = sensitivity;
#ifdef LE_WAKE_DUAL_ENGINE
            ipc->engine_sensitivity[!strcmp(ipc->engine, "microwakeword")] = sensitivity;
#endif
            (void)respond(client_fd, id, 1, "{}");
        }
    } else if (!strcmp(command, "set_word")
#ifdef LE_WAKE_DUAL_ENGINE
               || !strcmp(command, "set_engine")
#endif
    ) {
        char word[16];
        size_t length = args ? strnlen(args, LE_ADAPTER_MSG_MAX) : 0;

        if (!args || length == LE_ADAPTER_MSG_MAX ||
            !json_valid_object(args, length) ||
            json_duplicate_key(args, length, "word") ||
#ifdef LE_WAKE_DUAL_ENGINE
            (!strcmp(command, "set_word") &&
#endif
            (json_get_string_top_level(args, "word", word, sizeof(word)) != 1 ||
            (strcmp(word, "Alexa") && strcmp(word, "alexa")))
#ifdef LE_WAKE_DUAL_ENGINE
            )
#endif
            )
            (void)respond(client_fd, id, 0,
                          "only the Alexa development model is installed");
#ifdef LE_WAKE_ENGINE_ONNX
#ifdef LE_WAKE_DUAL_ENGINE
        else {
            char engine[32];
            int explicit_engine = json_get_string_top_level(args, "wake_engine", engine, sizeof(engine));
            if (!explicit_engine) snprintf(engine, sizeof(engine), "%s", ipc->engine);
            const char *directory;
            if (explicit_engine < 0 || json_duplicate_key(args, length, "wake_engine") ||
                (!strcmp(command, "set_engine") && explicit_engine != 1) ||
                (strcmp(engine, "executorch") && strcmp(engine, "microwakeword"))) {
                (void)respond(client_fd, id, 0, "invalid wake engine");
            } else {
                directory = !strcmp(engine, "microwakeword")
                    ? ipc->config->mww_directory : ipc->config->model_directory;
                if (le_wake_worker_reload_selected(wake_worker, engine, directory) < 0) {
                    ipc->engine_fallback = 1;
                    fprintf(stderr, "waked: failed to load %s; retaining %s\n", engine, ipc->engine);
                    (void)respond(client_fd, id, 0, "wake engine load failed; previous engine retained");
                } else {
                    snprintf(ipc->engine, sizeof(ipc->engine), "%s", engine);
                    if (!strcmp(engine, "microwakeword")) {
                        snprintf(ipc->wake_phrase, sizeof(ipc->wake_phrase), "Alexa");
                        snprintf(ipc->wake_model, sizeof(ipc->wake_model), "alexa");
                    } else {
                        (void)le_wake_model_label(directory, ipc->wake_phrase, sizeof(ipc->wake_phrase),
                            ipc->wake_model, sizeof(ipc->wake_model));
                    }
                    ipc->sensitivity = ipc->engine_sensitivity[!strcmp(engine, "microwakeword")];
                    (void)le_wake_worker_set_threshold(wake_worker, sensitivity_threshold(ipc->sensitivity));
                    ipc->engine_fallback = 0;
                    fprintf(stderr, "waked: active engine %s\n", ipc->engine);
                    (void)respond(client_fd, id, 1, "{}");
                }
            }
        }
#else
        else if (le_wake_worker_reload(wake_worker) < 0)
            (void)respond(client_fd, id, 0, "wake model reload failed");
        else
            (void)respond(client_fd, id, 1, "{}");
#endif
#else
        else
            (void)respond(client_fd, id, 0, "wake model runtime unavailable");
#endif
    } else if (!strcmp(command, "set_clap")) {
        size_t length = args ? strnlen(args, LE_ADAPTER_MSG_MAX) : 0;
        int enabled = 0;

        if (!args || length == LE_ADAPTER_MSG_MAX ||
            !json_valid_object(args, length) ||
            json_duplicate_key(args, length, "enabled") ||
            json_get_top_level_bool(args, length, "enabled", &enabled) != 1)
            (void)respond(client_fd, id, 0,
                          "enabled must be a single top-level boolean");
        else {
            le_clap_detector_set_enabled(&ipc->clap, enabled);
            (void)respond(client_fd, id, 1,
                          enabled ? "{\"enabled\":true}"
                                  : "{\"enabled\":false}");
        }
    } else if (!strcmp(command, "set_smoke_alarm")) {
        size_t length = args ? strnlen(args, LE_ADAPTER_MSG_MAX) : 0;
        int enabled = 0;

        if (!args || length == LE_ADAPTER_MSG_MAX ||
            !json_valid_object(args, length) ||
            json_duplicate_key(args, length, "enabled") ||
            json_get_top_level_bool(args, length, "enabled", &enabled) != 1)
            (void)respond(client_fd, id, 0,
                          "enabled must be a single top-level boolean");
        else {
            le_smoke_alarm_detector_set_enabled(&ipc->smoke_alarm, enabled);
            (void)respond(client_fd, id, 1,
                          enabled ? "{\"enabled\":true}"
                                  : "{\"enabled\":false}");
        }
    } else if (!strcmp(command, "test")) {
        const struct le_wake_event event = {
            metrics->processed_frames *
                LE_VOICE_AEC_FRAME_SAMPLES,
            1.0f, 1.0f, 0, "synthetic-test"
        };

        /* Settled like a real wake, so the owner can try the
         * nearest-device setting from any device. */
        wake_detected_here(ipc, &event);
        (void)respond(client_fd, id, 1,
                      "{\"detected\":true}");
    } else if (!strcmp(command, "listen")) {
        /*
         * Push-to-talk (#372): the action button starts a turn as if the wake
         * word had been heard. Subscribers -- the on-device pipeline, the
         * Home Assistant satellite, a live session -- cannot tell it from a
         * detection, which is the point; the model name says where it came
         * from in the log and the voice history. The turn starts at the
         * current sample, so nothing before the press is sent as speech.
         */
        const struct le_wake_event event = {
            metrics->processed_frames *
                LE_VOICE_AEC_FRAME_SAMPLES,
            1.0f, 1.0f, metrics->playback_active, "button"
        };

        publish_wake_event(ipc, &event);
        (void)respond(client_fd, id, 1, "{\"listening\":true}");
    } else {
        (void)respond(client_fd, id, 0, "unknown command");
    }
    close(client_fd);
}

static int process_frame(struct le_voice_aec *aec,
                         struct le_voice_aec_guard *guard,
                         struct le_voice_reference *reference,
                         struct le_voice_vad *vad,
                         struct le_wake_worker *wake_worker,
                         struct waked_ipc *ipc,
                         const int16_t *microphone,
                         int16_t *preroll,
                         size_t *preroll_position,
                         int dump_fd,
                         uint64_t dump_limit,
                         struct waked_metrics *metrics)
{
    int16_t far_end[LE_VOICE_AEC_FRAME_SAMPLES];
    int16_t clean[LE_VOICE_AEC_FRAME_SAMPLES];
    struct le_voice_vad_result vad_result;
    float vad_score;
    uint64_t now_ns = monotonic_nanoseconds();
    int playback_active = le_voice_reference_active(
        reference, now_ns, REFERENCE_TIMEOUT_NS);
    size_t dump_count = LE_VOICE_AEC_FRAME_SAMPLES;

    metrics->playback_active = playback_active;
    (void)le_voice_aec_guard_update(guard, aec, reference,
                                    playback_active, now_ns);
    if (playback_active) {
        le_voice_reference_read(reference, far_end,
                                LE_VOICE_AEC_FRAME_SAMPLES);
        le_voice_aec_process(aec, microphone, far_end, clean);
        ++metrics->aec_frames;
    } else {
        memset(far_end, 0, sizeof(far_end));
        memcpy(clean, microphone, sizeof(clean));
    }
    vad_result = le_voice_vad_process(
        vad, clean, LE_VOICE_AEC_FRAME_SAMPLES);
    vad_score = vad_result.noise_energy
        ? (float)vad_result.frame_energy /
          (float)(vad_result.noise_energy * 6U)
        : 0.0f;
    if (vad_score > 1.0f)
        vad_score = 1.0f;
    metrics->vad_active = vad_result.active;
    metrics->vad_noise_energy = vad_result.noise_energy;
    if (vad_result.active)
        ++metrics->vad_active_frames;
    preroll_write(preroll, preroll_position, clean,
                  LE_VOICE_AEC_FRAME_SAMPLES);
    ++metrics->processed_frames;
    ipc->samples_written =
        metrics->processed_frames * LE_VOICE_AEC_FRAME_SAMPLES;
    metrics->last_capture_ns = now_ns;
    publish_audio_frame(
        ipc,
        (metrics->processed_frames - 1U) *
            LE_VOICE_AEC_FRAME_SAMPLES,
        clean, LE_VOICE_AEC_FRAME_SAMPLES);
    if (ipc->clap.enabled) {
        struct le_clap_event clap;

        if (le_clap_detector_process(&ipc->clap, clean, &clap))
            publish_clap_event(ipc, &clap);
    }
    if (ipc->smoke_alarm.enabled) {
        struct le_smoke_alarm_event alarm;

        if (le_smoke_alarm_detector_process(
                &ipc->smoke_alarm, clean, &alarm))
            publish_smoke_alarm_event(ipc, &alarm);
    }

#ifdef LE_WAKE_ENGINE_ONNX
    if (wake_worker && wake_worker->implementation) {
        const struct le_wake_observation observation = {
            metrics->processed_frames *
                LE_VOICE_AEC_FRAME_SAMPLES,
            vad_score,
            vad_result.active,
            playback_active
        };

        /*
         * The bounded worker keeps ONNX inference off the 10 ms AFE path.
         * Every frame, including silence, is submitted continuously.
         */
        if (le_wake_worker_submit(
                wake_worker, clean, LE_VOICE_AEC_FRAME_SAMPLES,
                &observation) < 0)
            return -1;
    }
#else
    (void)wake_worker;
#endif

    if (dump_fd < 0 || metrics->dump_samples >= dump_limit)
        return 0;
    if (dump_count > dump_limit - metrics->dump_samples)
        dump_count = (size_t)(dump_limit - metrics->dump_samples);
    if (write_all(dump_fd, clean, dump_count * sizeof(clean[0])) < 0)
        return -1;
    metrics->dump_samples += dump_count;
    return metrics->dump_samples >= dump_limit ? 1 : 0;
}

static const char *wake_second_name(const char *directory)
{
    const char *slash = strrchr(directory, '/');

    return slash ? slash + 1 : directory;
}

#ifdef LE_WAKE_DUAL_ENGINE
static int start_selected_worker(const struct waked_config *config,
    struct waked_ipc *ipc, struct le_wake_worker *worker,
    const char *second_path, const char *second_name,
    le_wake_event_callback callback, void *opaque)
{
    if (le_wake_worker_start_selected(worker, ipc->engine,
            !strcmp(ipc->engine, "microwakeword") ? config->mww_directory : config->model_directory,
            config->wake_threads, sensitivity_threshold(ipc->sensitivity),
            !strcmp(ipc->engine, "executorch") ? second_path : NULL,
            !strcmp(ipc->engine, "executorch") ? second_name : NULL,
            callback, opaque) < 0) {
        if (strcmp(ipc->engine, "microwakeword")) return -1;
        fprintf(stderr, "waked: microWakeWord unavailable; falling back to executorch\n");
        snprintf(ipc->engine, sizeof(ipc->engine), "executorch");
        ipc->engine_fallback = 1;
        ipc->sensitivity = ipc->engine_sensitivity[0];
        if (le_wake_worker_start_selected(worker, "executorch", config->model_directory,
                config->wake_threads, sensitivity_threshold(ipc->sensitivity), second_path, second_name,
                callback, opaque) < 0) return -1;
    }
    if (!strcmp(ipc->engine, "microwakeword")) {
        snprintf(ipc->wake_phrase, sizeof(ipc->wake_phrase), "Alexa");
        snprintf(ipc->wake_model, sizeof(ipc->wake_model), "alexa");
    }
    return 0;
}
#endif

static int run_waked(const struct waked_config *config)
{
    struct le_voice_reference reference;
    struct le_voice_aec aec;
    struct le_voice_aec_guard aec_guard;
    struct le_voice_vad vad;
    struct le_wake_worker wake_worker;
    struct le_wake_worker_metrics wake_metrics;
    struct waked_metrics metrics;
    struct waked_ipc ipc;
    unsigned char microphone_bytes[MIC_BUFFER_BYTES];
    size_t microphone_used = 0;
    int16_t *preroll = NULL;
    size_t preroll_position = 0;
    uint64_t dump_limit =
        (uint64_t)config->dump_seconds * LE_VOICE_AEC_RATE;
    int microphone_fd = -1;
    int dump_fd = -1;
    int result = -1;
    size_t i;

    memset(&reference, 0, sizeof(reference));
    reference.fd = -1;
    memset(&aec, 0, sizeof(aec));
    le_voice_aec_guard_init(&aec_guard, LE_VOICE_AEC_GUARD_STATUS_PATH);
    memset(&wake_worker, 0, sizeof(wake_worker));
    memset(&wake_metrics, 0, sizeof(wake_metrics));
    memset(&metrics, 0, sizeof(metrics));
    metrics.vad_floor_rms = config->vad_floor_rms;
    memset(&ipc, 0, sizeof(ipc));
    le_clap_detector_init(&ipc.clap);
    le_smoke_alarm_detector_init(&ipc.smoke_alarm);
    ipc.listen_fd = -1;
    ipc.event_pipe[0] = -1;
    ipc.event_pipe[1] = -1;
    if (le_wake_model_label(config->model_directory, ipc.wake_phrase,
                            sizeof(ipc.wake_phrase), ipc.wake_model,
                            sizeof(ipc.wake_model)) < 0) {
        snprintf(ipc.wake_phrase, sizeof(ipc.wake_phrase), "%s",
                 LE_WAKE_MODEL_STOCK_PHRASE);
        snprintf(ipc.wake_model, sizeof(ipc.wake_model), "%s",
                 LE_WAKE_MODEL_STOCK_NAME);
    }
    le_wake_arbiter_init(&ipc.arbiter, DEFAULT_WEB_CONFIG,
                         DEFAULT_PEER_KEY, 1);
    le_wake_led_init(&ipc.led, config->led_socket);
    ipc.sensitivity =
        threshold_sensitivity(config->wake_threshold);
#ifdef LE_WAKE_DUAL_ENGINE
    ipc.config = config;
    ipc.engine_sensitivity[0] = ipc.sensitivity;
    ipc.engine_sensitivity[1] = 50;
    if (configured_engine(config, ipc.engine, ipc.engine_sensitivity) < 0) {
        fprintf(stderr, "waked: invalid wake_engine setting; falling back to executorch\n");
        snprintf(ipc.engine, sizeof(ipc.engine), "executorch");
        ipc.engine_fallback = 1;
    }
    ipc.sensitivity = ipc.engine_sensitivity[!strcmp(ipc.engine, "microwakeword")];
#endif
    for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i)
        ipc.subscribers[i] = -1;
    for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i)
        ipc.audio_subscribers[i] = -1;
    preroll = (int16_t *)calloc(PREROLL_SAMPLES, sizeof(*preroll));
    if (!preroll)
        goto out;
    ipc.preroll = preroll;
    ipc.preroll_position = &preroll_position;
    le_wake_arbiter_reload(&ipc.arbiter, monotonic_milliseconds());
    ipc.listen_fd = le_adapter_listen(config->socket_path);
    if (ipc.listen_fd < 0) {
        perror("waked: control socket");
        goto out;
    }
    if (pipe(ipc.event_pipe) < 0 ||
        set_nonblocking(ipc.event_pipe[0]) < 0 ||
        set_nonblocking(ipc.event_pipe[1]) < 0) {
        perror("waked: event pipe");
        goto out;
    }
    if (le_voice_reference_open(&reference,
                                config->reference_socket) < 0) {
        perror("waked: reference socket");
        goto out;
    }
    if (le_voice_aec_init(&aec, LE_VOICE_AEC_FRAME_SAMPLES,
                          LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) < 0) {
        fprintf(stderr, "waked: unable to initialize AEC\n");
        goto out;
    }
    le_voice_vad_init(&vad);
    if (le_voice_vad_set_floor_rms(
            &vad, config->vad_floor_rms) < 0)
        goto out;
#ifdef LE_WAKE_ENGINE_ONNX
    {
        char second_classifier[WAKE_SECOND_PATH_BYTES];
        const char *second_name = NULL;
        const char *second_path = NULL;

        if (config->second_model_directory) {
            second_name = wake_second_name(config->second_model_directory);
            if (snprintf(second_classifier, sizeof(second_classifier),
                         "%s/%s", config->second_model_directory,
                         WAKE_CLASSIFIER_FILE) >=
                    (int)sizeof(second_classifier)) {
                fprintf(stderr, "waked: second wake model path too long\n");
                goto out;
            }
            second_path = second_classifier;
            fprintf(stderr, "waked: second wake word %s\n", second_name);
        }
#ifdef LE_WAKE_DUAL_ENGINE
        if (start_selected_worker(config, &ipc, &wake_worker, second_path, second_name,
                wake_event_received, &ipc) < 0) goto out;
#else
        if (le_wake_worker_start_words(
                &wake_worker, config->model_directory,
                config->wake_threads, config->wake_threshold,
                second_path, second_name,
                wake_event_received, &ipc) < 0)
            goto out;
#endif
    }
    if (le_wake_worker_set_near_miss(
            &wake_worker, WAKE_NEAR_MISS_FLOOR,
            wake_near_miss_received, NULL) < 0)
        goto out;
#endif
    microphone_fd = connect_mic_stream(config->mic_socket);
    if (microphone_fd < 0) {
        perror("waked: microphone stream");
        goto out;
    }
    if (config->dump_path) {
        dump_fd = open(config->dump_path,
                       O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (dump_fd < 0) {
            perror("waked: dump output");
            goto out;
        }
    }
    fprintf(stderr,
            "waked: running (16 kHz, frame=10 ms, AEC tail=200 ms, "
            "preroll=3 s, vad-floor=%u RMS, wake=%s)\n",
            config->vad_floor_rms,
#ifdef LE_WAKE_DUAL_ENGINE
            ipc.engine
#elif defined(LE_WAKE_ENGINE_ONNX)
            LE_WAKE_ENGINE_LABEL
#else
            "disabled"
#endif
    );

    while (running) {
        struct pollfd descriptors[5];
        int poll_result;
        int poll_timeout = le_wake_arbiter_timeout(
            &ipc.arbiter, monotonic_milliseconds());

        descriptors[0].fd = microphone_fd;
        descriptors[0].events = POLLIN;
        descriptors[0].revents = 0;
        descriptors[1].fd = le_voice_reference_fd(&reference);
        descriptors[1].events = POLLIN;
        descriptors[1].revents = 0;
        descriptors[2].fd = ipc.listen_fd;
        descriptors[2].events = POLLIN;
        descriptors[2].revents = 0;
        descriptors[3].fd = ipc.event_pipe[0];
        descriptors[3].events = POLLIN;
        descriptors[3].revents = 0;
        descriptors[4].fd = le_wake_arbiter_fd(&ipc.arbiter);
        descriptors[4].events = POLLIN;
        descriptors[4].revents = 0;
        if (poll_timeout < 0 || poll_timeout > 1000)
            poll_timeout = 1000;
        poll_result = poll(descriptors, 5, poll_timeout);
        if (poll_result < 0 && errno == EINTR)
            continue;
        if (poll_result < 0)
            break;
        if (le_wake_led_expire(
                &ipc.led, monotonic_nanoseconds()) != LE_ADAPTER_OK)
            fprintf(stderr,
                    "waked: warning: unable to stop wake LED indicator\n");
        if (descriptors[1].revents & POLLIN)
            (void)le_voice_reference_drain(&reference);
        le_voice_aec_guard_status(
            &aec_guard, &reference,
            le_voice_reference_active(&reference, monotonic_nanoseconds(),
                                      REFERENCE_TIMEOUT_NS),
            metrics.aec_frames, monotonic_nanoseconds(), 0);
        if (descriptors[3].revents & POLLIN) {
            struct le_wake_event event;
            ssize_t count;

            while ((count = read(
                        ipc.event_pipe[0], &event,
                        sizeof(event))) == (ssize_t)sizeof(event))
                wake_detected_here(&ipc, &event);
        }
        arbiter_tick(&ipc);
        reap_subscribers(&ipc);
        if (descriptors[2].revents & POLLIN) {
            int client_fd = le_adapter_accept(ipc.listen_fd);

            if (client_fd >= 0)
                handle_control_client(
                    &ipc, &wake_worker, &metrics, client_fd);
        }
        if (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL))
            break;
        if (descriptors[0].revents & POLLIN) {
            ssize_t count = read(
                microphone_fd, microphone_bytes + microphone_used,
                sizeof(microphone_bytes) - microphone_used);

            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            if (count <= 0)
                break;
            microphone_used += (size_t)count;
            while (microphone_used >=
                   LE_VOICE_AEC_FRAME_SAMPLES * sizeof(int16_t)) {
                int16_t microphone[LE_VOICE_AEC_FRAME_SAMPLES];
                const size_t frame_bytes =
                    LE_VOICE_AEC_FRAME_SAMPLES * sizeof(int16_t);
                int frame_result;

                memcpy(microphone, microphone_bytes, frame_bytes);
                memmove(microphone_bytes,
                        microphone_bytes + frame_bytes,
                        microphone_used - frame_bytes);
                microphone_used -= frame_bytes;
                frame_result = process_frame(
                    &aec, &aec_guard, &reference, &vad, &wake_worker, &ipc, microphone,
                    preroll, &preroll_position, dump_fd, dump_limit,
                    &metrics);
                if (frame_result < 0)
                    goto out;
                if (frame_result > 0) {
                    result = 0;
                    goto out;
                }
            }
        }
    }
    result = running ? -1 : 0;

out:
    le_wake_arbiter_close(&ipc.arbiter);
    le_wake_led_shutdown(&ipc.led);
#ifdef LE_WAKE_ENGINE_ONNX
    le_wake_worker_stop(&wake_worker, &wake_metrics);
    metrics.wake_scores = wake_metrics.scores;
    metrics.wake_events = wake_metrics.events;
    metrics.max_wake_score = wake_metrics.max_score;
    metrics.max_inference_us = wake_metrics.max_inference_us;
#endif
    le_voice_aec_guard_status(&aec_guard, &reference, 0,
                              metrics.aec_frames, monotonic_nanoseconds(),
                              1);
    fprintf(stderr,
            "waked: frames=%llu aec_frames=%llu vad_active_frames=%llu "
            "wake_scores=%llu wake_events=%llu max_wake_score=%.6f "
            "max_inference_us=%u wake_dropped_blocks=%llu "
            "wake_failed=%s "
            "ref_packets=%u ref_underflows=%u ref_overruns=%u "
            "ref_discontinuities=%u aec_resets=%u\n",
            (unsigned long long)metrics.processed_frames,
            (unsigned long long)metrics.aec_frames,
            (unsigned long long)metrics.vad_active_frames,
            (unsigned long long)metrics.wake_scores,
            (unsigned long long)metrics.wake_events,
            metrics.max_wake_score, metrics.max_inference_us,
            (unsigned long long)wake_metrics.dropped_blocks,
            wake_metrics.failed ? "true" : "false",
            reference.packets, reference.underflows, reference.overruns,
            reference.discontinuities, aec_guard.aec_resets);
    if (dump_fd >= 0)
        close(dump_fd);
    if (microphone_fd >= 0)
        close(microphone_fd);
    for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
        if (ipc.subscribers[i] >= 0)
            close(ipc.subscribers[i]);
    }
    for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
        if (ipc.audio_subscribers[i] >= 0)
            close(ipc.audio_subscribers[i]);
    }
    if (ipc.event_pipe[0] >= 0)
        close(ipc.event_pipe[0]);
    if (ipc.event_pipe[1] >= 0)
        close(ipc.event_pipe[1]);
    if (ipc.listen_fd >= 0)
        close(ipc.listen_fd);
    unlink(config->socket_path);
    le_voice_aec_destroy(&aec);
    le_voice_reference_close(&reference);
    free(preroll);
    return result;
}

int main(int argc, char **argv)
{
    struct waked_config config = {
        DEFAULT_WAKE_SOCKET,
        DEFAULT_LED_SOCKET,
        DEFAULT_MIC_SOCKET,
        DEFAULT_REFERENCE_SOCKET,
        DEFAULT_MODEL_DIRECTORY,
        NULL,
        0,
        2,
        LE_VOICE_VAD_DEFAULT_FLOOR_RMS,
        WAKE_ACCEPT_THRESHOLD,
        NULL
#ifdef LE_WAKE_DUAL_ENGINE
        , "executorch", DEFAULT_MWW_DIRECTORY, DEFAULT_WEB_CONFIG
#endif
    };
    int i;

    for (i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--foreground")) {
            continue;
        } else if (!strcmp(argv[i], "--socket") &&
                   i + 1 < argc) {
            config.socket_path = argv[++i];
        } else if (!strcmp(argv[i], "--led-socket") &&
                   i + 1 < argc) {
            config.led_socket = argv[++i];
        } else if (!strcmp(argv[i], "--mic-socket") && i + 1 < argc) {
            config.mic_socket = argv[++i];
        } else if (!strcmp(argv[i], "--reference-socket") &&
                   i + 1 < argc) {
            config.reference_socket = argv[++i];
#ifdef LE_WAKE_DUAL_ENGINE
        } else if (!strcmp(argv[i], "--engine") && i + 1 < argc) {
            config.engine = argv[++i];
            if (strcmp(config.engine, "executorch") && strcmp(config.engine, "microwakeword")) return 2;
        } else if (!strcmp(argv[i], "--mww-model-dir") && i + 1 < argc) {
            config.mww_directory = argv[++i];
        } else if (!strcmp(argv[i], "--config") && i + 1 < argc) {
            config.config_path = argv[++i];
#endif
        } else if (!strcmp(argv[i], "--model-dir") &&
                   i + 1 < argc) {
            config.model_directory = argv[++i];
        } else if (!strcmp(argv[i], "--wake-threads") &&
                   i + 1 < argc) {
            long threads = strtol(argv[++i], NULL, 10);

            if (threads < 1 || threads > 4) {
                fprintf(stderr, "waked: invalid wake thread count\n");
                return 2;
            }
            config.wake_threads = (unsigned int)threads;
        } else if (!strcmp(argv[i], "--wake-threshold") &&
                   i + 1 < argc) {
            char *end = NULL;
            float threshold = strtof(argv[++i], &end);

            if (!end || *end != '\0' || !isfinite(threshold) ||
                threshold <= 0.0f || threshold >= 1.0f) {
                fprintf(stderr, "waked: invalid wake threshold\n");
                return 2;
            }
            config.wake_threshold = threshold;
        } else if (!strcmp(argv[i], "--second-model-dir") &&
                   i + 1 < argc) {
            const char *name = wake_second_name(argv[++i]);

            if (!le_wake_model_name_valid(name)) {
                fprintf(stderr, "waked: invalid second wake model name\n");
                return 2;
            }
            config.second_model_directory = argv[i];
        } else if (!strcmp(argv[i], "--vad-floor-rms") &&
                   i + 1 < argc) {
            char *end = NULL;
            long floor_rms = strtol(argv[++i], &end, 10);

            if (!end || *end != '\0' || floor_rms < 1) {
                fprintf(stderr, "waked: invalid VAD floor RMS\n");
                return 2;
            }
            /*
             * Clamp rather than refuse. This value arrives from a persisted
             * user setting by way of the init script, and the ceiling here
             * used to be 1024 while the API accepted up to
             * LE_VOICE_VAD_MAX_FLOOR_RMS -- so a floor set anywhere above
             * 1024 in the UI made this daemon exit at boot and the device
             * came back with no wake word at all. Losing wake entirely is
             * never the right answer to a number being too big.
             */
            if (floor_rms > (long)LE_VOICE_VAD_MAX_FLOOR_RMS) {
                fprintf(stderr, "waked: VAD floor %ld above maximum %u; "
                        "clamping\n", floor_rms,
                        (unsigned int)LE_VOICE_VAD_MAX_FLOOR_RMS);
                floor_rms = (long)LE_VOICE_VAD_MAX_FLOOR_RMS;
            }
            config.vad_floor_rms = (unsigned int)floor_rms;
        } else if (!strcmp(argv[i], "--dump-pcm") && i + 1 < argc) {
            config.dump_path = argv[++i];
        } else if (!strcmp(argv[i], "--dump-seconds") && i + 1 < argc) {
            long seconds = strtol(argv[++i], NULL, 10);

            if (seconds < 1 || seconds > 30) {
                fprintf(stderr, "waked: invalid dump duration\n");
                return 2;
            }
            config.dump_seconds = (unsigned int)seconds;
        } else {
            fprintf(stderr,
                    "Usage: %s [--foreground] [--socket PATH] "
                    "[--mic-socket PATH] "
                    "[--reference-socket PATH] "
                    "[--model-dir PATH] [--wake-threads 1..4] "
#ifdef LE_WAKE_DUAL_ENGINE
                    "[--engine executorch|microwakeword] [--mww-model-dir PATH] [--config PATH] "
#endif
                    "[--vad-floor-rms 1..16384] "
                    "[--wake-threshold 0..1] "
                    "[--second-model-dir PATH] "
                    "[--dump-pcm PATH --dump-seconds N]\n", argv[0]);
            return 2;
        }
    }
    if ((config.dump_path == NULL) != (config.dump_seconds == 0)) {
        fprintf(stderr,
                "waked: --dump-pcm and --dump-seconds are required together\n");
        return 2;
    }
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);
    return run_waked(&config);
}
