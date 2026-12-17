/*
 * LibreEcho audio companion daemon.
 *
 * This file deliberately uses the ALSA control UAPI directly.  There is no
 * dependency on libasound, which keeps the daemon usable on the target's
 * small musl userspace.  The amixer path is retained as a compatibility
 * fallback for vendor mixers whose controls cannot be written through the
 * normal control ioctls.
 */
#ifndef _DEFAULT_SOURCE
# define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
# define _POSIX_C_SOURCE 200809L
#endif

#include "adapter.h"
#include "event_sound.h"
#include "log.h"
#include "owner_eq.h"
#include "sleep_generator.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#if defined(__linux__)
# include <sys/prctl.h>
#endif
#include <time.h>
#include <unistd.h>

#if defined(__has_include)
# if __has_include(<sound/asound.h>)
#  include <sound/asound.h>
#  define LE_HAVE_ASOUND_H 1
# endif
#elif defined(__linux__)
/* Linux target kernels normally ship the UAPI header. */
# include <sound/asound.h>
# define LE_HAVE_ASOUND_H 1
#endif

#ifndef LE_HAVE_ASOUND_H
/*
 * Minimal Linux 3.x control UAPI fallback.  These layouts match the 32-bit
 * ARM UAPI and are only used when sound/asound.h is not installed.
 */
# include <sys/ioctl.h>
# define SNDRV_CTL_ELEM_ID_NAME_MAXLEN 44
# define SNDRV_CTL_ELEM_TYPE_BOOLEAN 1
# define SNDRV_CTL_ELEM_TYPE_INTEGER 2
# define SNDRV_CTL_ELEM_TYPE_ENUMERATED 3
# define SNDRV_CTL_ELEM_TYPE_INTEGER64 6
# define SNDRV_CTL_ELEM_ACCESS_READ  (1U << 0)
# define SNDRV_CTL_ELEM_ACCESS_WRITE (1U << 1)
# define SNDRV_CTL_ELEM_IFACE_CARD 0
# define SNDRV_CTL_ELEM_IFACE_MIXER 2

typedef int snd_ctl_elem_type_t;
typedef int snd_ctl_elem_iface_t;

struct snd_ctl_card_info {
    int card;
    int pad;
    unsigned char id[16];
    unsigned char driver[16];
    unsigned char name[32];
    unsigned char longname[80];
    unsigned char reserved_[16];
    unsigned char mixername[80];
    unsigned char components[128];
};

struct snd_ctl_elem_id {
    unsigned int numid;
    snd_ctl_elem_iface_t iface;
    unsigned int device;
    unsigned int subdevice;
    unsigned char name[SNDRV_CTL_ELEM_ID_NAME_MAXLEN];
    unsigned int index;
};

struct snd_ctl_elem_list {
    unsigned int offset;
    unsigned int space;
    unsigned int used;
    unsigned int count;
    struct snd_ctl_elem_id *pids;
    unsigned char reserved[50];
};

struct snd_ctl_elem_info {
    struct snd_ctl_elem_id id;
    snd_ctl_elem_type_t type;
    unsigned int access;
    unsigned int count;
    int owner;
    union {
        struct { long min, max, step; } integer;
        struct { long long min, max, step; } integer64;
        unsigned char reserved[128];
    } value;
    unsigned char reserved[64];
};

struct snd_ctl_elem_value {
    struct snd_ctl_elem_id id;
    unsigned int indirect:1;
    union {
        union { long value[128]; long *value_ptr; } integer;
        union { long long value[64]; long long *value_ptr; } integer64;
        union { unsigned int item[128]; unsigned int *item_ptr; } enumerated;
        unsigned char bytes[512];
    } value;
    unsigned char reserved[128];
};

# define SNDRV_CTL_IOCTL_CARD_INFO \
    _IOR('U', 0x01, struct snd_ctl_card_info)
# define SNDRV_CTL_IOCTL_ELEM_LIST \
    _IOWR('U', 0x10, struct snd_ctl_elem_list)
# define SNDRV_CTL_IOCTL_ELEM_INFO \
    _IOWR('U', 0x11, struct snd_ctl_elem_info)
# define SNDRV_CTL_IOCTL_ELEM_READ \
    _IOWR('U', 0x12, struct snd_ctl_elem_value)
# define SNDRV_CTL_IOCTL_ELEM_WRITE \
    _IOWR('U', 0x13, struct snd_ctl_elem_value)
#endif

#define LE_MAX_CLIENTS 4
#define LE_CONTROL_MAX 1024
#define LE_DEFAULT_SOCKET LE_ADAPTER_AUDIO_SOCK
#define LE_PCM_RATE 48000
#define LE_TONE_SECONDS 2
#define LE_TONE_CHANNELS 2
#define LE_TONE_CHUNK_FRAMES 1024
#define LE_SYSTEM_AUDIO_BUS "/run/libreecho-audio/system.pcm"
#ifndef LE_AIRPLAY_ACTIVE_PATH
# define LE_AIRPLAY_ACTIVE_PATH "/run/libreecho-audio/airplay.active"
#endif

/*
 * Wake acknowledgement chirp.
 *
 * Short and quiet on purpose.  It is an acknowledgement, not an alert: it
 * has to be audible across a room without being startling at night, and it
 * has to finish well before the speaker starts talking, because the same
 * audio is captured by the microphone and only the echo canceller keeps it
 * out of the transcript.  90ms of a rising two-tone pair is enough to be
 * recognised as "I heard you" and short enough not to overlap a command.
 */
#define LE_CHIRP_MS 90
#define LE_CHIRP_LOW_HZ 880.0
#define LE_CHIRP_HIGH_HZ 1320.0
#define LE_CHIRP_AMPLITUDE 4200.0
/*
 * Alarm and timer ring.  The chirp level is right for an acknowledgement but
 * far too quiet for something that has to wake or alert someone (it is the
 * same -18 dBFS as a button press).  The ring is requested with "ring":true
 * and plays at about -7 dBFS peak, still scaled by the master volume in the
 * engine and well clear of clipping.
 */
#define LE_RING_AMPLITUDE 14700.0

/*
 * Cue rate limit.
 *
 * Every cue request used to fork its own writer straight onto the shared
 * system PCM, so nothing bounded how often a caller could trigger one: a
 * repeated trigger (a looping wake-word signal, a stuck button) became a
 * rapid-fire burst of overlapping short playbacks.  That overlap is the
 * stream-lock contention shape that panics the AFE period IRQ path, so the
 * limit lives here at the audio boundary and covers every caller -- button
 * cues, the wake chirp, timers, and anything added later.
 *
 * 200ms is twice the 90ms chirp, so consecutive cues never touch even
 * without the in-flight guard, and it caps a caller at five cues a second:
 * fast enough that an intentional press cue still feels immediate (the gate
 * only ever drops, it never delays or queues), while a runaway trigger can
 * no longer become a machine-gun run of writers.
 */
#define LE_CUE_MIN_INTERVAL_MS 200
/* start_cue's third outcome: the gate refused, nothing was forked. */
#define LE_CUE_THROTTLED 1

/*
 * Sleep/nursery source.
 *
 * Written to the media bus rather than the system bus, because this is
 * content the device is playing rather than a notification: it should duck
 * for an announcement and stop when something else takes over media, which
 * is what the media bus already gives us for free.  The shared engine's
 * mono programme feed (and therefore the AEC reference) carries it, so a
 * wake word still sees the audio it must cancel.
 *
 * The synthesis itself lives in the header-only sleep_generator unit, which
 * keeps this daemon's explicit source list and build unchanged.  What stays
 * here is the process plumbing: one child per stream, a bounded stop ramp,
 * and the real media-bus write with the same EAGAIN/poll handling as the
 * other generators.
 */
#ifndef LE_MEDIA_AUDIO_BUS
#define LE_MEDIA_AUDIO_BUS "/run/libreecho-audio/media.pcm"
#endif

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_sleep_stop;
/* Raised by SIGTERM in a sample child: finish on a faded chunk and exit. */
static volatile sig_atomic_t g_sample_stop;

struct audio_control {
    int found;
    int writable;
    int score;
    int mute_semantics;
    struct snd_ctl_elem_id id;
    struct snd_ctl_elem_info info;
    char name[SNDRV_CTL_ELEM_ID_NAME_MAXLEN];
};

struct audio_hw {
    int card;
    int ctl_fd;
    char ctl_path[64];
    char pcm_path[64];
    struct audio_control master;
    struct audio_control capture;
    struct audio_control dif1[8]; /* Read-only exact differential input observations. */
    struct audio_control micpga[4]; /* Exact Radar ADC controls, never guessed by score. */
    struct audio_control capture_switch;
    struct audio_control amplifier_switch;
    int have_card_info;
    int output_available;
    int volume;
    int gain;
    int muted;
    int notification_volume;
    /* Last level explicitly asked for, by the API or the buttons; -1 until
       something asks.  Used to notice an outside writer changing the mixer. */
    int requested_volume;
    int volume_guard_warned;
    long long guard_due_ms;
    int reference_ready;
    int volume_publish_pending;
    long long last_volume_retry_ms;
    char airplay_session[96];
    /* Fixed-size high-water mark: marker ctime orders sessions without an
     * ever-growing set of ended session IDs. */
    char airplay_newest_session[96];
    long long airplay_newest_sec;
    long airplay_newest_nsec;
    int airplay_newest_ended;
    int airplay_restore_pending;
    long long airplay_controller_missing_since_ms;
    char airplay_callback[96];
    long long airplay_callback_sec;
    long airplay_callback_nsec;
    int airplay_baseline;
    int airplay_sender_volume;
    int airplay_local_override;
    char airplay_controller_socket[128];
    /* The running sleep-noise child, so a second start replaces the first
       rather than layering two generators onto the same bus. */
    pid_t noise_pid;
    /* One sample child at a time; this also lets the reaper clear ownership. */
    pid_t sample_pid;
    /* Which owner event sound the live sample child is playing, or -1 for a
       bundled sample, so a timer dismissal stops only its own ring. */
    int sample_event;
    /*
     * Cue playback: at most one writer at a time, and at most one cue per
     * LE_CUE_MIN_INTERVAL_MS.  The PID is the writer slot and the timestamp
     * is CLOCK_MONOTONIC, so the window survives an NTP step.  Requests are
     * dropped, never queued, so a burst cannot drain into one later.
     */
    pid_t cue_pid;
    long long cue_started_ms;
    unsigned long cue_throttled;
    int noise_source;
    int noise_bed;
    int noise_tempo;
    long noise_seconds;
    long noise_fade_seconds;
    int noise_level;
    /* CLOCK_MONOTONIC, so the sleep timer keeps counting correctly across an
       NTP step -- a wall-clock start would make the remaining time jump. */
    time_t noise_started;
    int startup_sound;
    int amplifier_on;
    char system_audio_bus[PATH_MAX];
    int volume_leveling;     /* music AVL in the audio engine, persisted */
    int do_not_disturb;      /* owner's DND switch, persisted in LE_DND_PATH */
    long long last_leveling_check_ms;
    /* Separate assistant-reply level (#409), persisted.  0: replies follow
     * the master (the default); 1: reply_volume is their own level. */
    int reply_volume_custom;
    int reply_volume;
    long long last_reply_check_ms;
    /* Residual media level while ducked (percent), persisted.  0: the
     * engine's compiled default applies; 1: duck_percent is the owner's. */
    int duck_percent_custom;
    int duck_percent;
    long long last_duck_check_ms;
    /* Owner equaliser (half-dB per band) and speaker boost (0/3/6 dB),
     * persisted; the preset name is display only. */
    int eq_halves[LE_EQ_BANDS];
    char eq_preset[LE_EQ_PRESET_MAX];
    int boost_db;
    long long last_owner_eq_check_ms;
};

struct client {
    int fd;
    char input[LE_ADAPTER_MSG_MAX];
    size_t input_used;
    char output[LE_ADAPTER_MSG_MAX];
    size_t output_used;
    size_t output_sent;
};

static void signal_stop(int signo)
{
    (void)signo;
    g_stop = 1;
}

static void signal_child(int signo)
{
    (void)signo;
}

static void clear_noise_state(struct audio_hw *audio)
{
    audio->noise_pid = 0;
    audio->noise_seconds = 0;
    audio->noise_fade_seconds = 0;
    audio->noise_level = 0;
    audio->noise_started = 0;
}

static void reap_children(struct audio_hw *audio)
{
    pid_t done;

    for (;;) {
        done = waitpid(-1, NULL, WNOHANG);
        if (done > 0) {
            if (done == audio->sample_pid)
                audio->sample_pid = 0;
            if (done == audio->cue_pid)
                audio->cue_pid = 0;
            if (done == audio->noise_pid)
                clear_noise_state(audio);
            continue;
        }
        if (done < 0 && errno == EINTR)
            continue;
        break;
    }
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -1;
    return 0;
}

static int set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags < 0 || fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0)
        return -1;
    return 0;
}

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    char *p;
    size_t n;

    if (!path || !*path)
        return -1;
    n = strlen(path);
    if (n >= sizeof(tmp))
        return -1;
    memcpy(tmp, path, n + 1);

    for (p = tmp + 1; *p; ++p) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(tmp, mode) < 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST)
        return -1;
    return 0;
}

static int ensure_socket_parent(const char *socket_path)
{
    char parent[PATH_MAX];
    char *slash;
    size_t n;

    n = strlen(socket_path);
    if (n >= sizeof(parent))
        return -1;
    memcpy(parent, socket_path, n + 1);
    slash = strrchr(parent, '/');
    if (!slash)
        return 0;
    if (slash == parent)
        return 0;
    *slash = '\0';
    return mkdir_p(parent, 0755);
}

