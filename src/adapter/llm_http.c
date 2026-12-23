#define _POSIX_C_SOURCE 200809L

#include "llm_http.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define STATUS_PREFIX "__LE_HTTP_STATUS__:"
#define HTTP_LINE_MAX 32768

struct request_limit {
    le_llm_http_cancel_fn cancelled;
    void *context;
    int64_t deadline;
};

static int64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int stopped(const struct request_limit *limit)
{
    int64_t now = now_ms();
    return now < 0 || now >= limit->deadline || limit->cancelled(limit->context);
}

/* A blocked stdin or a subprocess which closes stdout early must not
 * serialize the next turn behind an abandoned request. */
static int wait_pipe(int fd, short events, const struct request_limit *limit)
{
    struct pollfd wait = {fd, events, 0};

    if (!limit->cancelled)
        return 0;
    while (!stopped(limit)) {
        int ready = poll(&wait, 1, 35);
        if (ready > 0)
            return 0;
        if (ready < 0 && errno != EINTR)
            break;
    }
    return -1;
}

static int write_all(int fd, const void *buffer, size_t size,
                     const struct request_limit *limit)
{
    const unsigned char *position = buffer;

    if (limit->cancelled && fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
        return -1;
    while (size) {
        ssize_t count;
        if (wait_pipe(fd, POLLOUT, limit) < 0)
            return -1;
        count = write(fd, position, size);
        if (count < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (count <= 0)
            return -1;
        position += count;
        size -= (size_t)count;
    }
    return 0;
}

static int safe_config_value(const char *value)
{
    const unsigned char *position =
        (const unsigned char *)(value ? value : "");

    for (; *position; ++position)
        if (*position < 0x20U || *position == 0x7fU ||
            *position == '"' || *position == '\\')
            return 0;
    return 1;
}

static int append_config(char *config, size_t size, size_t *used,
                         const char *format, const char *value)
{
    int count;

    if (!safe_config_value(value) || *used >= size)
        return -1;
    count = snprintf(config + *used, size - *used, format, value);
    if (count < 0 || (size_t)count >= size - *used)
        return -1;
    *used += (size_t)count;
    return 0;
}

static int build_config(const struct le_llm_http_request *request,
                        char *config, size_t size)
{
    const char *ca_bundle = getenv("LE_AGENT_CA_BUNDLE");
    size_t used = 0;

    /*
     * GET is allowed alongside POST so the assistant can read a small
     * amount of context from a plain HTTP API -- current weather for the
     * configured location -- without a second HTTP implementation.  A GET
     * carries no body, so it needs no Content-Type.
     */
    int is_get = request && !strcmp(request->method, "GET");

    if (!request || (strcmp(request->method, "POST") && !is_get) ||
        !request->url[0] || (!is_get && !request->content_type[0]) ||
        append_config(config, size, &used, "url = \"%s\"\n",
                      request->url) < 0 ||
        append_config(config, size, &used, "request = \"%s\"\n",
                      request->method) < 0)
        return -1;
    if (!is_get &&
        append_config(config, size, &used,
                      "header = \"Content-Type: %s\"\n",
                      request->content_type) < 0)
        return -1;
    if (request->accept_sse &&
        append_config(config, size, &used,
                      "header = \"Accept: %s\"\n",
                      "text/event-stream") < 0)
        return -1;
    if (request->authorization[0] &&
        append_config(config, size, &used,
                      "header = \"Authorization: %s\"\n",
                      request->authorization) < 0)
        return -1;
    if (request->account_id[0] &&
        append_config(config, size, &used,
                      "header = \"ChatGPT-Account-Id: %s\"\n",
                      request->account_id) < 0)
        return -1;
    if (append_config(config, size, &used,
                      "header = \"originator: %s\"\n", "libreecho") < 0 ||
        append_config(config, size, &used,
                      "user-agent = \"%s\"\n", "libreecho-agent/0.1") < 0)
        return -1;
    if (ca_bundle && ca_bundle[0]) {
        const char *format = "cacert = \"%s\"\n";
        /* Only the indexed worker launcher supplies a directory. Keep
         * the default file semantics and disallow extra CA search paths. */
        if (!strncmp(ca_bundle, "capath:", 7)) {
            ca_bundle += 7;
            if (*ca_bundle != '/' || strchr(ca_bundle, ':'))
                return -1;
            format = "capath = \"%s\"\n";
        }
        if (append_config(config, size, &used, format, ca_bundle) < 0)
            return -1;
    }
    if (request->timeout_ms) {
        char seconds[24];
        if (request->timeout_ms > 45000U)
            return -1;
        snprintf(seconds, sizeof(seconds), "%u.%03u",
                 request->timeout_ms / 1000U, request->timeout_ms % 1000U);
        if (append_config(config, size, &used, "max-time = %s\n", seconds) < 0)
            return -1;
    }
    if (used >= size ||
        snprintf(config + used, size - used,
                 "silent\nshow-error\nno-buffer\n"
                 "connect-timeout = 10\n%s"
                 "proto = \"=%s\"\nproto-redir = \"=%s\"\n"
                 "%s"
                 "write-out = \"\\n%s%%{http_code}\\n\"\n",
                 request->timeout_ms ? "" : "max-time = 45\n",
                 request->allow_insecure_http ? "http,https" : "https",
                 request->allow_insecure_http ? "http,https" : "https",
                 request->allow_insecure_http ? "" : "tlsv1.2\n",
                 STATUS_PREFIX) >= (int)(size - used))
        return -1;
    return 0;
}

static int append_body(struct le_llm_http_response *response,
                       const char *line)
{
    size_t used = strlen(response->body);
    size_t length = strlen(line);

    if (used + length + 2 > sizeof(response->body))
        return -1;
    memcpy(response->body + used, line, length);
    used += length;
    response->body[used++] = '\n';
    response->body[used] = '\0';
    return 0;
}

static int process_line(const struct le_llm_http_request *request,
                        char *line, le_llm_http_event_fn event_fn,
                        void *event_context,
                        struct le_llm_http_response *response)
{
    size_t length = strlen(line);

    while (length &&
           (line[length - 1] == '\n' || line[length - 1] == '\r'))
        line[--length] = '\0';
    if (!strncmp(line, STATUS_PREFIX, strlen(STATUS_PREFIX))) {
        char *end;
        long status = strtol(line + strlen(STATUS_PREFIX), &end, 10);

        if (*end || status < 0 || status > 999)
            return -1;
        response->status = (int)status;
        return 0;
    }
    if (request->accept_sse && !strncmp(line, "data:", 5)) {
        const char *data = line + 5;

        if (*data == ' ')
            ++data;
        if (event_fn && event_fn(event_context, data) != 0)
            return -1;
        return 0;
    }
    if (request->accept_sse) {
        if (!line[0] || !strncmp(line, "event:", 6) ||
            !strncmp(line, "id:", 3) || !strncmp(line, "retry:", 6) ||
            line[0] == ':')
            return 0;
        return append_body(response, line);
    }
    if (!request->accept_sse && line[0])
        return append_body(response, line);
    return 0;
}

static int read_output(int fd,
                       const struct le_llm_http_request *request,
                       le_llm_http_event_fn event_fn,
                       void *event_context,
                       const struct request_limit *limit,
                       struct le_llm_http_response *response)
{
    char input[4096];
    char line[HTTP_LINE_MAX];
    size_t used = 0;

    for (;;) {
        ssize_t count;
        size_t offset = 0;

        if (wait_pipe(fd, POLLIN, limit) < 0)
            return -1;
        count = read(fd, input, sizeof(input));

        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            return -1;
        if (count == 0)
            break;
        while (offset < (size_t)count) {
            char c = input[offset++];

            /* Text replies are length-delimited on the pipe. Do not let
             * strlen accept a valid prefix of a corrupted JSON/SSE line. */
            if (!c || used + 1 >= sizeof(line))
                return -1;
            line[used++] = c;
            if (c == '\n') {
                line[used] = '\0';
                if (process_line(request, line, event_fn, event_context,
                                 response) < 0)
                    return -1;
                used = 0;
            }
        }
    }
    if (used) {
        line[used] = '\0';
        if (process_line(request, line, event_fn, event_context,
                         response) < 0)
            return -1;
    }
    return 0;
}

static int execute(const char *curl_path,
                   const struct le_llm_http_request *request,
                   le_llm_http_event_fn event_fn, void *event_context,
                   le_llm_http_cancel_fn cancelled,
                   struct le_llm_http_response *response)
{
    char config[LE_LLM_TOKEN_MAX + 2048];
    int config_pipe[2] = {-1, -1};
    int body_pipe[2] = {-1, -1};
    int output_pipe[2] = {-1, -1};
    pid_t child = -1;
    int child_status = 0;
    int result = -1;
    struct request_limit limit = {cancelled, event_context, 0};

    if (cancelled && request)
        limit.deadline = now_ms() + (request->timeout_ms ? request->timeout_ms : 45000U);
    if (!curl_path || !curl_path[0] || !request || !response ||
        (cancelled && cancelled(event_context)) ||
        build_config(request, config, sizeof(config)) < 0 ||
        pipe(config_pipe) < 0 || pipe(body_pipe) < 0 ||
        pipe(output_pipe) < 0)
        goto cleanup;
    memset(response, 0, sizeof(*response));
    child = fork();
    if (child < 0)
        goto cleanup;
    if (child == 0) {
        char config_path[64];
        int null_fd;

        signal(SIGPIPE, SIG_DFL);
        close(config_pipe[1]);
        close(body_pipe[1]);
        close(output_pipe[0]);
        if (dup2(body_pipe[0], STDIN_FILENO) < 0 ||
            dup2(output_pipe[1], STDOUT_FILENO) < 0)
            _exit(126);
        null_fd = open("/dev/null", O_WRONLY);
        if (null_fd >= 0) {
            (void)dup2(null_fd, STDERR_FILENO);
            if (null_fd > STDERR_FILENO)
                close(null_fd);
        }
        close(body_pipe[0]);
        close(output_pipe[1]);
#ifdef __APPLE__
        snprintf(config_path, sizeof(config_path), "/dev/fd/%d", config_pipe[0]);
#else
        snprintf(config_path, sizeof(config_path), "/proc/self/fd/%d", config_pipe[0]);
#endif
        execl(curl_path, curl_path, "--disable", "--config", config_path,
              "--data-binary", "@-", (char *)NULL);
        _exit(127);
    }
    close(config_pipe[0]);
    config_pipe[0] = -1;
    close(body_pipe[0]);
    body_pipe[0] = -1;
    close(output_pipe[1]);
    output_pipe[1] = -1;
    /* curl needs EOF on --config before it starts draining stdin. An SDP
     * offer can exceed the capacity of the body pipe. */
    if (write_all(config_pipe[1], config, strlen(config), &limit) < 0)
        goto cleanup;
    close(config_pipe[1]);
    config_pipe[1] = -1;
    if (write_all(body_pipe[1], request->body, strlen(request->body), &limit) < 0)
        goto cleanup;
    close(body_pipe[1]);
    body_pipe[1] = -1;
    if (read_output(output_pipe[0], request, event_fn, event_context,
                    &limit, response) < 0)
        goto cleanup;
    close(output_pipe[0]);
    output_pipe[0] = -1;
    if (request->accept_sse && response->body[0] && event_fn &&
        event_fn(event_context, response->body) != 0)
        goto cleanup;
    for (;;) {
        pid_t state = waitpid(child, &child_status, cancelled ? WNOHANG : 0);
        if (state == child)
            break;
        if (state < 0 && errno != EINTR) {
            if (errno == ECHILD)
                child = -1;
            goto cleanup;
        }
        if (cancelled && stopped(&limit))
            goto cleanup;
        if (!state)
            (void)poll(NULL, 0, 2);
    }
    child = -1;
    if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0 ||
        response->status == 0)
        goto cleanup;
    result = 0;

cleanup:
    if (config_pipe[0] >= 0) close(config_pipe[0]);
    if (config_pipe[1] >= 0) close(config_pipe[1]);
    if (body_pipe[0] >= 0) close(body_pipe[0]);
    if (body_pipe[1] >= 0) close(body_pipe[1]);
    if (output_pipe[0] >= 0) close(output_pipe[0]);
    if (output_pipe[1] >= 0) close(output_pipe[1]);
    if (child > 0) {
        kill(child, cancelled ? SIGKILL : SIGTERM);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
            ;
    }
    memset(config, 0, sizeof(config));
    return result;
}

int le_llm_http_execute(const char *curl_path,
                        const struct le_llm_http_request *request,
                        le_llm_http_event_fn event_fn,
                        void *event_context,
                        struct le_llm_http_response *response)
{
    return execute(curl_path, request, event_fn, event_context, NULL, response);
}

int le_llm_http_post_cancelable(const char *curl_path,
                                const struct le_llm_http_request *request,
                                le_llm_http_cancel_fn cancelled, void *context,
                                struct le_llm_http_response *response)
{
    if (!request || request->accept_sse || strcmp(request->method, "POST"))
        return -1;
    return execute(curl_path, request, NULL, context, cancelled, response);
}
