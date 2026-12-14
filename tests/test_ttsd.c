#include "adapter/adapter.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        result = 1; \
        goto cleanup; \
    } \
} while (0)

int main(void)
{
    char directory[128];
    char socket_path[160];
    char fifo_path[160];
    char first_pcm_path[160];
    struct le_adapter *adapter = NULL;
    struct timespec pause_time = {0, 20000000};
    char response[LE_ADAPTER_MSG_MAX];
    pid_t child = -1;
    int fifo_fd = -1;
    int result = 0;
    int i;

    snprintf(directory, sizeof(directory), "/tmp/libreecho-ttsd-test-%ld",
             (long)getpid());
    snprintf(socket_path, sizeof(socket_path), "%s/tts.sock", directory);
    snprintf(fifo_path, sizeof(fifo_path), "%s/announcement.pcm", directory);
    snprintf(first_pcm_path, sizeof(first_pcm_path),
             "%s/first-pcm", directory);
    CHECK(mkdir(directory, 0700) == 0);
    CHECK(mkfifo(fifo_path, 0600) == 0);
    fifo_fd = open(fifo_path, O_RDWR | O_NONBLOCK);
    CHECK(fifo_fd >= 0);

    /* Start ttsd in foreground mode with a custom socket path.
     * The announcement bus FIFO may not exist; the speech child will
     * fail to write but the protocol responses are still valid. */
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        (void)setenv("LE_TTS_STREAMING", "1", 1);
        (void)setenv("LE_TTS_ANNOUNCEMENT_BUS", fifo_path, 1);
        (void)setenv("LE_TTS_FIRST_PCM_FILE", first_pcm_path, 1);
        execl("./build/libreecho-ttsd", "libreecho-ttsd",
              "--socket", socket_path, "--foreground", (char *)NULL);
        _exit(127);
    }

    /* Wait for the socket to appear. */
    for (i = 0; i < 50; ++i) {
        if (access(socket_path, F_OK) == 0)
            break;
        nanosleep(&pause_time, NULL);
    }
    CHECK(access(socket_path, F_OK) == 0);

    /* Connect as a client. */
    adapter = le_adapter_connect(socket_path, 2000);
    CHECK(adapter != NULL);

    /* 1. status should report idle (not speaking). */
    CHECK(le_adapter_call(adapter, "status", NULL,
                          response, sizeof(response)) == 0);
    CHECK(strstr(response, "\"speaking\":false") != NULL);
    CHECK(strstr(response, "\"engine\":\"mock\"") != NULL);

    /* 2. speak with valid text should succeed (return 0, data has
     *    speaking:true). */
    CHECK(le_adapter_call(adapter, "speak",
                          "{\"text\":\"Now playing test song by test artist\","
                          "\"request_id\":\"turn-123\"}",
                          response, sizeof(response)) == 0);
    CHECK(strstr(response, "\"speaking\":true") != NULL);
    {
        unsigned char audio[4096];
        ssize_t audio_bytes = -1;

        for (i = 0; i < 100; ++i) {
            audio_bytes = read(fifo_fd, audio, sizeof(audio));
            if (audio_bytes > 0)
                break;
            CHECK(audio_bytes < 0 &&
                  (errno == EAGAIN || errno == EWOULDBLOCK));
            nanosleep(&pause_time, NULL);
        }
        CHECK(audio_bytes > 0);
    }
    {
        FILE *marker = fopen(first_pcm_path, "r");
        char request_id[64];
        unsigned long long timestamp;

        CHECK(marker != NULL);
        CHECK(fscanf(marker, "%63s %llu",
                     request_id, &timestamp) == 2);
        fclose(marker);
        CHECK(!strcmp(request_id, "turn-123"));
        CHECK(timestamp > 0);
    }

    /* 3. stop_speech should succeed. */
    CHECK(le_adapter_call(adapter, "stop_speech", NULL,
                          response, sizeof(response)) == 0);
    CHECK(strstr(response, "\"speaking\":false") != NULL);

    /* 4. speak with empty text should be rejected (non-zero return). */
    CHECK(le_adapter_call(adapter, "speak", "{\"text\":\"\"}",
                          response, sizeof(response)) != 0);

    /* 5. speak with missing text field should be rejected. */
    CHECK(le_adapter_call(adapter, "speak", "{}",
                          response, sizeof(response)) != 0);

    /* 6. unknown command should be rejected. */
    CHECK(le_adapter_call(adapter, "bogus", NULL,
                          response, sizeof(response)) != 0);

    printf("ttsd: speak, stop, status and validation: ok\n");

    /* --- Issue #630: long announcements stop after the first phrase.
     *
     * On-device voices can spend longer than the writer's 5 s inter-phrase
     * gap budget synthesizing the next phrase; the old writer treated that
     * as a stalled stream and failed the announcement after phrase 1.  The
     * mock engine simulates slow synthesis on the host via
     * LE_TTS_MOCK_SYNTHESIS_MS_PER_CHAR (8 ms/char: a 900-char phrase
     * takes ~7 s of synthesis).
     *
     * Observable contract, no debug files: each utterance runs to
     * completion on its own (status returns to speaking:false) and the
     * announcement bus carries the audible PCM of every phrase, counted
     * here as non-zero S16_LE samples read from the FIFO.  A
     * mid-announcement failure leaves only phrase 1's samples; the
     * inserted phrase-boundary silence is all zeros and never counts.
     * The no-punctuation control stays a single phrase and must also
     * drain, and a synthesis delay beyond the per-phrase budget must
     * still be treated as a stalled stream. */
    {
        struct scenario {
            const char *name;
            const char *request_id;
            const char *text;
            size_t target_len;     /* pad by repetition to this length */
            const char *ms_per_char;
            const char *max_gap_ms; /* NULL: daemon default budget */
            size_t phrase1_samples; /* audible samples if only phrase 1 plays */
            size_t all_samples;     /* audible samples when every phrase plays */
            int expect_all;         /* 1: whole utterance must play;
                                     * 0: stalled stream must fail */
        } scenarios[3] = {
            /* Control: no "now playing" prefix and no , ; : anywhere, so
             * split_stream_phrases keeps one 900-char phrase.  Mock audio
             * clamps at 2.0 s = 96000 frames = 192000 samples. */
            { "single-phrase", "u630-one",
              "Reminder one single phrase with slow synthesis ", 900, "8",
              NULL, 192000, 192000, 1 },
            /* Splits at the "now playing " prefix: phrase 1 = "Now
             * playing" (11 chars, 0.66 s = 31680 frames = 63360 samples)
             * + phrase 2 (888 chars, clamped 2.0 s = 96000 frames =
             * 192000 samples).  900 chars at 8 ms/char takes ~7 s of
             * synthesis for phrase 2, past the old 5 s gap budget. */
            { "two-phrase", "u630-two",
              "Now playing second utterance with slow synthesis, "
              "and this second phrase is nine hundred characters long. ",
              900, "8", NULL, 63360, 255360, 1 },
            /* Hang-detection guard: phrase 2 ("symphony number nine",
             * 20 chars) at 1000 ms/char takes 20 s.  With the budget
             * pinned to 5 s (old default: 5 s idle + phrase-1 audio
             * 0.66 s of tolerance) and each phrase clamped to 250 ms of
             * audio, the writer must still fail the stalled stream,
             * leaving only phrase 1 audible. */
            { "stalled-synthesis", "u630-stall",
              "Now playing symphony number nine", 0, "1000", "5000",
              63360, 178560, 0 }
        };
        char text[1024];
        char args[1104];
        char slow_socket[160];
        char slow_fifo[160];
        struct le_adapter *slow = NULL;
        unsigned char audio[8192];
        size_t phrase;

        for (phrase = 0; phrase < 3; ++phrase) {
            size_t used = 0;
            size_t audible_samples = 0;
            size_t floor_samples;
            size_t ceiling_samples;
            int speaking = 1;
            int slow_fd = -1;
            pid_t slow_child = -1;

            if (scenarios[phrase].target_len > 0) {
                while (used < scenarios[phrase].target_len) {
                    size_t n = strlen(scenarios[phrase].text);

                    memcpy(text + used, scenarios[phrase].text, n + 1);
                    used += n;
                }
                text[scenarios[phrase].target_len] = '\0';
            } else {
                memcpy(text, scenarios[phrase].text,
                       strlen(scenarios[phrase].text) + 1);
            }
            CHECK(snprintf(slow_socket, sizeof(slow_socket),
                           "%s/slow-%s.sock", directory,
                           scenarios[phrase].name) < (int)sizeof(slow_socket));
            CHECK(snprintf(slow_fifo, sizeof(slow_fifo),
                           "%s/slow-%s.pcm", directory,
                           scenarios[phrase].name) < (int)sizeof(slow_fifo));
            CHECK(mkfifo(slow_fifo, 0600) == 0);
            slow_fd = open(slow_fifo, O_RDWR | O_NONBLOCK);
            CHECK(slow_fd >= 0);
            slow_child = fork();
            CHECK(slow_child >= 0);
            if (slow_child == 0) {
                (void)setenv("LE_TTS_STREAMING", "1", 1);
                (void)setenv("LE_TTS_ANNOUNCEMENT_BUS", slow_fifo, 1);
                (void)setenv("LE_TTS_MOCK_SYNTHESIS_MS_PER_CHAR",
                             scenarios[phrase].ms_per_char, 1);
                if (scenarios[phrase].max_gap_ms)
                    (void)setenv("LE_TTS_STREAM_MAX_GAP_MS",
                                 scenarios[phrase].max_gap_ms, 1);
                else
                    (void)unsetenv("LE_TTS_STREAM_MAX_GAP_MS");
                (void)unsetenv("LE_TTS_FIRST_PCM_FILE");
                /* Fork mode keeps "status" answering while the speech
                 * child runs; in-process mode would report idle. */
                (void)unsetenv("LE_TTS_IN_PROCESS");
                execl("./build/libreecho-ttsd", "libreecho-ttsd",
                      "--socket", slow_socket, "--foreground", (char *)NULL);
                _exit(127);
            }
            for (i = 0; i < 50; ++i) {
                if (access(slow_socket, F_OK) == 0)
                    break;
                nanosleep(&pause_time, NULL);
            }
            CHECK(access(slow_socket, F_OK) == 0);
            CHECK(snprintf(args, sizeof(args),
                           "{\"text\":\"%s\",\"request_id\":\"%s\"}",
                           text, scenarios[phrase].request_id) <
                  (int)sizeof(args));
            slow = le_adapter_connect(slow_socket, 2000);
            CHECK(slow != NULL);
            CHECK(le_adapter_call(slow, "speak", args,
                                  response, sizeof(response)) == 0);
            CHECK(strstr(response, "\"speaking\":true") != NULL);

            /* Let the utterance finish on its own, draining the bus as it
             * plays.  The 60 s ceiling only bounds a hung daemon. */
            for (i = 0; i < 3000 && speaking; ++i) {
                ssize_t n;

                for (;;) {
                    n = read(slow_fd, audio, sizeof(audio));
                    if (n <= 0)
                        break;
                    {
                        size_t k;

                        for (k = 0; k + 1 < (size_t)n; k += 2) {
                            int16_t sample =
                                (int16_t)((uint16_t)audio[k] |
                                          ((uint16_t)audio[k + 1] << 8));

                            if (sample != 0)
                                ++audible_samples;
                        }
                    }
                }
                CHECK(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
                CHECK(le_adapter_call(slow, "status", NULL,
                                      response, sizeof(response)) == 0);
                speaking = strstr(response, "\"speaking\":true") != NULL;
                if (speaking)
                    nanosleep(&pause_time, NULL);
            }
            CHECK(!speaking);
            /* The speech child is gone; everything it wrote is buffered. */
            for (;;) {
                ssize_t n = read(slow_fd, audio, sizeof(audio));

                if (n <= 0) {
                    CHECK(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
                    break;
                }
                {
                    size_t k;

                    for (k = 0; k + 1 < (size_t)n; k += 2) {
                        int16_t sample =
                            (int16_t)((uint16_t)audio[k] |
                                      ((uint16_t)audio[k + 1] << 8));

                        if (sample != 0)
                            ++audible_samples;
                    }
                }
            }
            floor_samples = scenarios[phrase].phrase1_samples;
            floor_samples -= floor_samples / 20;   /* 95 % */
            ceiling_samples = scenarios[phrase].all_samples;
            ceiling_samples -= ceiling_samples / 20;
            if (scenarios[phrase].expect_all) {
                /* Every phrase must have played, not just the first. */
                CHECK(audible_samples >= ceiling_samples);
            } else {
                /* The stream must fail: phrase 1 played, phrase 2 never. */
                CHECK(audible_samples >= floor_samples);
                CHECK(audible_samples < ceiling_samples);
            }
            CHECK(le_adapter_call(slow, "stop_speech", NULL,
                                  response, sizeof(response)) == 0);
            le_adapter_close(slow);
            slow = NULL;
            close(slow_fd);
            slow_fd = -1;
            kill(slow_child, SIGTERM);
            waitpid(slow_child, NULL, 0);
            slow_child = -1;
            unlink(slow_socket);
            unlink(slow_fifo);
            printf("ttsd: #630 %s case: %zu audible samples: ok\n",
                   scenarios[phrase].name, audible_samples);
        }
    }

cleanup:
    if (adapter)
        le_adapter_close(adapter);
    if (fifo_fd >= 0)
        close(fifo_fd);
    if (child > 0) {
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
    }
    unlink(socket_path);
    unlink(fifo_path);
    unlink(first_pcm_path);
    rmdir(directory);
    return result;
}