static int listen_socket(const char *path)
{
    struct sockaddr_un address;
    int fd;
    size_t path_len;

    if (ensure_socket_parent(path) < 0) {
        perror("audiod: create socket directory");
        return -1;
    }
    path_len = strlen(path);
    if (path_len >= sizeof(address.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    if (set_cloexec(fd) < 0 || set_nonblocking(fd) < 0) {
        close(fd);
        return -1;
    }

    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, path_len + 1);
    (void)unlink(path);
    if (bind(fd, (struct sockaddr *)&address,
             (socklen_t)(offsetof(struct sockaddr_un, sun_path) + path_len + 1)) < 0 ||
        listen(fd, LE_MAX_CLIENTS) < 0 || chmod(path, 0660) < 0) {
        int saved_errno = errno;
        close(fd);
        (void)unlink(path);
        errno = saved_errno;
        return -1;
    }
    return fd;
}

static void close_client(struct client *client)
{
    if (client->fd >= 0)
        close(client->fd);
    memset(client, 0, sizeof(*client));
    client->fd = -1;
}

static const char *json_value(const char *json, const char *key)
{
    char needle[96];
    const char *p;
    size_t key_len;

    key_len = strlen(key);
    if (key_len + 3 > sizeof(needle))
        return NULL;
    (void)snprintf(needle, sizeof(needle), "\"%s\"", key);
    p = json;
    while ((p = strstr(p, needle)) != NULL) {
        const char *q = p + key_len + 2;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
            ++q;
        if (*q == ':') {
            ++q;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
                ++q;
            return q;
        }
        p += key_len + 2;
    }
    return NULL;
}

static int json_long(const char *json, const char *key, long *value)
{
    const char *p = json_value(json, key);
    char *end;
    long parsed;

    if (!p)
        return -1;
    errno = 0;
    parsed = strtol(p, &end, 10);
    if (p == end || errno == ERANGE)
        return -1;
    if (*end != '\0' && *end != ',' && *end != '}' && *end != ']' &&
        *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n')
        return -1;
    *value = parsed;
    return 0;
}

static int json_bool(const char *json, const char *key, int *value)
{
    const char *p = json_value(json, key);

    if (!p)
        return -1;
    if (!strncmp(p, "true", 4) &&
        (p[4] == '\0' || p[4] == ',' || p[4] == '}' || p[4] == ' ' ||
         p[4] == '\t' || p[4] == '\r' || p[4] == '\n')) {
        *value = 1;
        return 0;
    }
    if (!strncmp(p, "false", 5) &&
        (p[5] == '\0' || p[5] == ',' || p[5] == '}' || p[5] == ' ' ||
         p[5] == '\t' || p[5] == '\r' || p[5] == '\n')) {
        *value = 0;
        return 0;
    }
    return -1;
}

static int json_string(const char *json, const char *key,
                       char *out, size_t out_size)
{
    const char *p = json_value(json, key);
    size_t used = 0;

    if (!p || *p != '"' || out_size == 0)
        return -1;
    ++p;
    while (*p && *p != '"') {
        if (*p == '\\') {
            ++p;
            if (!*p || used + 1 >= out_size)
                return -1;
            /* Command names do not need escaped characters; accept common JSON escapes. */
            switch (*p) {
            case '"': case '\\': case '/': out[used++] = *p; break;
            case 'n': out[used++] = '\n'; break;
            case 'r': out[used++] = '\r'; break;
            case 't': out[used++] = '\t'; break;
            default: return -1;
            }
        } else {
            if ((unsigned char)*p < 0x20 || used + 1 >= out_size)
                return -1;
            out[used++] = *p;
        }
        ++p;
        if (used + 1 >= out_size && *p != '"')
            return -1;
    }
    if (*p != '"')
        return -1;
    out[used] = '\0';
    return 0;
}

static int json_quote(char *output, size_t size, const char *input)
{
    size_t used = 0;

    while (input && *input) {
        unsigned char c = (unsigned char)*input++;

        if (c == '"' || c == '\\' || c == '\n' ||
            c == '\r' || c == '\t') {
            if (used + 2 >= size)
                return -1;
            output[used++] = '\\';
            output[used++] = c == '\n' ? 'n' :
                             c == '\r' ? 'r' :
                             c == '\t' ? 't' : (char)c;
        } else {
            if (c < 0x20 || used + 1 >= size)
                return -1;
            output[used++] = (char)c;
        }
    }
    output[used] = '\0';
    return 0;
}

static int parse_request(char *message, unsigned long *id,
                         char *command, size_t command_size)
{
    long version;
    long request_id;

    *id = 0;
    if (json_long(message, "v", &version) < 0 ||
        version != LE_ADAPTER_PROTO_VERSION ||
        json_long(message, "id", &request_id) < 0 || request_id < 0 ||
        json_string(message, "cmd", command, command_size) < 0)
        return -1;
    *id = (unsigned long)request_id;
    return 0;
}

static int response_ok(char *out, size_t out_size, unsigned long id,
                       const char *data)
{
    int n = snprintf(out, out_size,
                     "{\"v\":%d,\"id\":%lu,\"ok\":true,\"data\":%s}\n",
                     LE_ADAPTER_PROTO_VERSION, id, data);
    return n >= 0 && (size_t)n < out_size ? n : -1;
}

static int response_error(char *out, size_t out_size, unsigned long id,
                          const char *error)
{
    int n = snprintf(out, out_size,
                     "{\"v\":%d,\"id\":%lu,\"ok\":false,\"error\":\"%s\"}\n",
                     LE_ADAPTER_PROTO_VERSION, id, error);
    return n >= 0 && (size_t)n < out_size ? n : -1;
}

static void lower_name(const unsigned char *name, char *lower, size_t size)
{
    size_t i;
    if (size == 0)
        return;
    for (i = 0; i + 1 < size && name[i] != '\0'; ++i) {
        unsigned char ch = name[i];
        if (ch >= 'A' && ch <= 'Z')
            ch = (unsigned char)(ch - 'A' + 'a');
        lower[i] = (char)ch;
    }
    lower[i] = '\0';
}

static int contains(const char *name, const char *part)
{
    return strstr(name, part) != NULL;
}

static int control_score(const char *name, int kind, int *mute_semantics)
{
    int score = 0;
    int capture = contains(name, "capture") || contains(name, "mic") ||
                  contains(name, "input");
    int playback = contains(name, "playback") || contains(name, "speaker") ||
                   contains(name, "headphone");

    *mute_semantics = 0;
    if (kind == 0) { /* master playback volume */
        if (!contains(name, "volume") || capture)
            return 0;
        if (contains(name, "master") && contains(name, "playback")) score = 100;
        else if (contains(name, "speaker") && contains(name, "playback")) score = 90;
        else if (contains(name, "headphone") && contains(name, "playback")) score = 80;
        else if (playback) score = 70;
        else score = 20;
    } else if (kind == 1) { /* capture volume */
        if (!contains(name, "volume") || !capture)
            return 0;
        if (contains(name, "capture")) score = 100;
        else if (contains(name, "mic")) score = 90;
        else score = 50;
    } else { /* capture switch/mute */
        if ((!contains(name, "switch") && !contains(name, "mute")) || !capture)
            return 0;
        if (contains(name, "mute") && !contains(name, "switch")) {
            score = 80;
            *mute_semantics = 1;
        } else if (contains(name, "capture") && contains(name, "switch")) {
            score = 100;
        } else if (contains(name, "mic")) {
            score = 90;
        } else {
            score = 40;
        }
    }
    return score;
}

static void consider_control(struct audio_control *selected,
                             const struct snd_ctl_elem_id *id,
                             const struct snd_ctl_elem_info *info, int kind)
{
    char name[SNDRV_CTL_ELEM_ID_NAME_MAXLEN];
    int mute_semantics;
    int score;

    lower_name(id->name, name, sizeof(name));
    score = control_score(name, kind, &mute_semantics);
    if (score == 0 || score <= selected->score)
        return;
    memset(selected, 0, sizeof(*selected));
    selected->found = 1;
    selected->writable = (info->access & SNDRV_CTL_ELEM_ACCESS_WRITE) != 0;
    selected->score = score;
    selected->mute_semantics = mute_semantics;
    selected->id = *id;
    selected->info = *info;
    memcpy(selected->name, id->name, sizeof(selected->name));
    selected->name[sizeof(selected->name) - 1] = '\0';
}

static void select_control(struct audio_control *selected,
                           const struct snd_ctl_elem_id *id,
                           const struct snd_ctl_elem_info *info)
{
    memset(selected, 0, sizeof(*selected));
    selected->found = 1;
    selected->writable = (info->access & SNDRV_CTL_ELEM_ACCESS_WRITE) != 0;
    selected->id = *id;
    selected->info = *info;
    memcpy(selected->name, id->name, sizeof(selected->name));
    selected->name[sizeof(selected->name) - 1] = '\0';
}

static int enumerate_controls(struct audio_hw *audio)
{
    struct snd_ctl_elem_list list;
    struct snd_ctl_elem_id *ids;
    unsigned int count;
    unsigned int i;

    memset(&list, 0, sizeof(list));
    if (ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0)
        return -1;
    count = list.count;
    if (count == 0)
        return 0;
    if (count > LE_CONTROL_MAX)
        count = LE_CONTROL_MAX;

    ids = calloc(count, sizeof(*ids));
    if (!ids)
        return -1;
    memset(&list, 0, sizeof(list));
    list.space = count;
    list.pids = ids;
    if (ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) {
        free(ids);
        return -1;
    }

    for (i = 0; i < list.used && i < count; ++i) {
        struct snd_ctl_elem_info info;
        memset(&info, 0, sizeof(info));
        info.id = ids[i];
        if (ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
            continue;
        if (info.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED &&
            !strcmp((const char *)ids[i].name, "Ext_Speaker_Amp_Switch")) {
            select_control(&audio->amplifier_switch, &ids[i], &info);
            continue;
        }
        if (info.type != SNDRV_CTL_ELEM_TYPE_BOOLEAN &&
            info.type != SNDRV_CTL_ELEM_TYPE_INTEGER &&
            info.type != SNDRV_CTL_ELEM_TYPE_INTEGER64)
            continue;
        consider_control(&audio->master, &ids[i], &info, 0);
        {
            static const char *const names[4] = {
                "ADC_A MICPGA Volume Ctrl", "ADC_B MICPGA Volume Ctrl",
                "ADC_C MICPGA Volume Ctrl", "ADC_D MICPGA Volume Ctrl"
            };
            unsigned int adc;
            for (adc = 0; adc < 4; ++adc)
                if (!strcmp((const char *)ids[i].name, names[adc]))
                    select_control(&audio->micpga[adc], &ids[i], &info);
        }
        {
            static const char *const names[8] = {
                "ADC_A DIF1_L Input Gain", "ADC_A DIF1_R Input Gain",
                "ADC_B DIF1_L Input Gain", "ADC_B DIF1_R Input Gain",
                "ADC_C DIF1_L Input Gain", "ADC_C DIF1_R Input Gain",
                "ADC_D DIF1_L Input Gain", "ADC_D DIF1_R Input Gain"
            };
            unsigned int channel;
            for (channel = 0; channel < 8; ++channel)
                if (!strcmp((const char *)ids[i].name, names[channel]))
                    select_control(&audio->dif1[channel], &ids[i], &info);
        }
        consider_control(&audio->capture, &ids[i], &info, 1);
        consider_control(&audio->capture_switch, &ids[i], &info, 2);
    }
    free(ids);
    return 0;
}

static int read_control_value(const struct audio_hw *audio,
                              const struct audio_control *control,
                              long long *value)
{
    struct snd_ctl_elem_value elem;

    if (!control->found || audio->ctl_fd < 0)
        return -1;
    memset(&elem, 0, sizeof(elem));
    elem.id = control->id;
    if (ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_ELEM_READ, &elem) < 0)
        return -1;
    if (control->info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64)
        *value = elem.value.integer64.value[0];
    else if (control->info.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN ||
             control->info.type == SNDRV_CTL_ELEM_TYPE_INTEGER)
        *value = elem.value.integer.value[0];
    else if (control->info.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED)
        *value = elem.value.enumerated.item[0];
    else
        return -1;
    return 0;
}

static int percent_from_range(long long value, long long min, long long max)
{
    long long result;
    if (max <= min)
        return 0;
    if (value <= min)
        return 0;
    if (value >= max)
        return 100;
    result = ((value - min) * 100 + (max - min) / 2) / (max - min);
    if (result < 0) result = 0;
    if (result > 100) result = 100;
    return (int)result;
}

static long long value_for_percent(long long min, long long max, int percent)
{
    long long range = max - min;
    return min + (range * percent + 50) / 100;
}

static int is_speaker_pcm_volume(const struct audio_control *control)
{
    return control->found && !strcmp(control->name, "PCM Playback Volume");
}

static long long speaker_value_for_percent(long long min, long long max,
                                           int percent)
{
    long long unity = min + 127;
    long long floor = min + 67;

    if (unity > max)
        return -1;
    if (percent <= 0)
        return min;
    if (floor > unity)
        floor = min;
    return floor + ((unity - floor) * (percent - 1) + 49) / 99;
}

static int write_percent_control(const struct audio_hw *audio,
                                 const struct audio_control *control,
                                 int percent)
{
    struct snd_ctl_elem_value elem;
    long long min;
    long long max;
    long long value;
    unsigned int i;

    if (!control->found || !control->writable || audio->ctl_fd < 0)
        return -1;
    if (percent < 0 || percent > 100)
        return -1;
    if (control->info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64) {
        min = control->info.value.integer64.min;
        max = control->info.value.integer64.max;
    } else if (control->info.type == SNDRV_CTL_ELEM_TYPE_INTEGER) {
        min = control->info.value.integer.min;
        max = control->info.value.integer.max;
    } else {
        return -1;
    }
    if (max < min)
        return -1;
    if (is_speaker_pcm_volume(control) && max - min < 127)
        return -1;
    value = is_speaker_pcm_volume(control)
          ? speaker_value_for_percent(min, max, percent)
          : value_for_percent(min, max, percent);
    if (value < min || value > max) return -1;

    memset(&elem, 0, sizeof(elem));
    elem.id = control->id;
    if (control->info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64) {
        for (i = 0; i < control->info.count && i < 64; ++i)
            elem.value.integer64.value[i] = value;
    } else {
        for (i = 0; i < control->info.count && i < 128; ++i)
            elem.value.integer.value[i] = (long)value;
    }
    return ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &elem) < 0 ? -1 : 0;
}

static int write_switch_control(const struct audio_hw *audio,
                                const struct audio_control *control, int muted)
{
    struct snd_ctl_elem_value elem;
    long value;
    unsigned int i;

    if (!control->found || !control->writable || audio->ctl_fd < 0 ||
        control->info.type != SNDRV_CTL_ELEM_TYPE_BOOLEAN)
        return -1;
    value = control->mute_semantics ? muted : !muted;
    memset(&elem, 0, sizeof(elem));
    elem.id = control->id;
    for (i = 0; i < control->info.count && i < 128; ++i)
        elem.value.integer.value[i] = value;
    return ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &elem) < 0 ? -1 : 0;
}

static int run_amixer(const struct audio_hw *audio, const char *name,
                      const char *value)
{
    char card[16];
    char control[SNDRV_CTL_ELEM_ID_NAME_MAXLEN + 1];
    char setting[32];
    char *const argv[] = { (char *)"amixer", (char *)"-c", card,
                           (char *)"sset", control, setting, NULL };
    pid_t pid;
    pid_t waited;
    int status = 0;

    if (!name || !*name)
        return -1;
    (void)snprintf(card, sizeof(card), "%d", audio->card);
    (void)snprintf(control, sizeof(control), "%s", name);
    (void)snprintf(setting, sizeof(setting), "%s", value);
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        execvp("amixer", argv);
        _exit(127);
    }
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0)
        return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static const char *control_name_or_default(const struct audio_control *control,
                                           const char *fallback)
{
    return control->found && control->name[0] ? control->name : fallback;
}

#ifndef LE_MASTER_VOLUME_PATH
#define LE_MASTER_VOLUME_PATH "/run/libreecho-audio/master.volume"
#endif
#ifndef LE_MASTER_VOLUME_DIR
#define LE_MASTER_VOLUME_DIR "/run/libreecho-audio"
#endif
/* Music volume leveling (the audio engine's AVL).  The owner's choice is
 * persisted here ("on"/"off"); the engine follows the RAM flag file, which
 * exists only while leveling is off.  A missing or unreadable choice means
 * off: the 0.14.3 leveler pumps on real music (it is not yet stock-accurate),
 * so it is an explicit, experimental opt-in until it is reworked (0.15). */
#ifndef LE_VOLUME_LEVELING_PATH
#define LE_VOLUME_LEVELING_PATH "/data/libreecho/config/volume-leveling"
#endif
#ifndef LE_AVL_DISABLED_PATH
/* The engine watches this beside master.volume (LE_MASTER_VOLUME_DIR). */
#define LE_AVL_DISABLED_PATH "/run/libreecho-audio/avl.disabled"
#endif
/* Do not disturb: the owner's switch.  Stored beside volume leveling with the
 * same atomic "on"/"off" file.  While it is on, chimes, press tones, wake
 * chirps and action samples are dropped unless the caller marks them
 * priority (timer alarms are).  esphomed reads the same file and drops Home
 * Assistant announcements.  A missing file means off. */
#ifndef LE_DND_PATH
#define LE_DND_PATH "/data/libreecho/config/do-not-disturb"
#endif
static int flag_file_load(const char *path);
static int volume_leveling_load(void);
static int volume_leveling_apply(int enabled);
/* Separate reply volume (#409).  The owner's level for assistant replies,
 * announcements and chimes (the engine's system and announcement buses) is
 * persisted here as a decimal 0..100; a missing or invalid file means replies
 * follow the master volume, exactly as before.  While a level is set it is
 * published beside master.volume as reply.volume in the same form; the file
 * is absent while replies follow the master. */
#ifndef LE_REPLY_VOLUME_PATH
#define LE_REPLY_VOLUME_PATH "/data/libreecho/config/reply-volume"
#endif
#ifndef LE_REPLY_VOLUME_RUNTIME_PATH
/* Literal, beside master.volume (LE_MASTER_VOLUME_DIR may be a variable in tests). */
#define LE_REPLY_VOLUME_RUNTIME_PATH "/run/libreecho-audio/reply.volume"
#endif
static int reply_volume_load(int *volume);
static int reply_volume_publish(int custom, int volume);
/* Media duck under higher-priority audio (voice turns, announcements): the
 * owner's residual media level in percent, persisted as decimal 0..100.  A
 * missing or invalid file means the engine's compiled default applies;
 * while a level is set it is published beside master.volume as duck.volume
 * in the same form. */
#ifndef LE_DUCK_PERCENT_PATH
#define LE_DUCK_PERCENT_PATH "/data/libreecho/config/duck-percent"
#endif
#ifndef LE_DUCK_PERCENT_RUNTIME_PATH
#define LE_DUCK_PERCENT_RUNTIME_PATH "/run/libreecho-audio/duck.volume"
#endif
/* What the engine applies while duck.volume is absent (its compiled
 * MEDIA_DUCK_Q15 default, ~25 percent). */
#define LE_DUCK_ENGINE_DEFAULT 25
static int duck_percent_load(int *percent);
static int duck_percent_publish(int custom, int percent);
static int owner_file_write(const char *path, const char *text, mode_t mode, int durable);
static int owner_file_remove(const char *path);
/* Owner equaliser (four bands) and speaker boost.  audiod owns both: the
 * choice is persisted here (absent while flat / 0 dB) and published into the
 * audio runtime root as tone.conf (schema 2) and boost.conf, which the engine
 * reads while playing.  Each runtime file is absent while flat / 0 dB, so the
 * stock sound needs no file at all.  The persisted tone file is the runtime
 * body with a leading preset=<name> line (display only). */
#ifndef LE_TONE_PATH
#define LE_TONE_PATH "/data/libreecho/config/tone"
#endif
#ifndef LE_BOOST_PATH
#define LE_BOOST_PATH "/data/libreecho/config/speaker-boost"
#endif
#ifndef LE_TONE_RUNTIME_PATH
#define LE_TONE_RUNTIME_PATH "/run/libreecho-audio/tone.conf"
#endif
#ifndef LE_BOOST_RUNTIME_PATH
#define LE_BOOST_RUNTIME_PATH "/run/libreecho-audio/boost.conf"
#endif
#define OWNER_FILE_MAX 256
static void owner_tone_load(int halves[LE_EQ_BANDS], char preset[LE_EQ_PRESET_MAX]);
static int owner_boost_load(void);
static int owner_tone_publish(const int halves[LE_EQ_BANDS]);
static int owner_boost_publish(int db);
static void owner_tone_log(const int halves[LE_EQ_BANDS], const char *preset);
/* How often the guard re-reads the mixer while idle, in milliseconds. */
#define VOLUME_GUARD_POLL_MS 250

static int audio_set_volume(struct audio_hw *audio, int volume);
static int airplay_media_active(void);

static int micpga_snapshot(const struct audio_hw *, int [4][2]);
static int micpga_count(const struct audio_hw *);

static void refresh_state_mode(struct audio_hw *audio, int maintain)
{
    long long value;
    int reference_ok = 0;

    if (read_control_value(audio, &audio->master, &value) == 0) {
        long long min = audio->master.info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64
                      ? audio->master.info.value.integer64.min
                      : audio->master.info.value.integer.min;
        long long max = audio->master.info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64
                      ? audio->master.info.value.integer64.max
                      : audio->master.info.value.integer.max;
        long long reference = is_speaker_pcm_volume(&audio->master)
                            ? speaker_value_for_percent(min, max, 100) : max;
        reference_ok = is_speaker_pcm_volume(&audio->master) &&
                       reference >= min && reference <= max && value == reference;
        /* Physical PCM remains at 0 dB even while sender media plays. */
        if (maintain && !reference_ok && audio->requested_volume >= 0) {
            int warn = !audio->volume_guard_warned;
            if (warn)
                le_log_warn("audiod: physical reference changed: raw %lld of %lld..%lld; restoring unity",
                            value, min, max);
            audio->volume_guard_warned = 1;
            if (!is_speaker_pcm_volume(&audio->master) ||
                write_percent_control(audio, &audio->master, 100) < 0 ||
                read_control_value(audio, &audio->master, &value) < 0 || value != reference) {
                if (warn) le_log_warn("audiod: physical reference restoration unavailable");
            } else reference_ok = 1;
        }
    }
    audio->reference_ready = reference_ok;
    if (audio->have_card_info)
        audio->output_available = reference_ok && !audio->volume_publish_pending &&
                                  audio->master.found &&
                                  access(audio->pcm_path, F_OK) == 0;
    /* Radar gain is the requested configuration, not an inverse of a lossy
     * hardware mapping or a guessed single ADC. Actual values are separate. */
    if (!micpga_count(audio) && read_control_value(audio, &audio->capture, &value) == 0) {
        long long min = audio->capture.info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64
                      ? audio->capture.info.value.integer64.min : audio->capture.info.value.integer.min;
        long long max = audio->capture.info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64
                      ? audio->capture.info.value.integer64.max : audio->capture.info.value.integer.max;
        audio->gain = percent_from_range(value, min, max);
    }
    if (read_control_value(audio, &audio->capture_switch, &value) == 0)
        audio->muted = audio->capture_switch.mute_semantics ? (value != 0) : (value == 0);
}

/* Maintenance callers retain the native speaker reference guard. */
static void refresh_state(struct audio_hw *audio) { refresh_state_mode(audio, 1); }

/* Run maintenance independently of status and bound poll by the remaining
 * interval. A busy socket or EINTR must not restart the guard clock. */
static int reference_guard_wait(struct audio_hw *audio, long long now_ms)
{
    if (now_ms <= 0) {
        refresh_state(audio);
        audio->guard_due_ms = 0;
        return VOLUME_GUARD_POLL_MS;
    }
    if (audio->guard_due_ms && now_ms >= audio->guard_due_ms)
        refresh_state(audio);
    if (now_ms >= audio->guard_due_ms)
        audio->guard_due_ms = now_ms + VOLUME_GUARD_POLL_MS;
    return (int)(audio->guard_due_ms - now_ms);
}

static int amplifier_active(const struct audio_hw *audio)
{
    char status_path[96];
    char status[64];
    int fd;
    ssize_t n;

    long long value;

    if (read_control_value(audio, &audio->amplifier_switch, &value) == 0)
        return value != 0;
    (void)snprintf(status_path, sizeof(status_path),
                   "/proc/asound/card%d/pcm23p/sub0/status", audio->card);
    fd = open(status_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    n = read(fd, status, sizeof(status) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    status[n] = '\0';
    return strstr(status, "closed") == NULL;
}

static int airplay_media_active(void)
{
    struct stat state;

    /* The AirPlay bridge publishes this only after both PCM ends connect. */
    return lstat(LE_AIRPLAY_ACTIVE_PATH, &state) == 0 &&
           S_ISREG(state.st_mode);
}

static int ensure_physical_reference(struct audio_hw *audio)
{
    long long min, max, raw, unity;
    struct audio_control *control = &audio->master;
    /* Only the identified PCM control has a known raw 0 dB point. Never
     * substitute an amixer percentage on an unknown control. */
    if (!is_speaker_pcm_volume(control) || !control->writable ||
        (control->info.type != SNDRV_CTL_ELEM_TYPE_INTEGER &&
         control->info.type != SNDRV_CTL_ELEM_TYPE_INTEGER64)) return -1;
    min = control->info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64
        ? control->info.value.integer64.min : control->info.value.integer.min;
    max = control->info.type == SNDRV_CTL_ELEM_TYPE_INTEGER64
        ? control->info.value.integer64.max : control->info.value.integer.max;
    unity = speaker_value_for_percent(min, max, 100);
    if (unity < min || unity > max || read_control_value(audio, control, &raw) < 0) {
        audio->reference_ready = 0;
        return -1;
    }
    if (raw == unity) {
        audio->reference_ready = 1;
        return 0;
    }
    audio->reference_ready = 0;
    if (write_percent_control(audio, control, 100) < 0 ||
        read_control_value(audio, control, &raw) < 0 || raw != unity)
        return -1;
    audio->reference_ready = 1;
    return 0;
}

static int ensure_volume_directory(void)
{
    struct stat st;
    if (mkdir(LE_MASTER_VOLUME_DIR, 0755) < 0 && errno != EEXIST) return -1;
    if (lstat(LE_MASTER_VOLUME_DIR, &st) < 0 || !S_ISDIR(st.st_mode)) return -1;
    return 0;
}

static int audio_set_volume(struct audio_hw *audio, int volume)
{
    char temp[sizeof(LE_MASTER_VOLUME_PATH) + 16], text[8];
    int fd, n;
    if (volume < 0 || volume > 100) return -1;
    if (ensure_physical_reference(audio) < 0 || ensure_volume_directory() < 0)
        return -1;
    n = snprintf(text, sizeof(text), "%d\n", volume);
    if (snprintf(temp, sizeof(temp), "%s.tmp.XXXXXX", LE_MASTER_VOLUME_PATH) >= (int)sizeof(temp)) return -1;
    fd = mkstemp(temp);
    if (fd < 0) return -1;
    if (fchmod(fd, 0640) < 0 || write(fd, text, (size_t)n) != n || fsync(fd) < 0) {
        close(fd); unlink(temp); return -1;
    }
    if (close(fd) < 0) { unlink(temp); return -1; }
    if (rename(temp, LE_MASTER_VOLUME_PATH) < 0) { unlink(temp); return -1; }
    audio->volume = volume;
    audio->notification_volume = volume;
    audio->requested_volume = volume;
    audio->volume_publish_pending = 0;
    audio->volume_guard_warned = 0;
    return 0;
}

/* Radar's four stereo PGAs are one array setting, not the single control
 * selected by the generic capture score. Match exact names AND metadata.
 * Missing/partial/unknown metadata never authorizes a partial board write. */
static int micpga_count(const struct audio_hw *audio)
{
    int i, count = 0;
    for (i = 0; i < 4; ++i) count += !!audio->micpga[i].found;
    return count;
}

static int micpga_snapshot(const struct audio_hw *audio, int raw[4][2])
{
    int i, channel;
    if (audio->ctl_fd < 0 || micpga_count(audio) != 4) return -1;
    for (i = 0; i < 4; ++i) {
        const struct audio_control *control = &audio->micpga[i];
        struct snd_ctl_elem_value value;
        if (control->info.type != SNDRV_CTL_ELEM_TYPE_INTEGER ||
            control->info.count != 2 || control->info.value.integer.min != 0 ||
            control->info.value.integer.max != 80 ||
            !(control->info.access & SNDRV_CTL_ELEM_ACCESS_READ)) return -1;
        memset(&value, 0, sizeof(value)); value.id = control->id;
        if (ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_ELEM_READ, &value) < 0) return -1;
        for (channel = 0; channel < 2; ++channel) {
            long v = value.value.integer.value[channel];
            if (v < 0 || v > 80) return -1;
            raw[i][channel] = (int)v;
        }
    }
    return 0;
}


static int micpga_json(const struct audio_hw *audio, char *out, size_t size)
{
    int raw[4][2] = {{0}}, i, consistent = 1;
    int available = micpga_snapshot(audio, raw) == 0;
    if (!available)
        return snprintf(out, size, "\"micpga_available\":false,");
    for (i = 0; i < 4; ++i)
        if (raw[i][0] != raw[0][0] || raw[i][1] != raw[0][0]) consistent = 0;
    return snprintf(out, size,
        "\"micpga_available\":%s,\"micpga_consistent\":%s,"
        "\"micpga_0\":%d,\"micpga_1\":%d,\"micpga_2\":%d,\"micpga_3\":%d,"
        "\"micpga_4\":%d,\"micpga_5\":%d,\"micpga_6\":%d,\"micpga_7\":%d,",
        available ? "true" : "false", available && consistent ? "true" : "false",
        raw[0][0], raw[0][1], raw[1][0], raw[1][1],
        raw[2][0], raw[2][1], raw[3][0], raw[3][1]);
}

/* Installed SOC_SINGLE(max1) reports BOOLEAN for these names; INTEGER is
 * also supported when an equivalent native provider supplies exact metadata.
 * Observe all eight or publish unavailable; never write these controls. */
static int dif1_snapshot(const struct audio_hw *audio, int raw[8])
{
    int observed[8], i;
    if (audio->ctl_fd < 0) return -1;
    for (i = 0; i < 8; ++i) {
        const struct audio_control *c = &audio->dif1[i];
        struct snd_ctl_elem_value value;
        long n;
        if (!c->found || (c->info.type != SNDRV_CTL_ELEM_TYPE_BOOLEAN &&
            c->info.type != SNDRV_CTL_ELEM_TYPE_INTEGER) || c->info.count != 1 ||
            c->info.value.integer.min != 0 || c->info.value.integer.max != 1 ||
            !(c->info.access & SNDRV_CTL_ELEM_ACCESS_READ)) return -1;
        memset(&value, 0, sizeof(value)); value.id = c->id;
        if (ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_ELEM_READ, &value) < 0) return -1;
        n = value.value.integer.value[0];
        if (n < 0 || n > 1) return -1;
        observed[i] = (int)n;
    }
    memcpy(raw, observed, sizeof(observed));
    return 0;
}

static int dif1_json(const struct audio_hw *audio, char *out, size_t size)
{
    int raw[8], n;
    if (dif1_snapshot(audio, raw) < 0)
        n = snprintf(out, size, "\"dif1_available\":false,");
    else n = snprintf(out, size,
        "\"dif1_available\":true,\"dif1_0\":%d,\"dif1_1\":%d,"
        "\"dif1_2\":%d,\"dif1_3\":%d,\"dif1_4\":%d,\"dif1_5\":%d,"
        "\"dif1_6\":%d,\"dif1_7\":%d,",
        raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
    return n >= 0 && (size_t)n < size ? n : -1;
}

static int audio_set_gain(struct audio_hw *audio, int gain)
{
    char setting[16];
    if (gain < 0 || gain > 100)
        return -1;
    if (write_percent_control(audio, &audio->capture, gain) < 0) {
        (void)snprintf(setting, sizeof(setting), "%d%%", gain);
        if (run_amixer(audio,
                       control_name_or_default(&audio->capture, "Capture Volume"),
                       setting) < 0)
            return -1;
    }
    audio->gain = gain;
    return 0;
}

static int audio_set_mute(struct audio_hw *audio, int muted)
{
    const char *setting = muted ? "nocap" : "cap";
    if (write_switch_control(audio, &audio->capture_switch, muted) < 0) {
        if (run_amixer(audio,
                       control_name_or_default(&audio->capture_switch,
                                               "Capture Switch"),
                       setting) < 0)
            return -1;
    }
    audio->muted = !!muted;
    return 0;
}

/*
 * Restore the owner's capture gain and playback volume at startup.
 *
 * audio_init() only ever *read* the mixer, so whatever the codec powered up
 * with became the reported state.  The values the web daemon persists were
 * therefore decorative: a gain set through the API survived in
 * web-config.json but the hardware reset to its own default on every boot.
 *
 * That is not merely cosmetic here.  The VAD floor has to sit above the
 * noise the capture path actually produces, so it is chosen for a given
 * gain; when the gain silently reverted, the configured floor no longer
 * matched the signal and the device either stopped hearing speech or
 * stopped detecting end-of-speech.  Restoring the gain keeps the two in
 * step across a reboot.
 *
 * The values arrive through the environment, which is how the init scripts
 * already pass persisted settings to the other daemons.
 */
static int audio_set_gain(struct audio_hw *audio, int gain);
static int audio_set_volume(struct audio_hw *audio, int volume);

static int level_from_environment(const char *name, int *value)
{
    const char *text = getenv(name);
    char *end;
    long parsed;

    if (!text || !text[0])
        return 0;
    errno = 0;
    parsed = strtol(text, &end, 10);
    if (errno || *end || parsed < 0 || parsed > 100)
        return 0;
    *value = (int)parsed;
    return 1;
}

static int audio_load_logical_volume(struct audio_hw *audio)
{
    char text[8], canonical[8];
    struct stat st;
    int fd, value, length;
    char *end;
    long parsed;
    ssize_t size;
    fd = open(LE_MASTER_VOLUME_PATH, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 2 ||
        st.st_size >= (off_t)sizeof(text)) { close(fd); return -1; }
    size = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (size != st.st_size) return -1;
    text[size] = '\0';
    errno = 0;
    parsed = strtol(text, &end, 10);
    if (errno || end == text || parsed < 0 || parsed > 100) return -1;
    value = (int)parsed;
    length = snprintf(canonical, sizeof(canonical), "%d\n", value);
    if (size != length || memcmp(text, canonical, (size_t)length)) return -1;
    audio->volume = audio->notification_volume = value;
    audio->requested_volume = value;
    return 0;
}

static void apply_persisted_levels(struct audio_hw *audio)
{
    int value;
    int runtime_valid;

    if (!audio->have_card_info)
        return;
    if (level_from_environment("LE_AUDIO_MIC_GAIN", &value)) {
        if (audio_set_gain(audio, value) == 0)
            le_log_info("audiod: restored microphone gain %d", value);
        else
            le_log_warn("audiod: unable to restore microphone gain %d", value);
    }
    /* The runtime file is the last successful button/API choice. The config
     * environment is a boot fallback, not a restart-time override. */
    runtime_valid = audio_load_logical_volume(audio) == 0;
    if (!runtime_valid && level_from_environment("LE_AUDIO_VOLUME", &value)) {
        audio->volume = audio->notification_volume = value;
        audio->requested_volume = value;
        le_log_info("audiod: selected persisted volume %d", value);
    }
}

static void audio_init(struct audio_hw *audio, int card)
{
    struct snd_ctl_card_info card_info;

    memset(audio, 0, sizeof(*audio));
    audio->card = card;
    audio->ctl_fd = -1;
    audio->volume = 50;
    audio->gain = 65;
    audio->requested_volume = -1;
    audio->volume_guard_warned = 0;
    audio->noise_pid = 0;
    audio->noise_source = LE_SLEEP_SOURCE_WHITE;
    audio->noise_bed = LE_SLEEP_BED_NONE;
    audio->noise_tempo = LE_SLEEP_TEMPO_DEFAULT;
    audio->noise_seconds = 0;
    audio->noise_fade_seconds = 0;
    audio->noise_level = 0;
    audio->noise_started = 0;
    audio->muted = 0;
    audio->notification_volume = audio->volume;
    /* Boot playback is a hard-disabled image policy.  Keep the UI truthful
     * even when an older persistent config still requests a startup sound. */
    audio->startup_sound = 0;
    /* Before any hardware probing, so the engine follows the owner's choice
     * even when the codec is not available yet. */
    audio->volume_leveling = volume_leveling_load();
    if (volume_leveling_apply(audio->volume_leveling) < 0)
        le_log_warn("audiod: volume leveling flag could not be applied");
    audio->reply_volume_custom = reply_volume_load(&audio->reply_volume) == 0;
    if (reply_volume_publish(audio->reply_volume_custom, audio->reply_volume) < 0)
        le_log_warn("audiod: reply volume could not be published");
    audio->duck_percent_custom = duck_percent_load(&audio->duck_percent) == 0;
    if (duck_percent_publish(audio->duck_percent_custom, audio->duck_percent) < 0)
        le_log_warn("audiod: duck percent could not be published");
    owner_tone_load(audio->eq_halves, audio->eq_preset);
    audio->boost_db = owner_boost_load();
    if (owner_tone_publish(audio->eq_halves) < 0)
        le_log_warn("audiod: tone could not be published");
    if (owner_boost_publish(audio->boost_db) < 0)
        le_log_warn("audiod: speaker boost could not be published");
    if (!le_eq_is_flat(audio->eq_halves))
        owner_tone_log(audio->eq_halves, audio->eq_preset);
    if (audio->boost_db)
        le_log_info("audiod: speaker boost %d dB", audio->boost_db);
    audio->do_not_disturb = flag_file_load(LE_DND_PATH);
    (void)snprintf(audio->system_audio_bus, sizeof(audio->system_audio_bus),
                   "%s", LE_SYSTEM_AUDIO_BUS);
    (void)snprintf(audio->ctl_path, sizeof(audio->ctl_path),
                   "/dev/snd/controlC%d", card);
    (void)snprintf(audio->pcm_path, sizeof(audio->pcm_path),
                   "/dev/snd/pcmC%dD23p", card);

    audio->ctl_fd = open(audio->ctl_path, O_RDWR | O_CLOEXEC);
    if (audio->ctl_fd < 0)
        audio->ctl_fd = open(audio->ctl_path, O_RDONLY | O_CLOEXEC);
    if (audio->ctl_fd < 0)
        return;

    memset(&card_info, 0, sizeof(card_info));
    if (ioctl(audio->ctl_fd, SNDRV_CTL_IOCTL_CARD_INFO, &card_info) < 0)
        return;
    audio->have_card_info = 1;
    (void)enumerate_controls(audio);
    refresh_state(audio);
    audio->amplifier_on = 0;
    /* Select without publishing: a pending AirPlay tombstone must be loaded
     * and restored before stale persisted config can reach the DSP. */
    apply_persisted_levels(audio);
    audio->volume_publish_pending = 1;
    audio->output_available = 0;
}

/* Reads an "on"/"off" flag file.  Anything unreadable or unknown is off. */
static int flag_file_load(const char *path)
{
    char text[8];
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    ssize_t n;

    if (fd < 0)
        return 0;
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    text[n] = '\0';
    return strcmp(text, "on\n") == 0 || strcmp(text, "on") == 0;
}

static int volume_leveling_load(void)
{
    return flag_file_load(LE_VOLUME_LEVELING_PATH);
}

/* Drive the engine's RAM flag.  Returns 0 when the flag matches. */
static int volume_leveling_apply(int enabled)
{
    if (enabled)
        return unlink(LE_AVL_DISABLED_PATH) == 0 || errno == ENOENT ? 0 : -1;
    /* At boot audiod can start before /run/libreecho-audio exists; create it
     * like the master-volume publisher does instead of silently leaving the
     * engine leveling while the owner's choice says off. */
    if (ensure_socket_parent(LE_AVL_DISABLED_PATH) < 0)
        return -1;
    {
        int fd = open(LE_AVL_DISABLED_PATH,
                      O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
        if (fd < 0)
            return -1;
        close(fd);
    }
    return 0;
}

/* Atomic, fsynced 0600 write of an owner's on/off choice. */
static int flag_file_save(const char *path, int enabled)
{
    char temp[160];
    const char *text = enabled ? "on\n" : "off\n";
    size_t length = strlen(text);
    int fd;

    if (snprintf(temp, sizeof(temp), "%s.tmp.XXXXXX", path) >=
        (int)sizeof(temp))
        return -1;
    fd = mkstemp(temp);
    if (fd < 0)
        return -1;
    if (fchmod(fd, 0600) < 0 || write(fd, text, length) != (ssize_t)length ||
        fsync(fd) < 0) {
        close(fd);
        unlink(temp);
        return -1;
    }
    if (close(fd) < 0 || rename(temp, path) < 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

/* Parse a strict decimal 0..100 with an optional single trailing newline. */
static int parse_level_text(const char *text, int *value)
{
    char *end;
    long parsed;

    errno = 0;
    parsed = strtol(text, &end, 10);
    if (errno || end == text || text[0] < '0' || text[0] > '9' ||
        (*end != '\0' && strcmp(end, "\n") != 0) || parsed < 0 || parsed > 100)
        return -1;
    *value = (int)parsed;
    return 0;
}

/* 0 with *volume set when the owner chose a reply level; -1 to follow. */
static int reply_volume_load(int *volume)
{
    char text[8];
    int fd = open(LE_REPLY_VOLUME_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    text[n] = '\0';
    return parse_level_text(text, volume);
}

/* Atomic, fsynced 0600 write of the owner's choice; follow removes it. */
static int reply_volume_save(int custom, int volume)
{
    char temp[sizeof(LE_REPLY_VOLUME_PATH) + 16], text[8];
    int fd, length;

    if (!custom)
        return unlink(LE_REPLY_VOLUME_PATH) == 0 || errno == ENOENT ? 0 : -1;
    length = snprintf(text, sizeof(text), "%d\n", volume);
    if (snprintf(temp, sizeof(temp), "%s.tmp.XXXXXX", LE_REPLY_VOLUME_PATH) >=
        (int)sizeof(temp))
        return -1;
    fd = mkstemp(temp);
    if (fd < 0)
        return -1;
    if (fchmod(fd, 0600) < 0 || write(fd, text, (size_t)length) != length ||
        fsync(fd) < 0) {
        close(fd);
        unlink(temp);
        return -1;
    }
    if (close(fd) < 0 || rename(temp, LE_REPLY_VOLUME_PATH) < 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

/* Drive the engine's runtime file.  Returns 0 when it matches the choice. */
static int reply_volume_publish(int custom, int volume)
{
    char temp[sizeof(LE_REPLY_VOLUME_RUNTIME_PATH) + 16], text[8];
    int fd, length;

    if (!custom)
        return unlink(LE_REPLY_VOLUME_RUNTIME_PATH) == 0 || errno == ENOENT ? 0 : -1;
    if (ensure_volume_directory() < 0)
        return -1;
    length = snprintf(text, sizeof(text), "%d\n", volume);
    if (snprintf(temp, sizeof(temp), "%s.tmp.XXXXXX", LE_REPLY_VOLUME_RUNTIME_PATH) >=
        (int)sizeof(temp))
        return -1;
    fd = mkstemp(temp);
    if (fd < 0)
        return -1;
    if (fchmod(fd, 0640) < 0 || write(fd, text, (size_t)length) != length) {
        close(fd);
        unlink(temp);
        return -1;
    }
    if (close(fd) < 0 || rename(temp, LE_REPLY_VOLUME_RUNTIME_PATH) < 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

static int duck_percent_load(int *percent)
{
    char text[8];
    int fd = open(LE_DUCK_PERCENT_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    text[n] = '\0';
    return parse_level_text(text, percent);
}

/* Atomic, fsynced 0600 write of the owner's choice; engine default removes it. */
static int duck_percent_save(int custom, int percent)
{
    char text[8];

    if (!custom)
        return owner_file_remove(LE_DUCK_PERCENT_PATH);
    snprintf(text, sizeof(text), "%d\n", percent);
    return owner_file_write(LE_DUCK_PERCENT_PATH, text, 0600, 1);
}

/* Drive the engine's runtime file.  Returns 0 when it matches the choice. */
static int duck_percent_publish(int custom, int percent)
{
    char text[8];

    if (!custom)
        return owner_file_remove(LE_DUCK_PERCENT_RUNTIME_PATH);
    if (ensure_volume_directory() < 0)
        return -1;
    snprintf(text, sizeof(text), "%d\n", percent);
    return owner_file_write(LE_DUCK_PERCENT_RUNTIME_PATH, text, 0640, 0);
}

/* Write text to path atomically (temp in the same directory, then rename).
 * Persistent choices are fsynced 0600; runtime files are 0640 like
 * reply.volume.  Returns 0 or -1. */
static int owner_file_write(const char *path, const char *text, mode_t mode, int durable)
{
    char temp[PATH_MAX];
    size_t length = strlen(text);
    int fd;

    if (snprintf(temp, sizeof(temp), "%s.tmp.XXXXXX", path) >= (int)sizeof(temp))
        return -1;
    fd = mkstemp(temp);
    if (fd < 0)
        return -1;
    if (fchmod(fd, mode) < 0 || write(fd, text, length) != (ssize_t)length ||
        (durable && fsync(fd) < 0)) {
        close(fd);
        unlink(temp);
        return -1;
    }
    if (close(fd) < 0 || rename(temp, path) < 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

static int owner_file_remove(const char *path)
{
    return unlink(path) == 0 || errno == ENOENT ? 0 : -1;
}

/* Bounded read of a small file: length, or -1 when absent/unreadable/too big. */
static int owner_file_read(const char *path, char *text, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, text, size - 1);
    if (n >= 0 && (size_t)n == size - 1) {
        char extra;
        if (read(fd, &extra, 1) != 0)
            n = -1;
    }
    close(fd);
    if (n < 0)
        return -1;
    text[n] = '\0';
    return (int)n;
}

/* Strict parse of the persisted tone file: preset=<known name> and the four
 * schema 2 band lines, each exactly once, nothing else.  0 or -1. */
static int owner_tone_parse(char *text, int halves[LE_EQ_BANDS], char preset[LE_EQ_PRESET_MAX])
{
    static const char *const keys[LE_EQ_BANDS] = { "bass_db", "low_mid_db", "high_mid_db", "treble_db" };
    int seen_schema = 0, seen_preset = 0, seen[LE_EQ_BANDS] = { 0 }, values[LE_EQ_BANDS] = { 0 }, k;
    char name[LE_EQ_PRESET_MAX] = "";
    char *line = text;
    const char *canonical;

    while (*line) {
        char *end = strchr(line, '\n'), *value;
        if (!end)
            return -1;   /* every line, the last included, ends in a newline */
        *end = '\0';
        value = strchr(line, '=');
        if (!value)
            return -1;
        *value++ = '\0';
        if (!strcmp(line, "schema")) {
            if (seen_schema++ || strcmp(value, "2"))
                return -1;
        } else if (!strcmp(line, "preset")) {
            if (seen_preset++ || strlen(value) >= sizeof(name) || le_eq_preset_index(value) < 0)
                return -1;
            snprintf(name, sizeof(name), "%s", value);
        } else {
            for (k = 0; k < LE_EQ_BANDS && strcmp(line, keys[k]); ++k)
                ;
            if (k == LE_EQ_BANDS || seen[k]++ || !*value ||
                le_eq_parse_halves(value, strlen(value), &values[k]) != strlen(value))
                return -1;
        }
        line = end + 1;
    }
    if (!seen_schema || !seen_preset)
        return -1;
    for (k = 0; k < LE_EQ_BANDS; ++k)
        if (!seen[k])
            return -1;
    canonical = le_eq_canonical_preset(name, values);
    if (!canonical)
        return -1;
    memcpy(halves, values, sizeof(values));
    snprintf(preset, LE_EQ_PRESET_MAX, "%s", canonical);
    return 0;
}

/* The persisted equaliser; flat when absent or not exactly valid. */
static void owner_tone_load(int halves[LE_EQ_BANDS], char preset[LE_EQ_PRESET_MAX])
{
    char text[OWNER_FILE_MAX];

    if (owner_file_read(LE_TONE_PATH, text, sizeof(text)) <= 0 ||
        owner_tone_parse(text, halves, preset) < 0) {
        memset(halves, 0, sizeof(int) * LE_EQ_BANDS);
        snprintf(preset, LE_EQ_PRESET_MAX, "flat");
    }
}

/* The persisted boost in dB; 0 when absent or not exactly 0, 3 or 6. */
static int owner_boost_load(void)
{
    char text[8];
    int n = owner_file_read(LE_BOOST_PATH, text, sizeof(text));

    if (n == 2 && text[1] == '\n')
        text[1] = '\0', n = 1;
    if (n != 1 || (text[0] != '0' && text[0] != '3' && text[0] != '6'))
        return 0;
    return text[0] - '0';
}

/* Persist the equaliser choice (removed while flat). */
static int owner_tone_save(const int halves[LE_EQ_BANDS], const char *preset)
{
    char body[OWNER_FILE_MAX], text[OWNER_FILE_MAX];

    if (le_eq_is_flat(halves))
        return owner_file_remove(LE_TONE_PATH);
    if (le_eq_tone_conf(body, sizeof(body), halves) < 0 ||
        snprintf(text, sizeof(text), "preset=%s\n%s", preset, body) >= (int)sizeof(text))
        return -1;
    return owner_file_write(LE_TONE_PATH, text, 0600, 1);
}

static int owner_boost_save(int db)
{
    char text[8];

    if (!db)
        return owner_file_remove(LE_BOOST_PATH);
    snprintf(text, sizeof(text), "%d\n", db);
    return owner_file_write(LE_BOOST_PATH, text, 0600, 1);
}

/* Drive the engine's tone.conf: absent while flat.  0 when it matches. */
static int owner_tone_publish(const int halves[LE_EQ_BANDS])
{
    char text[OWNER_FILE_MAX];

    if (le_eq_is_flat(halves))
        return owner_file_remove(LE_TONE_RUNTIME_PATH);
    if (ensure_volume_directory() < 0 || le_eq_tone_conf(text, sizeof(text), halves) < 0)
        return -1;
    return owner_file_write(LE_TONE_RUNTIME_PATH, text, 0640, 0);
}

/* Drive the engine's boost.conf: absent at 0 dB.  0 when it matches. */
static int owner_boost_publish(int db)
{
    char text[OWNER_FILE_MAX];

    if (!db)
        return owner_file_remove(LE_BOOST_RUNTIME_PATH);
    if (ensure_volume_directory() < 0 || le_boost_conf(text, sizeof(text), db) < 0)
        return -1;
    return owner_file_write(LE_BOOST_RUNTIME_PATH, text, 0640, 0);
}

static void owner_tone_log(const int halves[LE_EQ_BANDS], const char *preset)
{
    char v[LE_EQ_BANDS][12];
    int i;

    if (le_eq_is_flat(halves)) {
        le_log_info("audiod: tone flat");
        return;
    }
    for (i = 0; i < LE_EQ_BANDS; i++)
        (void)le_eq_format_db(v[i], sizeof(v[i]), halves[i], 0);
    le_log_info("audiod: tone bass %s low_mid %s high_mid %s treble %s (%s)",
                v[0], v[1], v[2], v[3], preset);
}

static int volume_leveling_save(int enabled)
{
    return flag_file_save(LE_VOLUME_LEVELING_PATH, enabled);
}

static void stop_noise(struct audio_hw *audio);

static void audio_destroy(struct audio_hw *audio)
{
    stop_noise(audio);
    if (audio->ctl_fd >= 0)
        close(audio->ctl_fd);
    audio->ctl_fd = -1;
}

static void generate_tone(unsigned char *buffer, size_t frames,
                          double *sine, double *cosine)
{
    size_t i;
    const double step_sine = 0.0575640269595673; /* sin(2*pi*440/48000) */
    const double step_cosine = 0.9980267284282716; /* cos(2*pi*440/48000) */
    int16_t *samples = (int16_t *)buffer;

    for (i = 0; i < frames; ++i) {
        int16_t sample = (int16_t)(*sine * 12000.0);
        samples[i * 2] = sample;
        samples[i * 2 + 1] = sample;
        {
            double next_sine = *sine * step_cosine + *cosine * step_sine;
            double next_cosine = *cosine * step_cosine - *sine * step_sine;
            *sine = next_sine;
            *cosine = next_cosine;
        }
    }
}

static int write_tone_fd(int fd)
{
    unsigned char buffer[LE_TONE_CHUNK_FRAMES * LE_TONE_CHANNELS * sizeof(int16_t)];
    double sine = 0.0;
    double cosine = 1.0;
    int chunks = (LE_PCM_RATE * LE_TONE_SECONDS) / LE_TONE_CHUNK_FRAMES;
    int remainder = (LE_PCM_RATE * LE_TONE_SECONDS) % LE_TONE_CHUNK_FRAMES;
    int chunk;

    for (chunk = 0; chunk < chunks + (remainder != 0); ++chunk) {
        size_t frames = chunk < chunks ? LE_TONE_CHUNK_FRAMES : (size_t)remainder;
        size_t bytes = frames * LE_TONE_CHANNELS * sizeof(int16_t);
        size_t sent = 0;
        if (frames == 0)
            break;
        generate_tone(buffer, frames, &sine, &cosine);
        while (sent < bytes) {
            ssize_t n = write(fd, buffer + sent, bytes - sent);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd = { fd, POLLOUT, 0 };
                int rc;

                do {
                    rc = poll(&pfd, 1, 1000);
                } while (rc < 0 && errno == EINTR);
                if (rc > 0)
                    continue;
                /* A full timeout means the shared playback engine is no
                 * longer draining the bus.  Fail the request instead of
                 * leaving a child writer blocked forever. */
                if (rc == 0) {
                    errno = ETIMEDOUT;
                    return -1;
                }
            }
            if (n <= 0)
                return -1;
            sent += (size_t)n;
        }
    }
    return 0;
}

static int write_chirp_fd(int fd, double first_hz, double second_hz,
                          unsigned int ms, double amplitude)
{
    unsigned char buffer[LE_TONE_CHUNK_FRAMES * LE_TONE_CHANNELS *
                         sizeof(int16_t)];
    size_t total = (size_t)LE_PCM_RATE * ms / 1000U;
    size_t done = 0;
    double phase = 0.0;

    while (done < total) {
        size_t frames = total - done < LE_TONE_CHUNK_FRAMES
                      ? total - done : LE_TONE_CHUNK_FRAMES;
        int16_t *samples = (int16_t *)buffer;
        size_t bytes = frames * LE_TONE_CHANNELS * sizeof(int16_t);
        size_t sent = 0;
        size_t i;

        for (i = 0; i < frames; ++i) {
            size_t index = done + i;
            /* Second half steps up a fifth, which reads as a question
               being acknowledged rather than an error. */
            double hz = index * 2U < total ? first_hz : second_hz;
            /* Ramp both ends so the bus does not get a click, which is
               louder and more startling than the tone itself. */
            double ramp = 1.0;
            size_t edge = total / 8U ? total / 8U : 1U;
            int16_t value;

            if (index < edge)
                ramp = (double)index / (double)edge;
            else if (index + edge > total)
                ramp = (double)(total - index) / (double)edge;
            value = (int16_t)(sin(phase) * amplitude * ramp);
            phase += 2.0 * 3.14159265358979323846 * hz /
                     (double)LE_PCM_RATE;
            if (phase >= 2.0 * 3.14159265358979323846)
                phase -= 2.0 * 3.14159265358979323846;
            samples[i * 2] = value;
            samples[i * 2 + 1] = value;
        }
        while (sent < bytes) {
            ssize_t n = write(fd, buffer + sent, bytes - sent);

            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd = { fd, POLLOUT, 0 };
                int rc;

                do {
                    rc = poll(&pfd, 1, 200);
                } while (rc < 0 && errno == EINTR);
                if (rc > 0)
                    continue;
            }
            if (n <= 0)
                return -1;
            sent += (size_t)n;
        }
        done += frames;
    }
    return 0;
}

/*
 * Sleep-source writer.  The generator is deterministic and pure; this is the
 * only place that touches the media bus, and it keeps the same EAGAIN/poll
 * contract as the other generators so a stalled reader cannot spin.
 * g_sleep_stop is raised by SIGTERM -- the stop signal from stop_noise -- and
 * asks the generator for a bounded, click-free ramp instead of cutting the
 * stream off mid-sample.
 */
static void sleep_stop_signal(int signum)
{
    (void)signum;
    g_sleep_stop = 1;
}

static int write_sleep_fd(int fd, const struct le_sleep_gen *config)
{
    int16_t buffer[LE_TONE_CHUNK_FRAMES * LE_SLEEP_CHANNELS];
    struct le_sleep_gen gen = *config;

    if (!le_sleep_gen_active(&gen))
        return 0;
    for (;;) {
        size_t frames, bytes, sent = 0;

        if (g_sleep_stop)
            le_sleep_gen_request_stop(&gen);
        frames = le_sleep_gen_fill(&gen, buffer, LE_TONE_CHUNK_FRAMES);
        if (!frames)
            return 0;
        bytes = frames * LE_SLEEP_CHANNELS * sizeof(int16_t);
        while (sent < bytes) {
            ssize_t n = write(fd, (unsigned char *)buffer + sent,
                              bytes - sent);

            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd = { fd, POLLOUT, 0 };
                int rc;

                do {
                    rc = poll(&pfd, 1, 1000);
                } while (rc < 0 && errno == EINTR && !g_sleep_stop);
                if (g_sleep_stop)
                    return 0;     /* the bus is not draining; stop now */
                if (rc > 0)
                    continue;
                if (rc == 0)
                    continue;
            }
            /* A closed reader means playback moved on; stop quietly. */
            if (n <= 0)
                return 0;
            sent += (size_t)n;
        }
    }
}

static time_t monotonic_seconds(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;
    return now.tv_sec;
}

static long long monotonic_millis(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/*
 * May a cue start now?
 *
 * Two independent bounds, both enforced here so no caller can bypass them:
 * a writer already playing must finish first (at most one cue writer exists
 * at any moment), and the previous cue must be at least
 * LE_CUE_MIN_INTERVAL_MS old.  A refused request is dropped, never queued:
 * queueing a burst would just move the run of chirps to the end of the
 * window instead of removing it.
 */
static int cue_may_start(struct audio_hw *audio, long long now_ms)
{
    if (audio->cue_pid > 0) {
        pid_t done = waitpid(audio->cue_pid, NULL, WNOHANG);

        if (done == audio->cue_pid || (done < 0 && errno == ECHILD))
            audio->cue_pid = 0;
        else
            return 0;
    }
    if (audio->cue_started_ms != 0 &&
        now_ms - audio->cue_started_ms < LE_CUE_MIN_INTERVAL_MS)
        return 0;
    return 1;
}

/*
 * A timed generator exits on its own when the sleep timer runs out.  Nothing
 * The generic reaper also handles this child, so it must clear the tracked
 * state when it collects this particular PID.  The explicit reap below is
 * still needed before a stop or status transition that must synchronise the
 * state immediately.
 */
static void reap_noise(struct audio_hw *audio)
{
    pid_t done;

    if (audio->noise_pid <= 0)
        return;
    do {
        done = waitpid(audio->noise_pid, NULL, WNOHANG);
    } while (done < 0 && errno == EINTR);
    if (done == audio->noise_pid || (done < 0 && errno == ECHILD)) {
        clear_noise_state(audio);
    }
}

static void stop_noise(struct audio_hw *audio)
{
    pid_t pid;
    pid_t waited;

    reap_noise(audio);
    pid = audio->noise_pid;
    if (pid > 0) {
        if (kill(pid, SIGTERM) < 0 && errno != ESRCH)
            le_log_warn("audiod: unable to stop noise child: %s", strerror(errno));
        do {
            waited = waitpid(pid, NULL, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0 && errno != ECHILD)
            le_log_warn("audiod: unable to reap noise child: %s", strerror(errno));
        clear_noise_state(audio);
    } else {
        clear_noise_state(audio);
    }
}

static void configure_noise_child(void)
{
#if defined(__linux__) && defined(PR_SET_PDEATHSIG)
    pid_t parent = getppid();

    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent)
        _exit(1);
#endif
    /* SIGTERM is the explicit stop: it asks for the bounded fade below, not
       an immediate exit, so the stream never ends on a step. */
    g_sleep_stop = 0;
    signal(SIGTERM, sleep_stop_signal);
}

/*
 * Start one sleep source.  `source`/`bed`/`tempo` come from the validated
 * command handler; seconds == 0 means "until stopped" and fade_seconds is the
 * pre-timer fade, already bounded to the timer by the caller.  The generator
 * owns level clamping and the output cap.
 */
static int start_noise(struct audio_hw *audio, int source, int bed, int tempo,
                       int level, long seconds, long fade_seconds)
{
    struct le_sleep_gen config;
    int fd;
    pid_t pid;

    if (!audio->output_available ||
        access(LE_MEDIA_AUDIO_BUS, F_OK) < 0)
        return -1;
    if (le_sleep_gen_init(&config, source, bed, tempo, level, seconds,
                          fade_seconds, 0x1234567u) < 0)
        return -1;                        /* no source: nothing to play */
    /* Replace rather than layer: two generators on one bus is noise in the
       unhelpful sense.  stop_noise reaps the previous child. */
    stop_noise(audio);
    fd = open(LE_MEDIA_AUDIO_BUS, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(fd);
        return -1;
    }
    if (pid == 0) {
        int result;

        configure_noise_child();
        result = write_sleep_fd(fd, &config);
        close(fd);
        _exit(result == 0 ? 0 : 1);
    }
    close(fd);
    audio->noise_pid = pid;
    audio->noise_source = source;
    audio->noise_bed = bed;
    audio->noise_tempo = config.tempo_bpm;
    audio->noise_seconds = seconds;
    audio->noise_fade_seconds = config.fade_out_frames / LE_SLEEP_RATE;
    audio->noise_level = config.level;
    audio->noise_started = monotonic_seconds();
    return 0;
}

#ifndef LE_SOUND_DIR
#define LE_SOUND_DIR "/usr/local/share/libreecho/sounds"
#endif

/*
 * Play a bundled sound. The files are raw mono S16LE at the bus rate, so this
 * is a copy with each sample doubled into both channels -- no decoder, no
 * format negotiation, nothing to go wrong in an image that has to boot.
 *
 * The name is restricted to a plain filename under the sound directory: this
 * is reachable from the adapter socket, and a caller must not be able to walk
 * out of it and stream an arbitrary file to the speaker.
 */
static int sample_name_ok(const char *name)
{
    size_t i;

    if (!name || !name[0] || strlen(name) > 48)
        return 0;
    for (i = 0; name[i]; i++) {
        if ((name[i] >= 'a' && name[i] <= 'z') ||
            (name[i] >= '0' && name[i] <= '9') ||
            name[i] == '-' || name[i] == '_')
            continue;
        return 0;
    }
    return 1;
}

static int sample_open_fd(const char *name)
{
    char path[224];
    struct stat status;
    int fd;
    int length;

    length = snprintf(path, sizeof(path), "%s/%s.raw", LE_SOUND_DIR, name);
    if (length < 0 || (size_t)length >= sizeof(path))
        return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_size <= 0 ||
        (status.st_size % (off_t)sizeof(int16_t)) != 0) {
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

static void sample_stop_signal(int signum)
{
    (void)signum;
    g_sample_stop = 1;
}

/*
 * How long a sample writer waits for the bus to take more audio. The playback
 * engine holds the bus while it wakes the output from idle (measured 1.44 s on
 * radar), so anything longer than the 64 KiB pipe would otherwise be cut off
 * there. Waits are sliced so a stop request is seen within one slice.
 */
#define LE_SAMPLE_STALL_BUDGET_MS 3000
#define LE_SAMPLE_POLL_MS 50

static int write_sample_fd(int fd, int sample_fd)
{
    unsigned char out[LE_TONE_CHUNK_FRAMES * LE_TONE_CHANNELS * sizeof(int16_t)];
    int16_t in[LE_TONE_CHUNK_FRAMES];
    FILE *file = fdopen(sample_fd, "rb");
    size_t frames;
    unsigned int stalled_ms = 0;
    int last = 0;

    if (!file) {
        close(sample_fd);
        return -1;
    }
    while (!last &&
           (frames = fread(in, sizeof(int16_t), LE_TONE_CHUNK_FRAMES, file)) > 0) {
        int16_t *samples = (int16_t *)out;
        size_t bytes = frames * LE_TONE_CHANNELS * sizeof(int16_t);
        size_t sent = 0;
        size_t i;

        /* A stop request fades the current chunk (about 21 ms) to silence
           and ends there, so an owner's long ring stops on a whole frame and
           without a click when the timer is dismissed. */
        last = g_sample_stop != 0;
        for (i = 0; i < frames; i++) {
            int16_t value = in[i];

            if (last)
                value = (int16_t)((long)value * (long)(frames - i) /
                                  (long)frames);
            samples[i * 2] = value;
            samples[i * 2 + 1] = value;
        }
        while (sent < bytes) {
            ssize_t n = write(fd, out + sent, bytes - sent);

            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd = { fd, POLLOUT, 0 };
                int rc;

                /* Stopped while the bus is full: nothing more can be
                   faded in, so end here rather than wait for room. */
                if (g_sample_stop) {
                    fclose(file);
                    return 0;
                }
                rc = poll(&pfd, 1, LE_SAMPLE_POLL_MS);
                if (rc < 0 && errno == EINTR)
                    continue;
                if (rc == 0 && (stalled_ms += LE_SAMPLE_POLL_MS) < LE_SAMPLE_STALL_BUDGET_MS)
                    continue;
                if (rc <= 0) {
                    fclose(file);
                    return -1;
                }
                continue;
            }
            if (n <= 0) {
                fclose(file);
                return -1;
            }
            stalled_ms = 0;
            sent += (size_t)n;
        }
    }
    if (ferror(file)) {
        fclose(file);
        return -1;
    }
    fclose(file);
    return 0;
}

/* Do-not-disturb gate for chimes and samples.  Priority sounds (alarms) pass. */
#define DND_SUPPRESSED_JSON "{\"playing\":false,\"suppressed\":true}"
static int dnd_suppresses(const struct audio_hw *audio, int priority)
{
    return audio->do_not_disturb && !priority;
}

/* Nonzero while an earlier sample child is still writing. */
static int sample_busy(struct audio_hw *audio)
{
    if (audio->sample_pid > 0) {
        pid_t done = waitpid(audio->sample_pid, NULL, WNOHANG);
        if (done == 0 || (done < 0 && errno != ECHILD))
            return 1;
        audio->sample_pid = 0;
    }
    return 0;
}

/* Takes ownership of sample_fd whatever the outcome. */
static int spawn_sample_writer(struct audio_hw *audio, int sample_fd, int event)
{
    int fd;
    pid_t pid;

    if (!audio->output_available || access(audio->system_audio_bus, F_OK) < 0 ||
        sample_busy(audio)) {
        close(sample_fd);
        return -1;
    }
    fd = open(audio->system_audio_bus, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        close(sample_fd);
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(sample_fd);
        close(fd);
        return -1;
    }
    if (pid == 0) {
        int result;

        g_sample_stop = 0;
        signal(SIGTERM, sample_stop_signal);
        result = write_sample_fd(fd, sample_fd);
        close(fd);
        _exit(result < 0 ? 1 : 0);
    }
    audio->sample_pid = pid;
    audio->sample_event = event;
    close(sample_fd);
    close(fd);
    return 0;
}

static int start_sample(struct audio_hw *audio, const char *name)
{
    int sample_fd;

    if (!audio->output_available || access(audio->system_audio_bus, F_OK) < 0 ||
        sample_busy(audio))
        return -1;
    sample_fd = sample_open_fd(name);
    if (sample_fd < 0)
        return -1;
    return spawn_sample_writer(audio, sample_fd, -1);
}

/*
 * The owner's sound for an event (#410). Only the selected file is played,
 * unless `preview` asks for the kept one too so the owner can hear a sound
 * before switching to it. The size is re-checked here rather than trusted
 * from the uploader: this is the process that streams it to the speaker.
 */
static int event_sound_open_fd(int index, int preview)
{
    static const char *suffixes[] = { ".raw", ".raw.saved" };
    char path[320];
    struct stat status;
    unsigned long limit = le_event_sound_max_bytes(index);
    int i;

    if (limit == 0)
        return -1;
    for (i = 0; i < (preview ? 2 : 1); ++i) {
        int length = snprintf(path, sizeof(path), "%s/" LE_EVENT_SOUND_PREFIX "%s%s",
                              le_event_sound_dir(),
                              le_event_sound_slots[index].id, suffixes[i]);
        int fd;

        if (length < 0 || (size_t)length >= sizeof(path))
            return -1;
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            continue;
        if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
            status.st_size > 0 &&
            (status.st_size % (off_t)sizeof(int16_t)) == 0 &&
            (unsigned long)status.st_size <= limit)
            return fd;
        close(fd);
    }
    return -1;
}

/* Event sound outcomes for callers that keep their own built-in fallback. */
#define LE_EVENT_SOUND_NONE 0
#define LE_EVENT_SOUND_PLAYING 1
#define LE_EVENT_SOUND_BUSY 2
#define LE_EVENT_SOUND_FAILED 3

static int play_event_sound(struct audio_hw *audio, int index, int preview)
{
    int fd = event_sound_open_fd(index, preview);

    if (fd < 0)
        return LE_EVENT_SOUND_NONE;
    if (sample_busy(audio)) {
        close(fd);
        return LE_EVENT_SOUND_BUSY;
    }
    if (spawn_sample_writer(audio, fd, index) < 0)
        return LE_EVENT_SOUND_FAILED;
    return LE_EVENT_SOUND_PLAYING;
}

static int stop_event_sound(struct audio_hw *audio, int index)
{
    if (sample_busy(audio) && audio->sample_event == index &&
        audio->sample_pid > 0) {
        if (kill(audio->sample_pid, SIGTERM) < 0 && errno != ESRCH)
            return -1;
        return 1;
    }
    return 0;
}

/*
 * Returns 0 when a writer was started, LE_CUE_THROTTLED when the gate
 * refused the request (nothing forked), and -1 on error.
 */
static int start_cue(struct audio_hw *audio, double first_hz,
                     double second_hz, unsigned int ms, double amplitude)
{
    long long now_ms;
    unsigned long since_ms = 0;
    int fd;
    pid_t pid;

    if (access(audio->system_audio_bus, F_OK) < 0)
        return -1;
    now_ms = monotonic_millis();
    if (!cue_may_start(audio, now_ms)) {
        if (audio->cue_started_ms != 0 && now_ms > audio->cue_started_ms)
            since_ms = (unsigned long)(now_ms - audio->cue_started_ms);
        ++audio->cue_throttled;
        le_log_debug("audiod: cue dropped (%lums since the last one, %lu "
                     "dropped in this window)",
                     since_ms, audio->cue_throttled);
        return LE_CUE_THROTTLED;
    }
    fd = open(audio->system_audio_bus, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(fd);
        return -1;
    }
    if (pid == 0) {
        int result = write_chirp_fd(fd, first_hz, second_hz, ms, amplitude);
        close(fd);
        _exit(result == 0 ? 0 : 1);
    }
    audio->cue_pid = pid;
    audio->cue_started_ms = now_ms;
    if (audio->cue_throttled > 0)
        le_log_info("audiod: cue played after dropping %lu request(s)",
                    audio->cue_throttled);
    audio->cue_throttled = 0;
    close(fd);
    return 0;
}

static int start_test_tone(const struct audio_hw *audio)
{
    int fd;
    pid_t pid;

    if (!audio->output_available ||
        access(LE_SYSTEM_AUDIO_BUS, F_OK) < 0)
        return -1;
    fd = open(LE_SYSTEM_AUDIO_BUS, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(fd);
        return -1;
    }
    if (pid == 0) {
        int result = write_tone_fd(fd);
        close(fd);
        _exit(result == 0 ? 0 : 1);
    }
    close(fd);
    return 0;
}

static const char *noise_source_name(int source)
{
    if (source == LE_SLEEP_SOURCE_PINK)
        return "pink";
    if (source == LE_SLEEP_SOURCE_BROWN)
        return "brown";
    if (source == LE_SLEEP_SOURCE_HEARTBEAT)
        return "heartbeat";
    return "white";
}

static const char *noise_bed_name(int bed)
{
    if (bed == LE_SLEEP_BED_PINK)
        return "pink";
    if (bed == LE_SLEEP_BED_BROWN)
        return "brown";
    return "none";
}

/*
 * Seconds left on the sleep timer, or -1 when the generator is running
 * untimed.  Clamped at zero so a child that has finished writing but has not
 * been reaped yet cannot report a negative remainder.
 */
static long noise_remaining(const struct audio_hw *audio)
{
    time_t elapsed;

    if (audio->noise_pid <= 0 || audio->noise_seconds <= 0)
        return -1;
    elapsed = monotonic_seconds() - audio->noise_started;
    if (elapsed < 0 || elapsed >= audio->noise_seconds)
        return 0;
    return (long)(audio->noise_seconds - elapsed);
}

static int queue_output(struct client *client, const char *message, size_t length)
{
    size_t pending = client->output_used - client->output_sent;
    if (length > sizeof(client->output) - pending)
        return -1;
    if (client->output_sent != 0 && pending != 0)
        memmove(client->output, client->output + client->output_sent, pending);
    client->output_sent = 0;
    memcpy(client->output + pending, message, length);
    client->output_used = pending + length;
    return 0;
}

/* Match the controller's canonical stat-based session identity, not a
 * snapshot that can disappear after stop or an audiod restart. */
static int airplay_current_marker_session(const char *session)
{
    struct stat marker;
    char identity[96];
    int n;
    if (stat(LE_AIRPLAY_ACTIVE_PATH, &marker) < 0 || !S_ISREG(marker.st_mode)) return 0;
    n = snprintf(identity, sizeof(identity), "%llu:%llu:%lld:%ld",
                 (unsigned long long)marker.st_dev, (unsigned long long)marker.st_ino,
                 (long long)marker.st_ctim.tv_sec, marker.st_ctim.tv_nsec);
    return n > 0 && n < (int)sizeof(identity) && !strcmp(identity, session);
}

static int airplay_session_time(const char *session, long long *sec, long *nsec)
{
    char canonical[96], *end;
    const char *original = session;
    unsigned long long dev, ino;
    long long timestamp;
    long fraction;
    size_t j;

    for (j = 0; session[j]; ++j)
        if (!((session[j] >= '0' && session[j] <= '9') || session[j] == ':')) return -1;
    if (!session[0]) return -1;
    errno = 0;
    dev = strtoull(session, &end, 10);
    if (errno || end == session || *end != ':') return -1;
    session = end + 1;
    errno = 0;
    ino = strtoull(session, &end, 10);
    if (errno || end == session || *end != ':') return -1;
    session = end + 1;
    errno = 0;
    timestamp = strtoll(session, &end, 10);
    if (errno || end == session || *end != ':' || timestamp < 0) return -1;
    session = end + 1;
    errno = 0;
    fraction = strtol(session, &end, 10);
    if (errno || end == session || *end || fraction < 0 || fraction >= 1000000000L) return -1;
    if (snprintf(canonical, sizeof(canonical), "%llu:%llu:%lld:%ld",
                 dev, ino, timestamp, fraction) >= (int)sizeof(canonical) ||
        strcmp(canonical, original)) return -1;
    *sec = timestamp;
    *nsec = fraction;
    return 0;
}

#ifndef LE_AIRPLAY_RESTORE_PATH
#define LE_AIRPLAY_RESTORE_PATH "/run/libreecho-audio/airplay.restore"
#endif
#ifndef LE_AIRPLAY_MASTER_ACK_PATH
#define LE_AIRPLAY_MASTER_ACK_PATH "/run/libreecho-audio/airplay.master"
#endif

/* A single atomic runtime record survives either daemon restarting, but not a
 * boot. It is written BEFORE a sender mixer change so a lost process cannot
 * strand the codec at sender mute without the owner's restoration target. */
static int airplay_record_save(const char *record, int n)
{
    char temp[sizeof(LE_AIRPLAY_RESTORE_PATH) + 16];
    int fd;
    if (n <= 0 || n >= 256 ||
        snprintf(temp, sizeof(temp), "%s.tmp.XXXXXX", LE_AIRPLAY_RESTORE_PATH) >= (int)sizeof(temp)) return -1;
    fd = mkstemp(temp);
    if (fd < 0) return -1;
    if (fchmod(fd, 0600) < 0 || write(fd, record, (size_t)n) != n || fsync(fd) < 0) {
        close(fd); unlink(temp); return -1;
    }
    if (close(fd) < 0) { unlink(temp); return -1; }
    if (rename(temp, LE_AIRPLAY_RESTORE_PATH) < 0) { unlink(temp); return -1; }
    return 0;
}

static int airplay_restore_save(const struct audio_hw *audio)
{
    char record[256];
    int n;
    if (!audio->airplay_session[0]) return 0;
    n = snprintf(record, sizeof(record), "1 %s %s %d %d %d\n",
                 audio->airplay_session, audio->airplay_callback,
                 audio->airplay_baseline, audio->airplay_sender_volume,
                 audio->airplay_local_override);
    return airplay_record_save(record, n);
}

/* v2 carries the ended high-water mark. Pending records retain the baseline
 * across a crash before restoration, and refuse every sender write until it
 * can be restored; finalized records retain only the ordering watermark. */
static int airplay_ended_save(const char *session, int baseline, int pending)
{
    char record[256];
    int n = snprintf(record, sizeof(record), "2 %s %d %d\n", session, baseline, pending);
    return airplay_record_save(record, n);
}

static void airplay_set_ended(struct audio_hw *audio, const char *session,
                              long long sec, long nsec, int pending)
{
    snprintf(audio->airplay_newest_session, sizeof(audio->airplay_newest_session), "%s", session);
    audio->airplay_newest_sec = sec;
    audio->airplay_newest_nsec = nsec;
    audio->airplay_newest_ended = 1;
    audio->airplay_restore_pending = pending;
    audio->airplay_controller_missing_since_ms = 0;
    audio->airplay_session[0] = audio->airplay_callback[0] = '\0';
}

static int airplay_finish_restore(struct audio_hw *audio)
{
    if (audio_set_volume(audio, audio->airplay_baseline) < 0) return -1;
    audio->requested_volume = audio->airplay_baseline;
    if (airplay_ended_save(audio->airplay_newest_session, audio->airplay_baseline, 0) < 0)
        return -1;
    audio->airplay_restore_pending = 0;
    return 0;
}

/* Liveness only: is a listener bound to the controller path? A full accept
 * queue (EAGAIN) or a slow handshake means the controller is busy, not gone,
 * and must not revoke media. Only a missing or unbound socket is loss. */
static int airplay_controller_alive(const char *path)
{
    struct sockaddr_un address;
    int fd, rc, error = 0;
    if (strlen(path) >= sizeof(address.sun_path)) return 0;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path) + 1);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return 1; /* local resource failure is not controller loss */
    rc = connect(fd, (struct sockaddr *)&address, sizeof(address));
    if (rc < 0) error = errno;
    close(fd);
    return rc == 0 || error == EAGAIN || error == EWOULDBLOCK ||
           error == EINPROGRESS || error == EINTR;
}

static void airplay_restore_poll(struct audio_hw *audio)
{
    if (audio->airplay_restore_pending) {
        (void)unlink(LE_AIRPLAY_MASTER_ACK_PATH);
        if (airplay_finish_restore(audio) < 0)
            le_log_warn("audiod: AirPlay restoration pending: mixer or snapshot unavailable");
        return;
    }
    if (!audio->airplay_session[0]) return;
    if (airplay_media_active()) {
        long long now;
        if (!audio->airplay_controller_socket[0]) return; /* host fixture */
        if (airplay_controller_alive(audio->airplay_controller_socket)) {
            audio->airplay_controller_missing_since_ms = 0;
            return;
        }
        /* An unbound socket is not yet proof that the stream ended (the
         * controller may be restarting). Revoke admission immediately, but
         * keep the snapshot long enough for a restarted listener to recover. */
        (void)unlink(LE_AIRPLAY_MASTER_ACK_PATH);
        now = monotonic_millis();
        if (now > 0 && (!audio->airplay_controller_missing_since_ms ||
                        now - audio->airplay_controller_missing_since_ms < 1000)) {
            if (!audio->airplay_controller_missing_since_ms)
                audio->airplay_controller_missing_since_ms = now;
            return;
        }
    }
    /* Any orphaned or stopped session must revoke media before restoration. */
    (void)unlink(LE_AIRPLAY_MASTER_ACK_PATH);
    if (airplay_ended_save(audio->airplay_session, audio->airplay_baseline, 1) < 0) {
        le_log_warn("audiod: AirPlay restoration pending: snapshot unavailable");
        return;
    }
    airplay_set_ended(audio, audio->airplay_session,
                      audio->airplay_newest_sec, audio->airplay_newest_nsec, 1);
    if (airplay_finish_restore(audio) < 0)
        le_log_warn("audiod: AirPlay restoration pending: mixer or snapshot unavailable");
}

static void airplay_restore_load(struct audio_hw *audio)
{
    char record[256], session[96], callback[96];
    int fd, version, baseline, sender, override, end = 0;
    long long sec;
    long nsec;
    ssize_t size;
    struct stat st;
    fd = open(LE_AIRPLAY_RESTORE_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size >= (off_t)sizeof(record)) { close(fd); return; }
    size = read(fd, record, sizeof(record) - 1);
    close(fd);
    if (size != st.st_size) return;
    record[size] = '\0';
    if (sscanf(record, "%d", &version) == 1 && version == 2) {
        int pending;
        if (sscanf(record, "%d %95s %d %d%n", &version, session, &baseline,
                   &pending, &end) != 4 || end != size - 1 || record[end] != '\n' ||
            baseline < 0 || baseline > 100 || (pending != 0 && pending != 1) ||
            airplay_session_time(session, &sec, &nsec) < 0) {
            le_log_warn("audiod: invalid AirPlay ended snapshot");
            return;
        }
        audio->airplay_baseline = baseline;
        airplay_set_ended(audio, session, sec, nsec, pending);
        if (pending) airplay_restore_poll(audio);
        return;
    }
    if (sscanf(record, "%d %95s %95s %d %d %d%n", &version, session, callback,
               &baseline, &sender, &override, &end) != 6 ||
        end != size - 1 || record[end] != '\n' || version != 1 ||
        baseline < 0 || baseline > 100 || sender < 0 || sender > 100 ||
        (override != 0 && override != 1) ||
        airplay_session_time(session, &sec, &nsec) < 0 ||
        airplay_session_time(callback, &sec, &nsec) < 0) {
        le_log_warn("audiod: invalid AirPlay restoration snapshot");
        return;
    }
    snprintf(audio->airplay_session, sizeof(audio->airplay_session), "%s", session);
    snprintf(audio->airplay_newest_session, sizeof(audio->airplay_newest_session), "%s", session);
    (void)airplay_session_time(session, &audio->airplay_newest_sec, &audio->airplay_newest_nsec);
    snprintf(audio->airplay_callback, sizeof(audio->airplay_callback), "%s", callback);
    (void)airplay_session_time(callback, &audio->airplay_callback_sec, &audio->airplay_callback_nsec);
    audio->airplay_baseline = baseline;
    audio->airplay_sender_volume = sender;
    audio->airplay_local_override = override;
    audio->requested_volume = baseline;
    if (!airplay_media_active()) airplay_restore_poll(audio);
    else {
        /* A killed controller can leave the bridge and marker orphaned. */
        airplay_restore_poll(audio);
        if (audio->airplay_session[0]) {
            int selected = override ? baseline : sender;
            if (audio_set_volume(audio, selected) == 0)
                audio->requested_volume = baseline;
            else {
                audio->volume = audio->notification_volume = selected;
                audio->volume_publish_pending = 1;
            }
        }
    }
}

static int handle_request(struct audio_hw *audio, char *message,
                          char *response, size_t response_size)
{
    char command[64];
    unsigned long id;
    long value;
    int boolean;
    char data[2048], eq[160], mic[512], dif[256];

    if (parse_request(message, &id, command, sizeof(command)) < 0)
        return response_error(response, response_size, 0, "malformed request");
    le_log_debug("audiod: cmd=\"%s\" id=%lu", command, id);

    if (!strcmp(command, "status")) {
        refresh_state_mode(audio, 0);
        reap_noise(audio);
        audio->amplifier_on = amplifier_active(audio);
        if (le_eq_json(eq, sizeof(eq), audio->eq_preset[0] ? audio->eq_preset : "flat",
                       audio->eq_halves) < 0)
            return response_error(response, response_size, id, "status unavailable");
        if (micpga_json(audio, mic, sizeof(mic)) < 0 || dif1_json(audio, dif, sizeof(dif)) < 0)
            return response_error(response, response_size, id, "microphone gain readback unavailable");
        (void)snprintf(data, sizeof(data),
                       "{%s%s\"volume\":%d,\"microphone_gain\":%d,"
                       "\"notification_volume\":%d,\"muted\":%s,"
                       "\"startup_sound\":%s,\"amplifier_on\":%s,"
                       "\"volume_leveling\":%s,"
                       "\"reply_volume\":%d,\"reply_volume_custom\":%s,"
                       "\"duck_percent\":%d,\"duck_percent_custom\":%s,"
                       "\"output_available\":%s,"
                       "\"noise_active\":%s,\"noise_colour\":\"%s\","
                       "\"noise_source\":\"%s\",\"noise_bed\":\"%s\","
                       "\"noise_tempo\":%d,\"noise_fade_seconds\":%ld,"
                       "\"noise_level\":%d,\"noise_remaining_seconds\":%ld,"
                       "\"do_not_disturb\":%s,"
                       "\"eq\":%s,\"boost_db\":%d}",
                       mic, dif, audio->volume, audio->gain,
                       audio->reply_volume_custom ? audio->reply_volume
                                                  : audio->notification_volume,
                       audio->muted ? "true" : "false",
                       audio->startup_sound ? "true" : "false",
                       audio->amplifier_on ? "true" : "false",
                       audio->volume_leveling ? "true" : "false",
                       audio->reply_volume_custom ? audio->reply_volume
                                                  : audio->volume,
                       audio->reply_volume_custom ? "true" : "false",
                       audio->duck_percent_custom ? audio->duck_percent
                                                  : LE_DUCK_ENGINE_DEFAULT,
                       audio->duck_percent_custom ? "true" : "false",
                       audio->output_available ? "true" : "false",
                       audio->noise_pid > 0 ? "true" : "false",
                       noise_source_name(audio->noise_source),
                       noise_source_name(audio->noise_source),
                       noise_bed_name(audio->noise_bed),
                       audio->noise_tempo, audio->noise_fade_seconds,
                       audio->noise_level, noise_remaining(audio),
                       audio->do_not_disturb ? "true" : "false",
                       eq, audio->boost_db);
        return response_ok(response, response_size, id, data);
    }
    if (!strcmp(command, "airplay_volume") || !strcmp(command, "airplay_end")) {
        char session[sizeof(audio->airplay_session)];
        char callback[sizeof(audio->airplay_callback)], canonical[96];
        unsigned long long dev, ino;
        long long sec, session_sec;
        long nsec, session_nsec;
        int parsed = 0, newer;
        if (json_string(message, "session", session, sizeof(session)) < 0 ||
            airplay_session_time(session, &session_sec, &session_nsec) < 0)
            return response_error(response, response_size, id, "invalid AirPlay session");
        if (audio->airplay_restore_pending) {
            airplay_restore_poll(audio);
            if (audio->airplay_restore_pending)
                return response_error(response, response_size, id, "AirPlay restoration pending");
        }
        /* Equal ctimes with different inode identities cannot be ordered:
         * refuse both directions rather than risk reverting newer intent.
         * A clock moving backwards likewise rejects sessions until ctime
         * passes the watermark (or audiod restarts). */
        newer = !audio->airplay_newest_session[0] ||
            session_sec > audio->airplay_newest_sec ||
            (session_sec == audio->airplay_newest_sec &&
             session_nsec > audio->airplay_newest_nsec);
        if (!newer && (session_sec != audio->airplay_newest_sec ||
                       session_nsec != audio->airplay_newest_nsec ||
                       strcmp(session, audio->airplay_newest_session)))
            return !strcmp(command, "airplay_end")
                ? response_ok(response, response_size, id, "{}")
                : response_error(response, response_size, id, "stale AirPlay session");
        if (!strcmp(command, "airplay_end")) {
            if (!newer && audio->airplay_newest_ended)
                return response_ok(response, response_size, id, "{}");
            /* The marker may outlive stop; never leave its old media ack usable. */
            (void)unlink(LE_AIRPLAY_MASTER_ACK_PATH);
            if (audio->airplay_session[0]) {
                /* Commit a pending tombstone before restoration: a crash or
                 * mixer outage must preserve both the baseline and the end. */
                if (airplay_ended_save(session, audio->airplay_baseline, 1) < 0)
                    return response_error(response, response_size, id, "AirPlay restoration unavailable");
                airplay_set_ended(audio, session, session_sec, session_nsec, 1);
                if (airplay_finish_restore(audio) < 0)
                    return response_error(response, response_size, id, "AirPlay restoration pending");
            } else {
                if (airplay_ended_save(session, audio->airplay_baseline, 0) < 0)
                    return response_error(response, response_size, id, "AirPlay restoration unavailable");
                airplay_set_ended(audio, session, session_sec, session_nsec, 0);
            }
            /* An end may arrive before the first volume (unknown IPC result).
             * Advance the watermark even if no callback was ever applied. */
            return response_ok(response, response_size, id, "{}");
        }
        if (json_string(message, "callback", callback, sizeof(callback)) < 0 ||
            sscanf(callback, "%llu:%llu:%lld:%ld%n", &dev, &ino, &sec, &nsec, &parsed) != 4 ||
            parsed != (int)strlen(callback) || sec < 0 || nsec < 0 || nsec >= 1000000000L ||
            snprintf(canonical, sizeof(canonical), "%llu:%llu:%lld:%ld", dev, ino, sec, nsec) >= (int)sizeof(canonical) ||
            strcmp(canonical, callback))
            return response_error(response, response_size, id, "invalid AirPlay callback");
        if (!airplay_current_marker_session(session))
            return response_error(response, response_size, id, "AirPlay session marker unavailable");
        if (!newer && audio->airplay_newest_ended)
            return response_error(response, response_size, id, "ended AirPlay session");
        if (!strcmp(audio->airplay_session, session) && audio->airplay_callback[0]) {
            /* A lost reply can be retried after a button press or even after
             * a newer sender callback. Neither may be overwritten. */
            if (!strcmp(audio->airplay_callback, callback))
                return response_ok(response, response_size, id, "{}");
            if (sec < audio->airplay_callback_sec ||
                (sec == audio->airplay_callback_sec && nsec <= audio->airplay_callback_nsec))
                return response_error(response, response_size, id, "stale AirPlay callback");
        }
        if (json_long(message, "volume", &value) < 0 || value < 0 || value > 100)
            return response_error(response, response_size, id, "volume must be 0-100");
        {
            struct audio_hw previous = *audio;
            if (strcmp(audio->airplay_session, session)) {
                /* Replacement inherits the local baseline, not sender level. */
                audio->airplay_baseline = audio->airplay_session[0]
                    ? audio->airplay_baseline
                    : (audio->requested_volume >= 0 ? audio->requested_volume : audio->volume);
            }
            snprintf(audio->airplay_session, sizeof(audio->airplay_session), "%s", session);
            snprintf(audio->airplay_callback, sizeof(audio->airplay_callback), "%s", callback);
            audio->airplay_callback_sec = sec;
            audio->airplay_callback_nsec = nsec;
            audio->airplay_sender_volume = (int)value;
            audio->airplay_local_override = 0;
            if (airplay_restore_save(audio) < 0) {
                *audio = previous;
                return response_error(response, response_size, id, "AirPlay restoration unavailable");
            }
            if (audio_set_volume(audio, (int)value) < 0) {
                *audio = previous;
                if (previous.airplay_session[0]) (void)airplay_restore_save(audio);
                else (void)unlink(LE_AIRPLAY_RESTORE_PATH);
                return response_error(response, response_size, id, "volume unavailable");
            }
        }
        snprintf(audio->airplay_newest_session, sizeof(audio->airplay_newest_session), "%s", session);
        audio->airplay_newest_sec = session_sec;
        audio->airplay_newest_nsec = session_nsec;
        audio->airplay_newest_ended = 0;
        snprintf(audio->airplay_callback, sizeof(audio->airplay_callback), "%s", callback);
        audio->airplay_callback_sec = sec;
        audio->airplay_callback_nsec = nsec;
        /* Sender writes are not local intent and must not rebase restoration. */
        audio->requested_volume = audio->airplay_baseline;
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_volume")) {
        if (json_long(message, "volume", &value) < 0 || value < 0 || value > 100)
            return response_error(response, response_size, id, "volume must be 0-100");
        if (audio->airplay_restore_pending) {
            airplay_restore_poll(audio);
            if (audio->airplay_restore_pending)
                return response_error(response, response_size, id, "AirPlay restoration pending");
        }
        le_log_info("audiod: set_volume %d -> %d", audio->volume, (int)value);
        if (audio->airplay_session[0]) {
            int previous = audio->airplay_baseline;
            int previous_override = audio->airplay_local_override;
            audio->airplay_baseline = (int)value;
            audio->airplay_local_override = 1;
            if (airplay_restore_save(audio) < 0) {
                audio->airplay_baseline = previous;
                audio->airplay_local_override = previous_override;
                return response_error(response, response_size, id, "AirPlay restoration unavailable");
            }
            if (audio_set_volume(audio, (int)value) < 0) {
                audio->airplay_baseline = previous;
                audio->airplay_local_override = previous_override;
                (void)airplay_restore_save(audio);
                return response_error(response, response_size, id, "volume unavailable");
            }
        } else if (audio_set_volume(audio, (int)value) < 0)
            return response_error(response, response_size, id, "volume unavailable");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_gain")) {
        if (json_long(message, "gain", &value) < 0 || value < 0 || value > 100)
            return response_error(response, response_size, id, "gain must be 0-100");
        le_log_info("audiod: set_gain %d -> %d", audio->gain, (int)value);
        if (audio_set_gain(audio, (int)value) < 0)
            return response_error(response, response_size, id, "microphone gain unavailable");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_do_not_disturb")) {
        if (json_bool(message, "enabled", &boolean) < 0)
            return response_error(response, response_size, id, "enabled must be boolean");
        if (flag_file_save(LE_DND_PATH, boolean) < 0)
            return response_error(response, response_size, id, "do not disturb could not be saved");
        audio->do_not_disturb = boolean;
        le_log_info("audiod: do not disturb %s", boolean ? "on" : "off");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_volume_leveling")) {
        if (json_bool(message, "enabled", &boolean) < 0)
            return response_error(response, response_size, id, "enabled must be boolean");
        if (volume_leveling_save(boolean) < 0)
            return response_error(response, response_size, id, "volume leveling could not be saved");
        if (volume_leveling_apply(boolean) < 0)
            return response_error(response, response_size, id, "volume leveling could not be applied");
        audio->volume_leveling = boolean;
        le_log_info("audiod: volume leveling %s", boolean ? "on" : "off");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_reply_volume")) {
        /* {"volume":0-100} sets the reply level; {"custom":false} returns
         * replies to the master volume. */
        int custom = 1;
        if (json_bool(message, "custom", &boolean) == 0) {
            if (boolean)
                return response_error(response, response_size, id, "custom:true needs a volume");
            custom = 0;
            value = audio->reply_volume;
        } else if (json_long(message, "volume", &value) < 0 || value < 0 || value > 100)
            return response_error(response, response_size, id, "volume must be 0-100");
        if (reply_volume_save(custom, (int)value) < 0)
            return response_error(response, response_size, id, "reply volume could not be saved");
        if (reply_volume_publish(custom, (int)value) < 0)
            return response_error(response, response_size, id, "reply volume could not be applied");
        audio->reply_volume_custom = custom;
        audio->reply_volume = (int)value;
        if (custom)
            le_log_info("audiod: reply volume %d", (int)value);
        else
            le_log_info("audiod: reply volume follows the master");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_duck_percent")) {
        /* {"percent":0-100} sets the residual media level while ducked;
         * {"custom":false} returns to the engine's compiled default. */
        int custom = 1;
        if (json_bool(message, "custom", &boolean) == 0) {
            if (boolean)
                return response_error(response, response_size, id, "custom:true needs a percent");
            custom = 0;
            value = audio->duck_percent;
        } else if (json_long(message, "percent", &value) < 0 || value < 0 || value > 100)
            return response_error(response, response_size, id, "percent must be 0-100");
        if (duck_percent_save(custom, (int)value) < 0)
            return response_error(response, response_size, id, "duck percent could not be saved");
        if (duck_percent_publish(custom, (int)value) < 0)
            return response_error(response, response_size, id, "duck percent could not be applied");
        audio->duck_percent_custom = custom;
        audio->duck_percent = (int)value;
        if (custom)
            le_log_info("audiod: duck percent %d", (int)value);
        else
            le_log_info("audiod: duck percent follows the engine default");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_tone")) {
        /* {"bass":..,"low_mid":..,"high_mid":..,"treble":..,"preset":"<name>"}:
         * all four bands (-6..6 dB, 0.5 dB steps) are required; the preset is
         * display only and falls back to "custom" when it does not match. */
        int halves[LE_EQ_BANDS], previous[LE_EQ_BANDS], band, found;
        char requested[LE_EQ_PRESET_MAX] = "custom", previous_preset[LE_EQ_PRESET_MAX];
        const char *canonical;
        size_t length = strlen(message);

        for (band = 0; band < LE_EQ_BANDS; ++band) {
            found = le_eq_find_number(message, length, le_eq_band_name(band), &halves[band]);
            if (found != 1)
                return response_error(response, response_size, id,
                                      "bass, low_mid, high_mid and treble must be -6 to 6 dB in 0.5 dB steps");
        }
        if (json_value(message, "preset") &&
            json_string(message, "preset", requested, sizeof(requested)) < 0)
            return response_error(response, response_size, id, "unknown preset");
        canonical = le_eq_canonical_preset(requested, halves);
        if (!canonical)
            return response_error(response, response_size, id, "unknown preset");
        memcpy(previous, audio->eq_halves, sizeof(previous));
        snprintf(previous_preset, sizeof(previous_preset), "%s", audio->eq_preset);
        if (owner_tone_save(halves, canonical) < 0)
            return response_error(response, response_size, id, "tone could not be saved");
        if (owner_tone_publish(halves) < 0) {
            (void)owner_tone_save(previous, previous_preset[0] ? previous_preset : "flat");
            (void)owner_tone_publish(previous);
            return response_error(response, response_size, id, "tone could not be applied");
        }
        memcpy(audio->eq_halves, halves, sizeof(halves));
        snprintf(audio->eq_preset, sizeof(audio->eq_preset), "%s", canonical);
        owner_tone_log(halves, canonical);
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_boost")) {
        /* {"boost_db":0|3|6}: makeup gain ahead of the speaker protection. */
        int previous = audio->boost_db;
        if (json_long(message, "boost_db", &value) < 0 || value < 0 || value > 6 ||
            !le_boost_valid((int)value))
            return response_error(response, response_size, id, "boost_db must be 0, 3 or 6");
        if (owner_boost_save((int)value) < 0)
            return response_error(response, response_size, id, "speaker boost could not be saved");
        if (owner_boost_publish((int)value) < 0) {
            (void)owner_boost_save(previous);
            (void)owner_boost_publish(previous);
            return response_error(response, response_size, id, "speaker boost could not be applied");
        }
        audio->boost_db = (int)value;
        if (value)
            le_log_info("audiod: speaker boost %d dB", (int)value);
        else
            le_log_info("audiod: speaker boost off");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_mute")) {
        if (json_bool(message, "muted", &boolean) < 0)
            return response_error(response, response_size, id, "muted must be boolean");
        if (audio_set_mute(audio, boolean) < 0)
            return response_error(response, response_size, id, "microphone mute unavailable");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "noise_start")) {
        char source_name[16] = "white";
        char bed_name[16] = "none";
        char legacy_name[16] = "";
        long level = 40, minutes = 0;
        long tempo = LE_SLEEP_TEMPO_DEFAULT;
        long fade = 30;                  /* sensible pre-timer default */
        long seconds, fade_seconds;
        int source, bed;

        reap_noise(audio);
        /*
         * "source" is the current field; "colour" is the pre-heartbeat name
         * and is still accepted so existing callers keep working unchanged.
         */
        (void)json_string(message, "source", source_name, sizeof(source_name));
        if (json_string(message, "colour", legacy_name, sizeof(legacy_name)) == 0 &&
            legacy_name[0])
            (void)snprintf(source_name, sizeof(source_name), "%s", legacy_name);
        (void)json_string(message, "bed", bed_name, sizeof(bed_name));
        (void)json_long(message, "level", &level);
        (void)json_long(message, "minutes", &minutes);
        (void)json_long(message, "tempo", &tempo);
        (void)json_long(message, "fade_seconds", &fade);
        if (!strcmp(source_name, "pink")) source = LE_SLEEP_SOURCE_PINK;
        else if (!strcmp(source_name, "brown")) source = LE_SLEEP_SOURCE_BROWN;
        else if (!strcmp(source_name, "heartbeat"))
            source = LE_SLEEP_SOURCE_HEARTBEAT;
        else if (!strcmp(source_name, "white")) source = LE_SLEEP_SOURCE_WHITE;
        else return response_error(response, response_size, id,
                                   "source must be white, pink, brown or heartbeat");
        if (!strcmp(bed_name, "pink")) bed = LE_SLEEP_BED_PINK;
        else if (!strcmp(bed_name, "brown")) bed = LE_SLEEP_BED_BROWN;
        else if (!strcmp(bed_name, "none")) bed = LE_SLEEP_BED_NONE;
        else return response_error(response, response_size, id,
                                   "bed must be none, pink or brown");
        if (level < 1 || level > 100 || minutes < 0 || minutes > 600)
            return response_error(response, response_size, id,
                                  "level must be 1-100 and minutes 0-600");
        if (tempo < LE_SLEEP_TEMPO_MIN || tempo > LE_SLEEP_TEMPO_MAX)
            return response_error(response, response_size, id,
                                  "tempo must be 40-100");
        if (fade < 0 || fade > LE_SLEEP_MAX_FADE_SECONDS)
            return response_error(response, response_size, id,
                                  "fade_seconds must be 0-3600");
        seconds = minutes * 60;
        /* The pre-timer fade can never outlast the timer it precedes. */
        if (seconds == 0)
            fade_seconds = 0;
        else
            fade_seconds = fade > seconds ? seconds : fade;
        if (start_noise(audio, source, bed, (int)tempo, (int)level, seconds,
                        fade_seconds) < 0)
            return response_error(response, response_size, id,
                                  "audio output unavailable");
        le_log_info("audiod: %s sleep source started (level %d, tempo %d, "
                    "bed %s, fade %lds, %s)",
                    source_name, (int)level, (int)tempo, bed_name, fade_seconds,
                    minutes ? "timed" : "until stopped");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "noise_stop")) {
        stop_noise(audio);
        le_log_info("audiod: noise stopped");
        return response_ok(response, response_size, id, "{}");
    }
    /*
     * Button feedback. The buttons are on top of the device where nobody can
     * see the ring while pressing them, so a press with no sound is
     * indistinguishable from a press that did not register -- which is how a
     * mute button that was reporting the wrong keycode went unnoticed.
     *
     * Direction is carried by the interval, not the pitch: rising for up and
     * for leaving mute, falling for down and for entering it. That stays
     * legible to someone who cannot hear the absolute pitch well, and it
     * matches the wake chirp already reading as "I heard you".
     */
    if (!strcmp(command, "sample")) {
        char name[64] = "";

        (void)json_string(message, "name", name, sizeof(name));
        if (!sample_name_ok(name))
            return response_error(response, response_size, id,
                                  "sample name must be lowercase letters, digits, - or _");
        if (dnd_suppresses(audio, 0))
            return response_ok(response, response_size, id, DND_SUPPRESSED_JSON);
        if (start_sample(audio, name) < 0)
            return response_error(response, response_size, id,
                                  "sample could not be played");
        return response_ok(response, response_size, id, "{}");
    }

    if (!strcmp(command, "cue")) {
        long first = 0, second = 0, ms = LE_CHIRP_MS;
        int cue, priority = 0, ring = 0;

        if (json_long(message, "first_hz", &first) < 0 ||
            json_long(message, "second_hz", &second) < 0)
            return response_error(response, response_size, id,
                                  "cue requires first_hz and second_hz");
        if (first < 60 || first > 8000 || second < 60 || second > 8000)
            return response_error(response, response_size, id,
                                  "cue frequencies must be 60-8000 Hz");
        /* Optional so every existing caller keeps the acknowledgement length
           it was written for. Capped because this plays on the same bus the
           microphone hears, and a long one would overlap a spoken command. */
        (void)json_long(message, "ms", &ms);
        if (ms < 40 || ms > 800)
            ms = LE_CHIRP_MS;
        /* Alarms set priority and still ring while do-not-disturb is on. */
        if (json_bool(message, "priority", &priority) < 0)
            priority = 0;
        /* Alarm and timer rings ask for their own, louder level. */
        if (json_bool(message, "ring", &ring) < 0)
            ring = 0;
        if (dnd_suppresses(audio, priority))
            return response_ok(response, response_size, id, DND_SUPPRESSED_JSON);
        cue = start_cue(audio, (double)first, (double)second,
                        (unsigned int)ms,
                        ring ? LE_RING_AMPLITUDE : LE_CHIRP_AMPLITUDE);
        if (cue < 0)
            return response_error(response, response_size, id,
                                  "audio output unavailable");
        /* Throttled is a normal outcome, not a failure: reporting an error
           would invite the caller to retry into the same window. */
        if (cue == LE_CUE_THROTTLED)
            return response_ok(response, response_size, id,
                               "{\"playing\":false,\"throttled\":true}");
        return response_ok(response, response_size, id, "{}");
    }

    if (!strcmp(command, "event_sound") ||
        !strcmp(command, "event_sound_stop")) {
        char event[16] = "";
        int index, preview = 0, outcome;

        (void)json_string(message, "event", event, sizeof(event));
        index = le_event_sound_index(event);
        if (index < 0)
            return response_error(response, response_size, id,
                                  "event must be wake, end or timer");
        if (!strcmp(command, "event_sound_stop")) {
            outcome = stop_event_sound(audio, index);
            if (outcome < 0)
                return response_error(response, response_size, id,
                                      "event sound could not be stopped");
            return response_ok(response, response_size, id,
                               outcome ? "{\"stopped\":true}"
                                       : "{\"stopped\":false}");
        }
        if (json_bool(message, "preview", &boolean) == 0)
            preview = boolean;
        /* Do-not-disturb silences the owner's chimes; the timer ring is
           priority, like an alarm cue, and a preview is an explicit request. */
        if (!preview &&
            dnd_suppresses(audio, index == le_event_sound_index("timer")))
            return response_ok(response, response_size, id, DND_SUPPRESSED_JSON);
        outcome = play_event_sound(audio, index, preview);
        if (outcome == LE_EVENT_SOUND_FAILED)
            return response_error(response, response_size, id,
                                  "event sound could not be played");
        /* "custom":false tells the caller to play its own built-in sound. */
        return response_ok(response, response_size, id,
                           outcome == LE_EVENT_SOUND_NONE
                               ? "{\"custom\":false,\"playing\":false}"
                           : outcome == LE_EVENT_SOUND_BUSY
                               ? "{\"custom\":true,\"playing\":false,\"busy\":true}"
                               : "{\"custom\":true,\"playing\":true}");
    }

    if (!strcmp(command, "wake_chirp")) {
        int cue, owner;

        if (dnd_suppresses(audio, 0))
            return response_ok(response, response_size, id, DND_SUPPRESSED_JSON);
        owner = play_event_sound(audio, le_event_sound_index("wake"), 0);

        /* The owner's chime replaces the chirp; if it cannot play, the chirp
           still marks the turn rather than leaving it silent. */
        if (owner == LE_EVENT_SOUND_PLAYING)
            return response_ok(response, response_size, id, "{\"custom\":true}");
        if (owner == LE_EVENT_SOUND_BUSY)
            return response_ok(response, response_size, id,
                               "{\"custom\":true,\"playing\":false}");
        cue = start_cue(audio, LE_CHIRP_LOW_HZ, LE_CHIRP_HIGH_HZ,
                        LE_CHIRP_MS, LE_CHIRP_AMPLITUDE);

        if (cue < 0)
            return response_error(response, response_size, id,
                                  "audio output unavailable");
        if (cue == LE_CUE_THROTTLED)
            return response_ok(response, response_size, id,
                               "{\"playing\":false,\"throttled\":true}");
        return response_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "test_tone")) {
        le_log_info("audiod: test tone requested");
        if (start_test_tone(audio) < 0)
            return response_error(response, response_size, id, "audio output unavailable");
        return response_ok(response, response_size, id, "{\"playing\":true}");
    }
    if (!strcmp(command, "speak")) {
        char text[1024];
        char escaped_text[2048];
        char request_id[64] = "";
        struct le_adapter *tts;
        char tts_response[LE_ADAPTER_MSG_MAX];
        int rc;

        if (json_string(message, "text", text, sizeof(text)) < 0)
            return response_error(response, response_size, id, "missing or invalid text field");
        if (text[0] == '\0')
            return response_error(response, response_size, id, "text must not be empty");
        if (json_quote(escaped_text, sizeof(escaped_text), text) < 0)
            return response_error(response, response_size, id,
                                  "text is too long");
        if (json_value(message, "request_id") &&
            json_string(message, "request_id", request_id,
                        sizeof(request_id)) < 0)
            return response_error(response, response_size, id,
                                  "invalid request_id");
        {
            const unsigned char *position =
                (const unsigned char *)request_id;

            while (*position &&
                   ((*position >= 'a' && *position <= 'z') ||
                    (*position >= 'A' && *position <= 'Z') ||
                    (*position >= '0' && *position <= '9') ||
                    *position == '-' || *position == '_'))
                ++position;
            if (*position)
                return response_error(response, response_size, id,
                                      "invalid request_id");
        }
        le_log_info("audiod: speak requested (%zu chars)", strlen(text));
        tts = le_adapter_connect(LE_ADAPTER_TTS_SOCK, 200);
        if (!tts)
            return response_error(response, response_size, id, "tts daemon unavailable");
        {
            char args[2400];

            if (request_id[0])
                (void)snprintf(
                    args, sizeof(args),
                    "{\"text\":\"%s\",\"request_id\":\"%s\"}",
                    escaped_text, request_id);
            else
                (void)snprintf(
                    args, sizeof(args),
                    "{\"text\":\"%s\"}", escaped_text);
            rc = le_adapter_call(tts, "speak", args, tts_response, sizeof(tts_response));
        }
        le_adapter_close(tts);
        if (rc != LE_ADAPTER_OK)
            return response_error(response, response_size, id, "tts speak failed");
        return response_ok(response, response_size, id, "{\"speaking\":true}");
    }
    if (!strcmp(command, "stop_speech")) {
        struct le_adapter *tts;
        int rc;

        le_log_info("audiod: stop speech requested");
        tts = le_adapter_connect(LE_ADAPTER_TTS_SOCK, 200);
        if (!tts)
            return response_error(response, response_size, id, "tts daemon unavailable");
        rc = le_adapter_call(tts, "stop_speech", NULL, NULL, 0);
        le_adapter_close(tts);
        if (rc != LE_ADAPTER_OK)
            return response_error(response, response_size, id, "tts stop failed");
        return response_ok(response, response_size, id, "{\"speaking\":false}");
    }
    return response_error(response, response_size, id, "unknown command");
}

static int process_client_input(struct audio_hw *audio, struct client *client)
{
    char response[LE_ADAPTER_MSG_MAX];
    char *newline;

    for (;;) {
        newline = memchr(client->input, '\n', client->input_used);
        if (!newline)
            break;
        {
            size_t line_length = (size_t)(newline - client->input);
            size_t consumed = line_length + 1;
            int response_length;
            if (line_length >= LE_ADAPTER_MSG_MAX)
                return -1;
            client->input[line_length] = '\0';
            response_length = handle_request(audio, client->input,
                                              response, sizeof(response));
            if (response_length < 0 ||
                queue_output(client, response, (size_t)response_length) < 0)
                return -1;
            memmove(client->input, client->input + consumed,
                    client->input_used - consumed);
            client->input_used -= consumed;
        }
    }
    if (client->input_used == sizeof(client->input)) {
        client->input_used = 0;
        return -1;
    }
    return 0;
}

static int read_client(struct audio_hw *audio, struct client *client)
{
    for (;;) {
        ssize_t n;
        if (client->input_used == sizeof(client->input))
            return -1;
        n = read(client->fd, client->input + client->input_used,
                 sizeof(client->input) - client->input_used);
        if (n > 0) {
            client->input_used += (size_t)n;
            if (process_client_input(audio, client) < 0)
                return -1;
            continue;
        }
        if (n == 0)
            return -1;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        return -1;
    }
}

static int flush_client(struct client *client)
{
    while (client->output_sent < client->output_used) {
        ssize_t n = write(client->fd, client->output + client->output_sent,
                          client->output_used - client->output_sent);
        if (n > 0) {
            client->output_sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        return -1;
    }
    client->output_used = 0;
    client->output_sent = 0;
    return 0;
}

static int accept_client(int listen_fd, struct client clients[LE_MAX_CLIENTS])
{
    int fd;
    int i;

    fd = accept(listen_fd, NULL, NULL);
    if (fd < 0)
        return 0;
    (void)set_cloexec(fd);
    (void)set_nonblocking(fd);
    for (i = 0; i < LE_MAX_CLIENTS; ++i) {
        if (clients[i].fd < 0) {
            memset(&clients[i], 0, sizeof(clients[i]));
            clients[i].fd = fd;
            return 1;
        }
    }
    close(fd);
    return 0;
}

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s [--socket PATH] [--card NUM] [--system-bus PATH] [--foreground] [--verbose] [--debug] [--quiet]\n",
            program);
}

/* Keep the engine's RAM flag in step with the owner's choice.  The flag can
 * be missing at boot or after something recreates the runtime directory;
 * re-assert it at the bounded poll cadence (one access() per tick). */
static void volume_leveling_reconcile(struct audio_hw *audio, long long now_ms)
{
    int present;

    if (now_ms <= 0 || (audio->last_leveling_check_ms != 0 &&
        now_ms - audio->last_leveling_check_ms < VOLUME_GUARD_POLL_MS))
        return;
    audio->last_leveling_check_ms = now_ms;
    present = access(LE_AVL_DISABLED_PATH, F_OK) == 0;
    if (present == !audio->volume_leveling)
        return;
    if (volume_leveling_apply(audio->volume_leveling) == 0)
        le_log_info("audiod: volume leveling flag re-applied (%s)",
                    audio->volume_leveling ? "on" : "off");
}

/* Keep the engine's reply.volume in step with the owner's choice: /run is
 * cleared by a reboot and the directory can be recreated under audiod.  One
 * small read per poll tick. */
static void reply_volume_reconcile(struct audio_hw *audio, long long now_ms)
{
    char text[8];
    int fd, current = -1, matches;
    ssize_t n;

    if (now_ms <= 0 || (audio->last_reply_check_ms != 0 &&
        now_ms - audio->last_reply_check_ms < VOLUME_GUARD_POLL_MS))
        return;
    audio->last_reply_check_ms = now_ms;
    fd = open(LE_REPLY_VOLUME_RUNTIME_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        n = read(fd, text, sizeof(text) - 1);
        close(fd);
        if (n > 0) {
            text[n] = '\0';
            if (parse_level_text(text, &current) < 0)
                current = -2;
        } else {
            current = -2;
        }
    }
    matches = audio->reply_volume_custom ? current == audio->reply_volume
                                         : current == -1;
    if (matches)
        return;
    if (reply_volume_publish(audio->reply_volume_custom, audio->reply_volume) == 0)
        le_log_info("audiod: reply volume re-published");
}

static void duck_percent_reconcile(struct audio_hw *audio, long long now_ms)
{
    char text[8];
    int fd, current = -1, matches;
    ssize_t n;

    if (now_ms <= 0 || (audio->last_duck_check_ms != 0 &&
        now_ms - audio->last_duck_check_ms < VOLUME_GUARD_POLL_MS))
        return;
    audio->last_duck_check_ms = now_ms;
    fd = open(LE_DUCK_PERCENT_RUNTIME_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        n = read(fd, text, sizeof(text) - 1);
        close(fd);
        if (n > 0) {
            text[n] = '\0';
            if (parse_level_text(text, &current) < 0)
                current = -2;
        } else {
            current = -2;
        }
    }
    matches = audio->duck_percent_custom ? current == audio->duck_percent
                                         : current == -1;
    if (matches)
        return;
    if (duck_percent_publish(audio->duck_percent_custom, audio->duck_percent) == 0)
        le_log_info("audiod: duck percent re-published");
}

/* Keep tone.conf and boost.conf in step with the owner's choice, like
 * reply.volume: a cleared /run or a stray edit is corrected at the poll
 * cadence.  Rewritten only when the bytes differ, so the engine's
 * mtime/size watch sees no change while they match. */
static void owner_eq_reconcile(struct audio_hw *audio, long long now_ms)
{
    char current[OWNER_FILE_MAX], expected[OWNER_FILE_MAX];
    int n;

    if (now_ms <= 0 || (audio->last_owner_eq_check_ms != 0 &&
        now_ms - audio->last_owner_eq_check_ms < VOLUME_GUARD_POLL_MS))
        return;
    audio->last_owner_eq_check_ms = now_ms;
    n = owner_file_read(LE_TONE_RUNTIME_PATH, current, sizeof(current));
    if (le_eq_is_flat(audio->eq_halves) ? n >= 0 || access(LE_TONE_RUNTIME_PATH, F_OK) == 0
        : (le_eq_tone_conf(expected, sizeof(expected), audio->eq_halves) < 0 || n < 0 ||
           strcmp(current, expected) != 0)) {
        if (owner_tone_publish(audio->eq_halves) == 0)
            le_log_info("audiod: tone re-published");
    }
    n = owner_file_read(LE_BOOST_RUNTIME_PATH, current, sizeof(current));
    if (!audio->boost_db ? n >= 0 || access(LE_BOOST_RUNTIME_PATH, F_OK) == 0
        : (le_boost_conf(expected, sizeof(expected), audio->boost_db) < 0 || n < 0 ||
           strcmp(current, expected) != 0)) {
        if (owner_boost_publish(audio->boost_db) == 0)
            le_log_info("audiod: speaker boost re-published");
    }
}

static void retry_startup_volume(struct audio_hw *audio, long long now_ms)
{
    if (!audio->volume_publish_pending || audio->airplay_restore_pending ||
        now_ms <= 0 || (audio->last_volume_retry_ms != 0 &&
        now_ms - audio->last_volume_retry_ms < VOLUME_GUARD_POLL_MS)) return;
    audio->last_volume_retry_ms = now_ms;
    if (audio_set_volume(audio, audio->volume) == 0)
        refresh_state(audio);
}

int main(int argc, char **argv)
{
    const char *socket_path = LE_DEFAULT_SOCKET;
    const char *system_bus = LE_SYSTEM_AUDIO_BUS;
    int card = 0;
    int foreground = 0;
    int listen_fd;
    int i;
    struct client clients[LE_MAX_CLIENTS];
    struct audio_hw audio;
    struct sigaction action;
    struct sigaction child_action;

    memset(clients, 0, sizeof(clients));
    for (i = 0; i < LE_MAX_CLIENTS; ++i)
        clients[i].fd = -1;
    le_log_init("audiod", argc, argv);
    for (i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
            socket_path = argv[++i];
        } else if (!strcmp(argv[i], "--card") && i + 1 < argc) {
            char *end;
            long parsed = strtol(argv[++i], &end, 10);
            if (*argv[i] == '\0' || *end != '\0' || parsed < 0 || parsed > 31) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            card = (int)parsed;
        } else if (!strcmp(argv[i], "--system-bus") && i + 1 < argc) {
            system_bus = argv[++i];
        } else if (!strcmp(argv[i], "--foreground")) {
            foreground = 1;
        } else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "--debug") ||
                   !strcmp(argv[i], "--quiet") || !strcmp(argv[i], "--syslog")) {
            /* handled by le_log_init */
        } else {
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }
    (void)foreground; /* daemonization is intentionally not implicit */
    le_log_info("audiod: starting (socket=%s, card=%d)", socket_path, card);

    memset(&action, 0, sizeof(action));
    action.sa_handler = signal_stop;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGTERM, &action, NULL);
    (void)sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    memset(&child_action, 0, sizeof(child_action));
    child_action.sa_handler = signal_child;
    child_action.sa_flags = SA_NOCLDSTOP;
    sigemptyset(&child_action.sa_mask);
    (void)sigaction(SIGCHLD, &child_action, NULL);

    audio_init(&audio, card);
    snprintf(audio.airplay_controller_socket, sizeof(audio.airplay_controller_socket),
             "%s", LE_ADAPTER_AIRPLAY_SOCK);
    airplay_restore_load(&audio);
    if (audio.volume_publish_pending && !audio.airplay_restore_pending &&
        !audio.airplay_session[0]) {
        if (audio_set_volume(&audio, audio.volume) < 0)
            audio.output_available = 0;
        else refresh_state(&audio);
    }
    if (snprintf(audio.system_audio_bus, sizeof(audio.system_audio_bus),
                 "%s", system_bus) >= (int)sizeof(audio.system_audio_bus)) {
        usage(argv[0]);
        audio_destroy(&audio);
        return EXIT_FAILURE;
    }
    listen_fd = listen_socket(socket_path);
    if (listen_fd < 0) {
        perror("audiod: listen socket");
        audio_destroy(&audio);
        return EXIT_FAILURE;
    }

    while (!g_stop) {
        struct pollfd pollfds[1 + LE_MAX_CLIENTS];
        int poll_to_client[1 + LE_MAX_CLIENTS];
        nfds_t nfds = 1;
        int poll_result;

        reap_children(&audio);
        airplay_restore_poll(&audio);
        /* Startup can beat the audio-engine directory or codec. Retry at the
         * bounded poll cadence; never override an outstanding AirPlay restore. */
        retry_startup_volume(&audio, monotonic_millis());
        volume_leveling_reconcile(&audio, monotonic_millis());
        reply_volume_reconcile(&audio, monotonic_millis());
        duck_percent_reconcile(&audio, monotonic_millis());
        owner_eq_reconcile(&audio, monotonic_millis());

        pollfds[0].fd = listen_fd;
        pollfds[0].events = POLLIN;
        pollfds[0].revents = 0;
        poll_to_client[0] = -1;
        for (i = 0; i < LE_MAX_CLIENTS; ++i) {
            if (clients[i].fd < 0)
                continue;
            pollfds[nfds].fd = clients[i].fd;
            pollfds[nfds].events = POLLIN;
            if (clients[i].output_used > clients[i].output_sent)
                pollfds[nfds].events |= POLLOUT;
            pollfds[nfds].revents = 0;
            poll_to_client[nfds] = i;
            ++nfds;
        }

        /*
         * Bounded rather than infinite, so the volume guard in refresh_state
         * runs on a clock instead of only when something asks for status.
         *
         * Something outside this daemon resets the codec mixer to unity when
         * playback starts -- 26% became 100% mid-answer, which is deafening
         * at close range. The guard already detected and restored it, but it
         * only ran on a status request, so the window stayed open for as long
         * as nothing happened to poll. Checking four times a second closes it
         * to a quarter of a second.
         *
         * This is a mitigation, not the fix. The writer is in the AirPlay
         * audio engine, which ships in a feature squashfs and cannot be
         * replaced by an OTA, so the real repair cannot reach a device this
         * way. Two mixer reads a second is a cheap price for not being
         * startled.
         */
        poll_result = poll(pollfds, nfds,
                           reference_guard_wait(&audio, monotonic_millis()));
        if (poll_result < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (poll_result == 0)
            continue;
        if (pollfds[0].revents & POLLIN)
            (void)accept_client(listen_fd, clients);
        for (i = 1; i < (int)nfds; ++i) {
            int client_index = poll_to_client[i];
            short revents = pollfds[i].revents;
            if (client_index < 0 || clients[client_index].fd < 0)
                continue;
            if (revents & (POLLERR | POLLNVAL | POLLHUP)) {
                close_client(&clients[client_index]);
                continue;
            }
            if ((revents & POLLIN) && read_client(&audio, &clients[client_index]) < 0) {
                close_client(&clients[client_index]);
                continue;
            }
            if ((revents & POLLOUT) && flush_client(&clients[client_index]) < 0)
                close_client(&clients[client_index]);
        }
    }

    for (i = 0; i < LE_MAX_CLIENTS; ++i)
        close_client(&clients[i]);
    close(listen_fd);
    (void)unlink(socket_path);
    audio_destroy(&audio);
    return EXIT_SUCCESS;
}
