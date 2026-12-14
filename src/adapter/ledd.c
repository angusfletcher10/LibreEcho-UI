/*
 * LibreEcho LED companion daemon.
 *
 * The protocol is deliberately implemented here rather than depending on a
 * JSON library: this daemon is also intended to run on the small musl-based
 * userspace shipped by the Echo Linux port.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "adapter.h"
#include "led_output.h"
#include "led_music_director.h"
#include "led_music_render.h"
#include "log.h"
#ifdef LE_LEDD_TARGET
#include "ledd_target.h"
#endif
#include "music_visualizer_protocol.h"
#include "../timezone.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef I2C_SLAVE
/* Linux i2c-dev UAPI value; avoid requiring linux/i2c-dev.h on musl SDKs. */
#define I2C_SLAVE 0x0703
#endif

#define MAX_CLIENTS 4
/* Queue depth for the visualiser producer's nonblocking connects: a full
   queue drops a music frame, so keep headroom over the client slots. */
#define LED_LISTEN_BACKLOG 16
/*
 * The ring colour, brightness and the four state themes are persisted here.
 *
 * This used to be /etc/libreecho/led-state.json, which lives in the ramdisk
 * and is recreated from the boot image on every boot, so every reboot -- and
 * certainly every OTA -- silently reset the settings to their defaults.  A
 * brightness saved minutes earlier came back at 100%.  /data is the volume
 * that survives, and is where the web and assistant configuration already
 * live.
 */
#ifndef STATE_PATH
#define STATE_PATH "/data/libreecho/config/led-state.json"
#endif
#define LEGACY_STATE_PATH "/etc/libreecho/led-state.json"
#define SYSFS_LED_DIR "/sys/class/leds"
#define SYSFS_I2C_DIR "/sys/bus/i2c/devices"
#define MAX_PATH 512
#define FRAME_MS 33
#define IS31_CHANNELS 36
#define RING_PIXELS 12
#define METER_DEFAULT_HOLD_MS 1500U
#define METER_MAX_HOLD_MS 10000U
/* Listening direction cue.  Twelve pixels at 30 degrees each, the measured
   front-centre pair is 10/11 (#110).  The base ring stays dim so the pointer
   is the bright part of the cue. */
#define DIRECTION_DEFAULT_WIDTH_DEG 100U
#define DIRECTION_BASE_PERCENT 40U
#define RING_PIXEL_STEP_DEG 30U
/*
 * UNVERIFIED: the way the LED chain runs round the ring.  1 means pixel
 * index increases clockwise viewed from above (10 -> 11 -> 0 going from the
 * volume-down button towards the mute button), -1 the mirror image.
 *
 * Nothing in source fixes this.  ledd writes pixel i to IS31FL3236 channels
 * 3i..3i+2 of the kernel's 36-byte frame; the driver only rotates that by
 * the DTS "channel-offset" (3 on libreecho-radar-puffin.dts, the DTB the
 * Dot boots too) and the DTS has no per-LED position.  The only hardware
 * measurement is #110's: pixels 10 and 11 straddle the front, which holds
 * either way.  micd's azimuths are measured (Radar, clockwise from the
 * volume-down button, docs/MICROPHONE_ARCHITECTURE.md), so a talker at the
 * mute button (90 degrees) must light pixels 1/2 when this is right.  Check
 * that on Radar and on Dot and flip the sign here if the pointer mirrors.
 */
#define RING_CHAIN_DIRECTION 1
/* Unlit gauge pixels keep a faint trace of the colour so the ring reads as a
   dial with an empty section rather than as a few disconnected pixels. */
#define METER_TRACK_PERCENT 6U
#define VISUALIZER_TIMEOUT_SECONDS 0.42
/* v1 decays and the rhythm cooldown run on elapsed time so a faster producer
   frame rate does not speed them up.  The reference step matches the old
   once-per-render decay (33 ms tick plus ~11.7 fps frames, ~24 ms apart);
   the cooldown blocks the next ~11.7 fps frame as the old 2-frame counter
   did, at any frame rate. */
#define VISUALIZER_DECAY_STEP_MS 24.0
#define VISUALIZER_RHYTHM_COOLDOWN_SECONDS 0.13
#define VISUALIZER_BASS_FLOOR_SECONDS 1.28
#define STARTUP_READY_PATH "/run/libreecho/startup-ready"
/* Boot comet: one soft segment rolls round the ring.  The head position is
   continuous in time, so each frame blends the segment across neighbouring
   pixels instead of jumping a whole pixel per frame. */
#define STARTUP_FRAME_MS FRAME_MS
#define STARTUP_REVOLUTION_S 1.2
#define STARTUP_HEAD_PIXELS 1.0
#define STARTUP_TAIL_PIXELS 4.0
#define STARTUP_FLOOR 64U
#define STARTUP_PEAK 255U
#define NIGHT_POLL_MS 60000

/* Idle base ring modes (#110).  The indicator is the default: a resting
   device shows two dim green front-centre pixels, so "powered and listening for the
   wake word" is distinguishable from a dead device without lighting a room.
   Events still light the ring and it returns to the base. */
#define IDLE_MODE_OFF       0
#define IDLE_MODE_INDICATOR 1
#define IDLE_MODE_ALWAYS    2
#define IDLE_MODE_AURORA    3
/* Slow ambient colour cycle across the whole ring when idle_mode is
   IDLE_MODE_AURORA.  It stays within green -> gold -> amber: no state uses
   those as a whole-ring colour, while reds, pinks and violets mean mute,
   error, do-not-disturb or thinking and light blue / cyan means listening.
   Eight stops 20 s apart form a symmetric 160 s pendulum loop.  At this speed
   a channel moves at most 4 of 255 per second (emerald <-> moss green), so a
   400 ms frame steps at most 1.6 input units (about 1% of the light after
   gamma-2): too small to see as a step, at half the wakeups of 200 ms. */
#define IDLE_AURORA_FRAME_MS 400
#define IDLE_AURORA_STEP_SECONDS 20.0
#define IDLE_AURORA_STOPS 8U
/* The two pixels either side of the ring's front centre, green at 20%
   brightness.  Pixel 0 sits one step off centre; pixels 10 and 11 were
   identified on hardware as the front-centre pair. */
#define IDLE_INDICATOR_BRIGHTNESS 20U
#define IDLE_INDICATOR_PIXEL_A 10U
#define IDLE_INDICATOR_PIXEL_B 11U
#define IDLE_INDICATOR_GREEN 255U
/* Version of the idle-ring policy recorded beside the persisted idle mode.
   A state file without it (0.13, or a 0.14 pre-release that defaulted to a
   dark ring) predates the single-green-indicator default: the upgrade resets
   its idle mode to the indicator once and records this version, so every
   device starts 0.14 the same way and later owner choices are kept. */
#define IDLE_POLICY_VERSION 2U

static int idle_auto_off_minutes_valid(unsigned int minutes)
{
    return minutes == 0U || minutes == 5U || minutes == 10U ||
           minutes == 30U || minutes == 60U;
}

/* Sleep-light bounds (#101).  Server-side, not advisory. */
#define SLEEP_MODE_OFF   0
#define SLEEP_MODE_SOLID 1
#define SLEEP_MODE_PULSE 2
#define SLEEP_BRIGHTNESS_MAX 20U
#define SLEEP_PERIOD_MIN_MS 3000U
#define SLEEP_PERIOD_MAX_MS 15000U
#define SLEEP_TIMER_MAX_MINUTES 720
#define SLEEP_PULSE_FLOOR_PERCENT 15U
/* Sunrise wake light (UI #447). A warm fade-up from dark red to warm white over
   the owner's lead time, then a hold until timerd ends it. The hold is also
   capped: if timerd restarts mid-alarm the fade still ends on its own. */
#define SUNRISE_SECONDS_MIN 60U
#define SUNRISE_SECONDS_MAX 1800U
#define SUNRISE_HOLD_MAX_SECONDS 360.0
#define SUNRISE_START_R 64U
#define SUNRISE_BRIGHTNESS_START 2U
#define SUNRISE_BRIGHTNESS_PEAK 60U
/* A timed sleep light that expires while the state write fails must retry that
   write; it is owed to disk or a restart restores the sleep light from the
   stale file.  Retried on a bounded cadence, not once a frame. */
#define SLEEP_PERSIST_RETRY_S 1.0

struct colour {
    unsigned int r;
    unsigned int g;
    unsigned int b;
    unsigned int brightness;
};

struct pixel {
    unsigned int r;
    unsigned int g;
    unsigned int b;
};

enum profile_id {
    PROFILE_LISTENING = 0,
    PROFILE_THINKING,
    PROFILE_ERROR,
    PROFILE_DND,
    /* Night is a theme like the others -- colour and brightness, edited the
       same way -- rather than separate machinery.  It is not selected as an
       animation; it caps what every other state may draw while active. */
    PROFILE_NIGHT,
    PROFILE_COUNT
};

struct led_state {
    struct colour current;
    struct colour boot;
    struct colour profiles[PROFILE_COUNT];
    /* Night mode: a window in local time during which the ring is capped to
       the night theme.  Minutes since midnight so a window can cross it. */
    int night_enabled;
    int night_start_minute;
    int night_end_minute;
    /* Idle base ring mode (#110). */
    int idle_mode;
    /* Not persisted: set by load_state() when a state file predating
       IDLE_POLICY_VERSION was upgraded and must be written back. */
    int idle_policy_upgraded;
    /* Idle auto-off (UI #323): minutes of inactivity after which the base idle
       ring goes dark; 0 disables it.  One of 0, 5, 10, 30 or 60. */
    int idle_auto_off_minutes;
    /* Sleep light settings (#101); persisted but not automatically active. */
    int sleep_mode;
    unsigned int sleep_brightness;
    unsigned int sleep_period_ms;
    int sleep_timer_minutes;
    int sleep_restore_on_boot;
    /* Opt-in directional listening cue (PR #531): when set, the wake and
       listening indicators point a brighter segment at micd's talker beam
       instead of the default red wake pulse.  Off unless the owner turns it
       on; callers read it from "status" before they ask micd. */
    int listening_direction;
};


static const char *const profile_names[PROFILE_COUNT] = {
    "listening", "thinking", "error", "dnd", "night"
};

enum hardware_kind {
    HW_STUB = 0,
    HW_SYSFS,
    HW_I2C_STUB,
    HW_IS31FL3236
};

struct hardware {
    enum hardware_kind kind;
    int has_multi;
    char multi_path[MAX_PATH];
    char red_path[MAX_PATH];
    char green_path[MAX_PATH];
    char blue_path[MAX_PATH];
    char brightness_path[MAX_PATH];
    char is31_frame_path[MAX_PATH];
    char is31_scaled_path[MAX_PATH]; /* empty: kernel lacks scaled_frame */
    char is31_boot_animation_path[MAX_PATH];
};

struct client {
    int fd;
    size_t length;
    char input[LE_ADAPTER_MSG_MAX + 1];
};

struct json_span {
    const char *start;
    const char *end;
};

struct request {
    unsigned long id;
    int version;
    char command[32];
    struct json_span args;
    int have_args;
};

struct daemon_context {
    int listen_fd;
    char socket_path[LE_ADAPTER_PATH_MAX];
    struct hardware hw;
    struct led_state state;
    struct client clients[MAX_CLIENTS];
    int foreground;
    int test_active;
    double test_started;
    struct colour test_saved;
    int test_saved_animation;
    int animation_active;
    int animation_profile;
    double animation_started;
    int startup_animation_active;
    /* Idle auto-off (UI #323), runtime only. */
    double idle_last_activity;
    int idle_base_asleep;
    /* Continuous phase anchor for IDLE_MODE_AURORA, runtime only. */
    double idle_aurora_started;
    char startup_ready_path[MAX_PATH];
    double startup_animation_started;
    double startup_animation_next_frame;
    int pattern_active;
    int pattern_kind;
    struct colour pattern_colour;
    unsigned int pattern_repeats;
    double pattern_started;
    int pattern_has_azimuth;
    unsigned int pattern_azimuth;
    unsigned int pattern_width;
    int mute_pattern_active;
    struct colour mute_pattern_colour;
    int pattern_previous_kind;
    struct colour pattern_previous_colour;
    unsigned int pattern_previous_repeats;
    int pattern_previous_has_azimuth;
    unsigned int pattern_previous_azimuth;
    unsigned int pattern_previous_width;
    char pattern_owner[32];
    char pattern_previous_owner[32];
    struct colour pattern_saved;
    int pattern_saved_animation;
    int visualizer_enabled;
    int visualizer_active;
    char visualizer_owner[32];
    unsigned int visualizer_brightness;
    unsigned int visualizer_levels[RING_PIXELS];
    unsigned int visualizer_smoothed[RING_PIXELS];
    unsigned int visualizer_bass_floor;
    unsigned int visualizer_beat;
    unsigned int visualizer_impact;
    unsigned int visualizer_rhythm_step;
    unsigned int visualizer_rhythm_pulse;
    double visualizer_rhythm_ready_at;   /* rhythm trigger cooldown */
    double visualizer_decay_at;          /* last beat/pulse/impact decay */
    /*
     * Legacy v1 major music FX is disabled (UI#65).  These stay zero because
     * the compatibility path may never select a timer- or transient-driven
     * overlay; only the v2 director/render path owns major transitions.  They
     * are retained so the regression harness can assert the invariant.
     */
    unsigned int visualizer_fx_kind;
    unsigned int visualizer_fx_frames;
    unsigned int visualizer_fx_phase;
    unsigned int visualizer_energy_ema;
    unsigned int visualizer_flux_ema;
    int visualizer_mood;
    int visualizer_mood_candidate;
    unsigned int visualizer_mood_candidate_frames;
    double visualizer_last_frame;
    double visualizer_started;
    int meter_active;
    unsigned int meter_value;
    struct colour meter_colour;
    double meter_expires;
    char meter_owner[32];
    struct pixel rendered_pixels[RING_PIXELS];
    double night_next_check;
    int night_last_active;
    int night_schedule_initialized;
    /* Common output stage diagnostics (#66). */
    struct led_output_state output_state;
    struct led_output_diag output_diag;
    /* Hardware write pacing.  The IS31FL3236 sits on the I2C bus shared with
       the four audio codecs and light sensors; one frame is 37 register
       writes and was measured at 30..120 ms on Radar.  Writing every 33 ms
       frame kept ledd blocked in the I2C driver for up to half of each
       second, so it could not service the visualiser socket and the ring
       froze.  Identical frames are skipped and writes are paced to at most
       half the bus time; the newest frame is always written eventually. */
    /* What the hardware layer writes, in twelfths of a PWM code (see
       FINE_UNITS).  Usually rendered_pixels * 12; the sleep pulse fills in
       levels between codes, reached through the IS31 current scale. */
    struct pixel rendered_fine[RING_PIXELS];
    struct pixel hw_written[RING_PIXELS];
    int hw_written_valid;
    int hw_pending;
    double hw_next_write;
    double hw_write_cost;      /* smoothed seconds per hardware write */
    /* Sleep light runtime (#101). */
    int sleep_active;
    double sleep_started;
    /* Sunrise wake light (UI #447): a base-layer owner that outranks the idle
       and sleep bases but not voice, playback, meters or the visualiser. */
    int sunrise_active;
    double sunrise_started;   /* monotonic seconds */
    double sunrise_seconds;   /* fade length */
    int sunrise_settled;      /* ramp finished and held: nothing left to draw */
    double sleep_expires;      /* absolute monotonic seconds, 0 = no timer */
    int sleep_persist_pending; /* expiry applied in memory; disk write owed */
    int sleep_persist_logged;  /* one warning per failure streak */
    double sleep_persist_next; /* earliest retry, monotonic seconds */
    /* Music director and renderer state (#64, #65). */
    int music_active;
    unsigned int music_session;
    unsigned int music_brightness;
    struct le_music_features music_features;
    struct le_music_director music_director;
    struct le_music_render_state music_render;
    struct le_music_stream music_stream;
};

/* PATTERN_SOLID holds a steady colour until its owner stops it. The mute
   indicator needs a state you can read at a glance, which neither the pulse
   nor the 1.5s meter can express. PATTERN_DIRECTION is the listening cue:
   a dim coloured ring with a brighter segment at pattern_azimuth. */
enum pattern_kind { PATTERN_NONE = 0, PATTERN_PULSE, PATTERN_FLASH,
                    PATTERN_SOLID, PATTERN_DIRECTION };
enum visualizer_mood {
    VISUALIZER_MOOD_CALM = 0,
    VISUALIZER_MOOD_BALANCED,
    VISUALIZER_MOOD_ENERGETIC,
    VISUALIZER_MOOD_INTENSE,
    VISUALIZER_MOOD_COUNT
};

static const char *const visualizer_mood_names[VISUALIZER_MOOD_COUNT] = {
    "calm", "balanced", "energetic", "intense"
};

static volatile sig_atomic_t stop_requested;

/* logging provided by le_log (src/log.h) */

static void on_signal(int signo)
{
    (void)signo;
    stop_requested = 1;
}

static double monotonic_seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

/* A small sine approximation avoids pulling libm into the ARM32 binary. */
static double sine_approx(double x)
{
    const double pi = 3.14159265358979323846;
    const double two_pi = 6.28318530717958647692;
    double y;

    while (x > pi)
        x -= two_pi;
    while (x < -pi)
        x += two_pi;
    y = (4.0 / pi) * x - (4.0 / (pi * pi)) * x * (x < 0.0 ? -x : x);
    /* A correction term improves the shape around the zero crossings. */
    return 0.225 * (y * (y < 0.0 ? -y : y) - y) + y;
}

static int path_is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int append_path(char *out, size_t out_size, const char *dir,
                       const char *name)
{
    int n = snprintf(out, out_size, "%s/%s", dir, name);
    return n >= 0 && (size_t)n < out_size;
}

static int write_all_fd(int fd, const char *data, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = write(fd, data + done, length - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int write_text_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    int rc;
    if (fd < 0)
        return -1;
    rc = write_all_fd(fd, text, strlen(text));
    if (close(fd) != 0)
        rc = -1;
    return rc;
}

static int write_number_file(const char *path, unsigned int value)
{
    char text[32];
    int n = snprintf(text, sizeof(text), "%u\n", value);
    if (n < 0 || (size_t)n >= sizeof(text))
        return -1;
    return write_text_file(path, text);
}

static unsigned int scale_channel(unsigned int channel, unsigned int brightness);

static void apply_base_state(struct daemon_context *ctx, double now);
static void apply_base_layer(struct daemon_context *ctx, double now);
static void sleep_tick(struct daemon_context *ctx, double now);
static void output_logical_rgb(struct daemon_context *ctx,
                               const struct led_rgb logical[RING_PIXELS],
                               unsigned int brightness);
static void apply_music_v2(struct daemon_context *ctx, double now);
static void start_music_v2(struct daemon_context *ctx,
                           const struct le_music_features *features,
                           unsigned int brightness, const char *owner,
                           double now);

static int write_is31_pixels(const struct hardware *hw,
                             const struct pixel pixels[RING_PIXELS])
{
    char frame[IS31_CHANNELS * 2 + 2];
    size_t i;
    int used = 0;

    for (i = 0; i < RING_PIXELS; i++) {
        int added = snprintf(frame + used, sizeof(frame) - (size_t)used,
                             "%02x%02x%02x", pixels[i].r, pixels[i].g,
                             pixels[i].b);
        if (added < 0 || (size_t)added >= sizeof(frame) - (size_t)used)
            return -1;
        used += added;
    }
    frame[used++] = '\n';
    frame[used] = '\0';
    return write_text_file(hw->is31_frame_path, frame);
}

/*
 * Fine output levels (#364).  The IS31FL3236 drives each channel at PWM code
 * c (0..255) and one of four currents, Imax/(s+1) for s = 0..3, latched
 * together.  The emitted level is c/(s+1) codes, so twelfths of a code (the
 * LCM of 1..4) represent every reachable level exactly.  At the dim end that
 * is 12 levels up to code 2 instead of 2.
 */
#define FINE_UNITS 12U
#define IS31_SCALE_MAX 3U

/* Map a fine level to (code, scale).  Prefer the highest current that hits
   the level exactly, since full current is the calibrated reference; a level
   no scale reaches exactly (only possible from a caller bug) is rounded to
   the nearest full-current code. */
static void fine_to_is31(unsigned int fine, unsigned int *code,
                         unsigned int *scale)
{
    unsigned int s;

    for (s = 0U; s <= IS31_SCALE_MAX; s++) {
        unsigned int step = FINE_UNITS / (s + 1U); /* fine units per code */

        if (fine % step == 0U && fine / step <= 255U) {
            *code = fine / step;
            *scale = s;
            return;
        }
    }
    *code = (fine + FINE_UNITS / 2U) / FINE_UNITS;
    if (*code > 255U)
        *code = 255U;
    *scale = 0U;
}

static unsigned int fine_to_code(unsigned int fine)
{
    unsigned int code = (fine + FINE_UNITS / 2U) / FINE_UNITS;
    return code > 255U ? 255U : code;
}

/* Is this fine level something the hardware can show exactly?  With the
   kernel's scaled_frame every c/(s+1) is; otherwise only whole codes. */
static int fine_level_reachable(const struct hardware *hw, unsigned int fine)
{
    if (fine % FINE_UNITS == 0U)
        return 1;
    if (hw->kind != HW_IS31FL3236 || hw->is31_scaled_path[0] == '\0')
        return 0;
    return (fine % 6U == 0U && fine <= 255U * 6U) ||
           (fine % 4U == 0U && fine <= 255U * 4U) ||
           (fine % 3U == 0U && fine <= 255U * 3U);
}

/* Spatial dither order: spreads the "upper level" pixels evenly round the
   ring, so a uniform colour between two levels reads as one in-between level. */
static const unsigned char sleep_dither_order[RING_PIXELS] = {
    0, 6, 3, 9, 1, 7, 4, 10, 2, 8, 5, 11
};

static int write_is31_scaled(const struct hardware *hw,
                             const struct pixel fine[RING_PIXELS])
{
    unsigned int code[IS31_CHANNELS], scale[IS31_CHANNELS];
    char text[IS31_CHANNELS * 4 + 2];
    size_t i;
    int used = 0;

    for (i = 0; i < RING_PIXELS; i++) {
        fine_to_is31(fine[i].r, &code[i * 3U], &scale[i * 3U]);
        fine_to_is31(fine[i].g, &code[i * 3U + 1U], &scale[i * 3U + 1U]);
        fine_to_is31(fine[i].b, &code[i * 3U + 2U], &scale[i * 3U + 2U]);
    }
    for (i = 0; i < IS31_CHANNELS * 2U; i++) {
        unsigned int v = i < IS31_CHANNELS ? code[i] : scale[i - IS31_CHANNELS];
        int added = snprintf(text + used, sizeof(text) - (size_t)used, "%02x", v);

        if (added < 0 || (size_t)added >= sizeof(text) - (size_t)used)
            return -1;
        used += added;
    }
    text[used++] = '\n';
    text[used] = '\0';
    return write_text_file(hw->is31_scaled_path, text);
}

/* ---------------------------- Hardware layer --------------------------- */

static unsigned int scale_channel(unsigned int channel, unsigned int brightness)
{
    return (channel * brightness + 50U) / 100U;
}

static int hardware_write_rgb(const struct hardware *hw, unsigned int r,
                              unsigned int g, unsigned int b,
                              unsigned int brightness)
{
    char text[80];
    int errors = 0;

    if (hw->kind == HW_IS31FL3236) {
        struct pixel pixels[RING_PIXELS];
        size_t i;
        for (i = 0; i < RING_PIXELS; i++) {
            pixels[i].r = scale_channel(r, brightness);
            pixels[i].g = scale_channel(g, brightness);
            pixels[i].b = scale_channel(b, brightness);
        }
        return write_is31_pixels(hw, pixels);
    }
    if (hw->kind != HW_SYSFS)
        return 0;

    if (hw->has_multi) {
        int n = snprintf(text, sizeof(text), "%u %u %u\n", r, g, b);
        if (n < 0 || (size_t)n >= sizeof(text) ||
            write_text_file(hw->multi_path, text) != 0) {
            le_log_warn( "unable to write %s", hw->multi_path);
            errors++;
        }
        if (hw->brightness_path[0] != '\0' &&
            write_number_file(hw->brightness_path,
                              (brightness * 255U + 50U) / 100U) != 0) {
            le_log_warn( "unable to write %s", hw->brightness_path);
            errors++;
        }
    } else {
        if (hw->red_path[0] != '\0' &&
            write_number_file(hw->red_path, scale_channel(r, brightness)) != 0)
            errors++;
        if (hw->green_path[0] != '\0' &&
            write_number_file(hw->green_path, scale_channel(g, brightness)) != 0)
            errors++;
        if (hw->blue_path[0] != '\0' &&
            write_number_file(hw->blue_path, scale_channel(b, brightness)) != 0)
            errors++;
        /* Individual colour LEDs have already received the scaled value. */
        if (hw->brightness_path[0] != '\0' &&
            write_number_file(hw->brightness_path, 255U) != 0)
            errors++;
    }
    return errors ? -1 : 0;
}

static int hardware_write_pixels(const struct hardware *hw,
                                 const struct pixel fine[RING_PIXELS])
{
    struct pixel pixels[RING_PIXELS];
    unsigned int r = 0, g = 0, b = 0;
    size_t i;

    if (hw->kind == HW_IS31FL3236 && hw->is31_scaled_path[0] != '\0')
        return write_is31_scaled(hw, fine);
    for (i = 0; i < RING_PIXELS; i++)
        pixels[i] = (struct pixel){fine_to_code(fine[i].r),
                                   fine_to_code(fine[i].g),
                                   fine_to_code(fine[i].b)};
    if (hw->kind == HW_IS31FL3236)
        return write_is31_pixels(hw, pixels);
    for (i = 0; i < RING_PIXELS; i++) {
        r += pixels[i].r;
        g += pixels[i].g;
        b += pixels[i].b;
    }
    return hardware_write_rgb(hw, (r + RING_PIXELS / 2) / RING_PIXELS,
                              (g + RING_PIXELS / 2) / RING_PIXELS,
                              (b + RING_PIXELS / 2) / RING_PIXELS, 100);
}

/*
 * Night mode caps what the ring may draw during a window of local time.
 *
 * It is a cap rather than a replacement so the device stays informative:
 * listening, thinking and error still show their own colours, just dimmed
 * to the night theme's brightness.  Replacing them outright would make a
 * bedside speaker silent about what it is doing, which is worse than a
 * faint glow.
 */
static int night_mode_active(const struct led_state *state)
{
    time_t now;
    struct tm tm;
    int minute;

    if (!state->night_enabled)
        return 0;
    /* Follow a time zone changed in Device settings or by Home Assistant (#371). */
    (void)le_timezone_follow(NULL);
    now = time(NULL);
    if (!localtime_r(&now, &tm))
        return 0;
    minute = tm.tm_hour * 60 + tm.tm_min;
    if (state->night_start_minute == state->night_end_minute)
        return 0;
    if (state->night_start_minute < state->night_end_minute)
        return minute >= state->night_start_minute &&
               minute < state->night_end_minute;
    /* The usual case: the window crosses midnight. */
    return minute >= state->night_start_minute ||
           minute < state->night_end_minute;
}

static struct colour night_capped(const struct daemon_context *ctx,
                                  struct colour c)
{
    unsigned int cap;

    if (!night_mode_active(&ctx->state))
        return c;
    cap = (unsigned int)ctx->state.profiles[PROFILE_NIGHT].brightness;
    if ((unsigned int)c.brightness > cap)
        c.brightness = (int)cap;
    return c;
}

/* One choke point for the whole output pipeline (#66).  Every steady colour,
   pattern, meter, visualizer/music scene, transition and test frame ends up
   here, so the perceptual transfer, calibration and aggregate budget apply
   uniformly and exactly once. */
#define HW_WRITE_MIN_INTERVAL (FRAME_MS / 1000.0)
#define HW_WRITE_MAX_INTERVAL 0.125
#define HW_WRITE_BUS_SHARE 2.0 /* spend at most 1/2 of the time writing */

/* Write the newest rendered frame if it differs from the hardware and the
   pacing interval has elapsed.  Returns 1 when a write was attempted. */
static int output_flush(struct daemon_context *ctx, double now, int force)
{
    double started, cost, interval;

    if (!ctx->hw_pending)
        return 0;
    if (ctx->hw_written_valid &&
        memcmp(ctx->hw_written, ctx->rendered_fine,
               sizeof(ctx->hw_written)) == 0) {
        ctx->hw_pending = 0;
        return 0;
    }
    if (!force && now < ctx->hw_next_write)
        return 0;
    started = monotonic_seconds();
    if (hardware_write_pixels(&ctx->hw, ctx->rendered_fine) != 0) {
        le_log_warn("LED hardware write failed; retaining state in memory");
        ctx->hw_written_valid = 0;
    } else {
        memcpy(ctx->hw_written, ctx->rendered_fine, sizeof(ctx->hw_written));
        ctx->hw_written_valid = 1;
    }
    ctx->hw_pending = 0;
    cost = monotonic_seconds() - started;
    if (cost < 0.0)
        cost = 0.0;
    ctx->hw_write_cost = ctx->hw_write_cost <= 0.0
                       ? cost : (ctx->hw_write_cost * 3.0 + cost) / 4.0;
    interval = ctx->hw_write_cost * HW_WRITE_BUS_SHARE;
    if (interval < HW_WRITE_MIN_INTERVAL)
        interval = HW_WRITE_MIN_INTERVAL;
    if (interval > HW_WRITE_MAX_INTERVAL)
        interval = HW_WRITE_MAX_INTERVAL;
    ctx->hw_next_write = started + interval;
    return 1;
}

/* Milliseconds until a paced pending write is due, or -1 when none. */
static int output_flush_timeout(const struct daemon_context *ctx, double now)
{
    double remaining;

    if (!ctx->hw_pending)
        return -1;
    remaining = (ctx->hw_next_write - now) * 1000.0;
    return remaining <= 1.0 ? 1 : (int)remaining + 1;
}

/* Render a logical frame into rendered_pixels/rendered_fine without
   writing it; output_commit_transfer() also flushes. */
static void output_render_transfer(struct daemon_context *ctx,
                                   const struct led_rgb logical[RING_PIXELS],
                                   unsigned int brightness,
                                   enum led_output_transfer transfer)
{
    struct led_rgb out[RING_PIXELS];
    size_t i;

    led_output_process_transfer(led_output_default_calibration(),
                                &ctx->output_state, logical, brightness,
                                transfer, out, &ctx->output_diag);
    for (i = 0; i < RING_PIXELS; i++) {
        ctx->rendered_pixels[i] = (struct pixel){out[i].r, out[i].g, out[i].b};
        ctx->rendered_fine[i] = (struct pixel){out[i].r * FINE_UNITS,
                                               out[i].g * FINE_UNITS,
                                               out[i].b * FINE_UNITS};
    }
    ctx->hw_pending = 1;
}

/*
 * Smoothed drive levels for every gamma- and linear-transfer frame (#364
 * follow-up; music frames use the linear transfer).
 *
 * The integer path rounds each channel to a whole PWM code after the gamma-2
 * transfer, so anything that fades or pulses at low brightness steps visibly
 * (a pulse at 20% red only spans a handful of codes).  When the kernel offers
 * the IS31 current scale, follow the exact gamma-2 curve in fine units
 * (or, for linear music frames, the exact linear level) instead, and pick
 * the nearest level the chip can show.  A uniform ring is
 * also dithered spatially between the two nearest levels, as the sleep pulse
 * does, so its average lands between them too.
 *
 * The integer frame is still rendered first and remains what status reports.
 * The fine levels replace it only when that frame came straight from the
 * transfer (no budget or slew scaling); a scaled frame keeps whole codes
 * rather than bypass the limits.  Non-boosting: no channel exceeds its whole
 * code, and a lit channel never drops to black.
 */
static double smooth_fine_target(unsigned int channel, double brightness,
                                 unsigned int gain,
                                 enum led_output_transfer transfer)
{
    double v;

    if (brightness > 100.0)
        brightness = 100.0;
    if (brightness < 0.0)
        brightness = 0.0;
    v = (double)(channel > 255U ? 255U : channel) * brightness / 100.0;
    if (gain < 255U)
        v = v * (double)gain / 255.0;
    if (v > 255.0)
        v = 255.0;
    if (transfer == LE_OUTPUT_TRANSFER_LINEAR)
        return v * (double)FINE_UNITS;
    return v * v / 255.0 * (double)FINE_UNITS;
}

static void smooth_bracket(const struct hardware *hw, double target,
                           unsigned int ceiling, unsigned int *below,
                           unsigned int *above)
{
    unsigned int lo, hi;

    if (target < 0.0)
        target = 0.0;
    lo = (unsigned int)target;
    if (lo >= ceiling) {
        *below = *above = ceiling;
        return;
    }
    while (lo > 0U && !fine_level_reachable(hw, lo))
        lo--;
    hi = lo + 1U;
    while (hi < ceiling && !fine_level_reachable(hw, hi))
        hi++;
    *below = lo;
    *above = hi;
}

static unsigned int smooth_floor_level(const struct hardware *hw,
                                       unsigned int fine, unsigned int code)
{
    unsigned int least = 1U;

    if (code == 0U)
        return 0U;
    if (fine > 0U)
        return fine;
    while (!fine_level_reachable(hw, least))
        least++;
    return least;
}

static void output_smooth_fine(struct daemon_context *ctx,
                               const struct led_rgb logical[RING_PIXELS],
                               double brightness,
                               enum led_output_transfer transfer)
{
    const struct led_output_calibration *cal = led_output_default_calibration();
    struct pixel fine[RING_PIXELS];
    unsigned int gains[3];
    int uniform = 1;
    size_t i, k;

    if (ctx->hw.kind != HW_IS31FL3236 || ctx->hw.is31_scaled_path[0] == '\0')
        return;
    if (ctx->output_diag.limited || ctx->output_diag.slew_limited)
        return;
    gains[0] = cal->gain_r;
    gains[1] = cal->gain_g;
    gains[2] = cal->gain_b;
    for (i = 1; i < RING_PIXELS && uniform; i++)
        uniform = logical[i].r == logical[0].r && logical[i].g == logical[0].g &&
                  logical[i].b == logical[0].b;

    for (k = 0; k < 3U; k++) {
        unsigned int lit = 0U, below, above;

        for (i = 0; i < RING_PIXELS; i++) {
            unsigned int channel = k == 0U ? logical[i].r
                                 : k == 1U ? logical[i].g : logical[i].b;
            unsigned int code = k == 0U ? ctx->rendered_pixels[i].r
                              : k == 1U ? ctx->rendered_pixels[i].g
                                        : ctx->rendered_pixels[i].b;
            double target = smooth_fine_target(channel, brightness, gains[k],
                                               transfer);
            unsigned int level;

            smooth_bracket(&ctx->hw, target, code * FINE_UNITS, &below, &above);
            if (uniform) {
                if (i == 0U)
                    lit = above == below ? 0U
                        : (unsigned int)((target - (double)below) /
                                         (double)(above - below) *
                                         RING_PIXELS + 0.5);
                level = 0U;
                {
                    size_t slot;
                    for (slot = 0; slot < RING_PIXELS; slot++)
                        if (sleep_dither_order[slot] == i)
                            break;
                    level = slot < lit ? above : below;
                }
            } else {
                level = target - (double)below <= (double)above - target
                      ? below : above;
            }
            level = smooth_floor_level(&ctx->hw, level, code);
            if (k == 0U) fine[i].r = level;
            else if (k == 1U) fine[i].g = level;
            else fine[i].b = level;
        }
    }
    memcpy(ctx->rendered_fine, fine, sizeof(fine));
}

static void output_commit_level(struct daemon_context *ctx,
                                const struct led_rgb logical[RING_PIXELS],
                                double brightness)
{
    unsigned int whole;

    if (brightness < 0.0)
        brightness = 0.0;
    if (brightness > 100.0)
        brightness = 100.0;
    whole = (unsigned int)(brightness + 0.5);
    output_render_transfer(ctx, logical, whole, LE_OUTPUT_TRANSFER_GAMMA);
    output_smooth_fine(ctx, logical, brightness, LE_OUTPUT_TRANSFER_GAMMA);
    (void)output_flush(ctx, monotonic_seconds(), 0);
}

/* Kept for the output-pacing test harness, which drives a whole-number
   frame through the same gamma route as the daemon. */
static void output_commit(struct daemon_context *ctx,
                          const struct led_rgb logical[RING_PIXELS],
                          unsigned int brightness) __attribute__((unused));
static void output_commit(struct daemon_context *ctx,
                          const struct led_rgb logical[RING_PIXELS],
                          unsigned int brightness)
{
    output_commit_level(ctx, logical, (double)brightness);
}

static void output_commit_transfer(struct daemon_context *ctx,
                                   const struct led_rgb logical[RING_PIXELS],
                                   unsigned int brightness,
                                   enum led_output_transfer transfer)
{
    if (transfer == LE_OUTPUT_TRANSFER_GAMMA) {
        output_commit_level(ctx, logical, (double)brightness);
        return;
    }
    /* Linear (music) frames: same fine-level route, following the exact
       linear target instead of the gamma-2 curve. */
    if (brightness > 100U)
        brightness = 100U;
    output_render_transfer(ctx, logical, brightness, transfer);
    output_smooth_fine(ctx, logical, (double)brightness, transfer);
    (void)output_flush(ctx, monotonic_seconds(), 0);
}

static void night_cap_pixels(const struct daemon_context *ctx,
                             struct pixel pixels[RING_PIXELS])
{
    unsigned int cap;
    unsigned int maximum;
    size_t i;

    if (!night_mode_active(&ctx->state))
        return;
    cap = (unsigned int)ctx->state.profiles[PROFILE_NIGHT].brightness;
    if (cap > 100U)
        cap = 100U;
    cap = (cap * 255U + 50U) / 100U;
    for (i = 0; i < RING_PIXELS; i++) {
        maximum = pixels[i].r;
        if (pixels[i].g > maximum)
            maximum = pixels[i].g;
        if (pixels[i].b > maximum)
            maximum = pixels[i].b;
        if (maximum > cap && maximum > 0U) {
            pixels[i].r = (pixels[i].r * cap + maximum / 2U) / maximum;
            pixels[i].g = (pixels[i].g * cap + maximum / 2U) / maximum;
            pixels[i].b = (pixels[i].b * cap + maximum / 2U) / maximum;
        }
    }
}

/* A solid colour across the ring: brightness is the colour's own master cap,
   further capped by night mode, then applied by the output stage. */
static void hardware_apply_level(struct daemon_context *ctx,
                                 const struct colour *c, double brightness)
{
    struct colour capped = night_capped(ctx, *c);
    struct led_rgb logical[RING_PIXELS];
    size_t i;

    /* night_capped() only lowers the whole-number cap; keep the fraction. */
    if (brightness > (double)capped.brightness)
        brightness = (double)capped.brightness;
    for (i = 0; i < RING_PIXELS; i++)
        logical[i] = (struct led_rgb){capped.r, capped.g, capped.b};
    output_commit_level(ctx, logical, brightness);
}

static void hardware_apply(struct daemon_context *ctx, const struct colour *c)
{
    hardware_apply_level(ctx, c, (double)c->brightness);
}

/* A logical per-pixel frame (0..255 per channel, no brightness baked in). */
static void output_logical_rgb_transfer(struct daemon_context *ctx,
                                        const struct led_rgb logical[RING_PIXELS],
                                        unsigned int brightness,
                                        enum led_output_transfer transfer)
{
    struct pixel capped[RING_PIXELS];
    struct led_rgb frame[RING_PIXELS];
    size_t i;

    for (i = 0; i < RING_PIXELS; i++)
        capped[i] = (struct pixel){logical[i].r, logical[i].g, logical[i].b};
    night_cap_pixels(ctx, capped);
    for (i = 0; i < RING_PIXELS; i++)
        frame[i] = (struct led_rgb){capped[i].r, capped[i].g, capped[i].b};
    output_commit_transfer(ctx, frame, brightness, transfer);
}

static void output_logical_rgb(struct daemon_context *ctx,
                               const struct led_rgb logical[RING_PIXELS],
                               unsigned int brightness)
{
    output_logical_rgb_transfer(ctx, logical, brightness,
                                LE_OUTPUT_TRANSFER_GAMMA);
}

/* Music frames: band levels are already perceptually shaped by the analyser,
   so they bypass the gamma-2 transfer (brightness cap, calibration, night cap
   and frame budget still apply). */
static void output_music_rgb(struct daemon_context *ctx,
                             const struct led_rgb logical[RING_PIXELS],
                             unsigned int brightness)
{
    output_logical_rgb_transfer(ctx, logical, brightness,
                                LE_OUTPUT_TRANSFER_LINEAR);
}

static void output_pixels(struct daemon_context *ctx,
                          const struct pixel logical[RING_PIXELS],
                          unsigned int brightness)
{
    struct led_rgb frame[RING_PIXELS];
    size_t i;

    for (i = 0; i < RING_PIXELS; i++)
        frame[i] = (struct led_rgb){logical[i].r, logical[i].g, logical[i].b};
    output_logical_rgb(ctx, frame, brightness);
}

static void night_schedule_tick(struct daemon_context *ctx, double now)
{
    int active = night_mode_active(&ctx->state);

    if (!ctx->night_schedule_initialized) {
        ctx->night_schedule_initialized = 1;
        ctx->night_last_active = active;
        ctx->night_next_check = ctx->state.night_enabled
                              ? now + NIGHT_POLL_MS / 1000.0 : 0.0;
        return;
    }
    if (!ctx->state.night_enabled)
        ctx->night_next_check = 0.0;
    else if (ctx->night_next_check <= 0.0)
        ctx->night_next_check = now + NIGHT_POLL_MS / 1000.0;
    if (active != ctx->night_last_active) {
        ctx->night_last_active = active;
        if (!ctx->startup_animation_active && !ctx->test_active &&
            !ctx->pattern_active && !ctx->visualizer_active &&
            !ctx->meter_active && !ctx->animation_active)
            apply_base_state(ctx, now);
    }
    if (ctx->night_next_check > 0.0 && now >= ctx->night_next_check)
        ctx->night_next_check = now + NIGHT_POLL_MS / 1000.0;
}

static int night_schedule_timeout(const struct daemon_context *ctx,
                                  double now)
{
    double remaining;
    int timeout;

    if (!ctx->state.night_enabled)
        return -1;
    if (!ctx->night_schedule_initialized || ctx->night_next_check <= now)
        return 0;
    remaining = ctx->night_next_check - now;
    timeout = (int)(remaining * 1000.0);
    if ((double)timeout < remaining * 1000.0)
        timeout++;
    if (timeout < 1)
        timeout = 1;
    return timeout > NIGHT_POLL_MS ? NIGHT_POLL_MS : timeout;
}

/* 0..1 smooth falloff: 1 at x=0, 0 at x>=1 (half a cosine). */
static double startup_soft_edge(double x)
{
    const double pi = 3.14159265358979323846;

    if (x <= 0.0)
        return 1.0;
    if (x >= 1.0)
        return 0.0;
    return 0.5 + 0.5 * sine_approx(pi * x + pi / 2.0);
}

/* Comet level of a pixel `behind` pixels behind the head (negative = ahead).
   A short soft leading edge, then a longer tail fading back to the floor. */
static double startup_comet_level(double behind)
{
    if (behind < 0.0)
        return startup_soft_edge(-behind / STARTUP_HEAD_PIXELS);
    return startup_soft_edge(behind / STARTUP_TAIL_PIXELS);
}

static void startup_comet_frame(double elapsed, struct pixel pixels[RING_PIXELS])
{
    double turns = elapsed / STARTUP_REVOLUTION_S;
    double head;
    size_t i;

    if (turns < 0.0)
        turns = 0.0;
    turns -= (double)(unsigned long)turns;
    head = turns * (double)RING_PIXELS;
    for (i = 0; i < RING_PIXELS; i++) {
        double behind = head - (double)i;
        double level;

        /* Shortest signed distance round the ring, in [-N/2, N/2). */
        while (behind >= (double)RING_PIXELS / 2.0)
            behind -= (double)RING_PIXELS;
        while (behind < -(double)RING_PIXELS / 2.0)
            behind += (double)RING_PIXELS;
        level = startup_comet_level(behind);
        pixels[i] = (struct pixel){
            0,
            (unsigned int)((double)STARTUP_FLOOR +
                           (double)(STARTUP_PEAK - STARTUP_FLOOR) * level + 0.5),
            0};
    }
}

static void apply_startup_animation(struct daemon_context *ctx, double now)
{
    struct pixel pixels[RING_PIXELS];

    startup_comet_frame(now - ctx->startup_animation_started, pixels);
    output_pixels(ctx, pixels, 100U);
}

static void stop_startup_animation(struct daemon_context *ctx)
{
    if (!ctx->startup_animation_active)
        return;
    ctx->startup_animation_active = 0;
    apply_base_state(ctx, monotonic_seconds());
    le_log_info("green startup animation complete");
}

static int contains_ci(const char *haystack, const char *needle)
{
    size_t i, j, n = strlen(needle);
    if (n == 0)
        return 1;
    for (i = 0; haystack[i] != '\0'; i++) {
        for (j = 0; j < n && haystack[i + j] != '\0' &&
                    tolower((unsigned char)haystack[i + j]) ==
                    tolower((unsigned char)needle[j]); j++) {
        }
        if (j == n)
            return 1;
    }
    return 0;
}

static void detect_sysfs(struct hardware *hw)
{
    DIR *dir;
    struct dirent *entry;
    char base[MAX_PATH];
    char path[MAX_PATH];
    char candidate[MAX_PATH];
    int have_red = 0, have_green = 0, have_blue = 0;

    dir = opendir(SYSFS_LED_DIR);
    if (dir == NULL)
        return;

    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        if (!append_path(base, sizeof(base), SYSFS_LED_DIR, entry->d_name))
            continue;

        if (!hw->has_multi &&
            append_path(path, sizeof(path), base, "multi_intensity") &&
            path_is_file(path)) {
            strncpy(hw->multi_path, path, sizeof(hw->multi_path) - 1);
            hw->multi_path[sizeof(hw->multi_path) - 1] = '\0';
            hw->has_multi = 1;
            if (append_path(path, sizeof(path), base, "brightness") &&
                path_is_file(path)) {
                strncpy(hw->brightness_path, path,
                        sizeof(hw->brightness_path) - 1);
                hw->brightness_path[sizeof(hw->brightness_path) - 1] = '\0';
            }
        }

        if (contains_ci(entry->d_name, "red") && !have_red &&
            append_path(candidate, sizeof(candidate), base, "brightness") &&
            path_is_file(candidate)) {
            strncpy(hw->red_path, candidate, sizeof(hw->red_path) - 1);
            hw->red_path[sizeof(hw->red_path) - 1] = '\0';
            have_red = 1;
        }
        if (contains_ci(entry->d_name, "green") && !have_green &&
            append_path(candidate, sizeof(candidate), base, "brightness") &&
            path_is_file(candidate)) {
            strncpy(hw->green_path, candidate, sizeof(hw->green_path) - 1);
            hw->green_path[sizeof(hw->green_path) - 1] = '\0';
            have_green = 1;
        }
        if (contains_ci(entry->d_name, "blue") && !have_blue &&
            append_path(candidate, sizeof(candidate), base, "brightness") &&
            path_is_file(candidate)) {
            strncpy(hw->blue_path, candidate, sizeof(hw->blue_path) - 1);
            hw->blue_path[sizeof(hw->blue_path) - 1] = '\0';
            have_blue = 1;
        }
    }
    closedir(dir);

    if (hw->has_multi || (have_red && have_green && have_blue)) {
        hw->kind = HW_SYSFS;
        if (hw->has_multi)
            le_log_info( "using sysfs LED backend (%s)", hw->multi_path);
        else
            le_log_info( "using sysfs individual RGB LED backend");
    } else {
        hw->multi_path[0] = '\0';
        hw->red_path[0] = '\0';
        hw->green_path[0] = '\0';
        hw->blue_path[0] = '\0';
        hw->brightness_path[0] = '\0';
    }
}

static void detect_is31(struct hardware *hw)
{
    DIR *dir;
    struct dirent *entry;
    char base[MAX_PATH];
    char frame[MAX_PATH];
    char scaled[MAX_PATH];
    char boot_animation[MAX_PATH];

    dir = opendir(SYSFS_I2C_DIR);
    if (dir == NULL)
        return;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        if (!append_path(base, sizeof(base), SYSFS_I2C_DIR, entry->d_name) ||
            !append_path(frame, sizeof(frame), base, "frame") ||
            !append_path(boot_animation, sizeof(boot_animation), base,
                         "boot_animation") ||
            !path_is_file(frame) || !path_is_file(boot_animation))
            continue;
        /* Same-size MAX_PATH buffers, NUL-terminated by append_path(). */
        memcpy(hw->is31_frame_path, frame, sizeof(hw->is31_frame_path));
        hw->is31_scaled_path[0] = '\0';
        if (append_path(scaled, sizeof(scaled), base, "scaled_frame") &&
            path_is_file(scaled))
            memcpy(hw->is31_scaled_path, scaled, sizeof(hw->is31_scaled_path));
        memcpy(hw->is31_boot_animation_path, boot_animation,
               sizeof(hw->is31_boot_animation_path));
        hw->kind = HW_IS31FL3236;
        le_log_info("using IS31FL3236 LED backend (%s%s)", frame,
                    hw->is31_scaled_path[0] ? ", current-scaled levels" : "");
        break;
    }
    closedir(dir);
}

#ifdef LE_LEDD_TARGET
int le_ledd_detect_sysfs(struct hardware *hw)
{
    detect_sysfs(hw);
    return hw->kind == HW_SYSFS;
}

int le_ledd_detect_is31(struct hardware *hw)
{
    detect_is31(hw);
    return hw->kind == HW_IS31FL3236;
}
#endif

static int hardware_claim(const struct hardware *hw)
{
    if (hw->kind != HW_IS31FL3236)
        return 0;
    /* The kernel driver owns the ring's boot chase until this write. */
    if (write_text_file(hw->is31_boot_animation_path, "0\n") != 0) {
        le_log_error("could not stop IS31FL3236 boot animation");
        return -1;
    }
    le_log_info("LED boot-animation handover complete");
    return 0;
}

static int detect_i2c(void)
{
    static const unsigned int addresses[] = {
        0x32, 0x33, 0x34, 0x35, 0x60, 0x61, 0x62, 0x63, 0x64, 0x65,
        0x66, 0x67
    };
    char path[64];
    size_t i;
    int bus;

    for (bus = 0; bus < 32; bus++) {
        int fd;
        int address_selected = 0;
        snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
        fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;
        for (i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
            if (ioctl(fd, I2C_SLAVE, addresses[i]) == 0) {
                address_selected = 1;
                break;
            }
        }
        close(fd);
        if (address_selected) {
            le_log_info( "I2C bus %d is accessible", bus);
            le_log_info( "I2C LED driver not yet identified");
            return 1;
        }
    }
    return 0;
}

static void hardware_detect(struct hardware *hw, int force_stub)
{
    memset(hw, 0, sizeof(*hw));
    hw->kind = HW_STUB;
    if (force_stub) {
        le_log_warn( "LED stub backend forced by command line");
        return;
    }

#ifdef LE_LEDD_TARGET
    le_target_led_detect(hw);
    if (hw->kind == HW_IS31FL3236 || hw->kind == HW_SYSFS)
        return;
#else
    detect_sysfs(hw);
    if (hw->kind == HW_SYSFS)
        return;

    detect_is31(hw);
    if (hw->kind == HW_IS31FL3236)
        return;
#endif

    if (detect_i2c()) {
        hw->kind = HW_I2C_STUB;
        return;
    }
    le_log_warn( "no LED hardware found; using in-memory stub backend");
}

/* ----------------------------- JSON parser ------------------------------ */

static const char *json_skip_ws(const char *p)
{
    while (*p != '\0' && isspace((unsigned char)*p))
        p++;
    return p;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static const char *json_string(const char *p, char *out, size_t out_size,
                               const char **endp)
{
    size_t used = 0;
    if (*p != '"')
        return NULL;
    p++;
    while (*p != '\0' && *p != '"') {
        unsigned int value = 0;
        char c = *p++;
        if (c == '\\') {
            c = *p++;
            if (c == 'u') {
                int i, digit;
                for (i = 0; i < 4; i++) {
                    digit = hex_digit(*p++);
                    if (digit < 0)
                        return NULL;
                    value = (value << 4) | (unsigned int)digit;
                }
                c = value < 128U ? (char)value : '?';
            } else {
                switch (c) {
                case '"': case '\\': case '/': break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                default: return NULL;
                }
            }
        } else if ((unsigned char)c < 0x20U) {
            return NULL;
        }
        if (out != NULL && out_size > 1 && used + 1 < out_size)
            out[used] = c;
        used++;
    }
    if (*p != '"')
        return NULL;
    if (out != NULL && out_size > 0) {
        size_t at = used < out_size ? used : out_size - 1;
        out[at] = '\0';
    }
    p++;
    if (endp != NULL)
        *endp = p;
    return p;
}

static const char *json_skip_value(const char *p, unsigned int depth)
{
    char ignored[2];
    if (depth > 32)
        return NULL;
    p = json_skip_ws(p);
    if (*p == '"')
        return json_string(p, ignored, sizeof(ignored), NULL);
    if (*p == '{' || *p == '[') {
        char opening = *p++;
        char closing = opening == '{' ? '}' : ']';
        p = json_skip_ws(p);
        if (*p == closing)
            return p + 1;
        for (;;) {
            if (opening == '{') {
                if (*p != '"')
                    return NULL;
                p = json_string(p, ignored, sizeof(ignored), NULL);
                if (p == NULL)
                    return NULL;
                p = json_skip_ws(p);
                if (*p++ != ':')
                    return NULL;
            }
            p = json_skip_value(p, depth + 1);
            if (p == NULL)
                return NULL;
            p = json_skip_ws(p);
            if (*p == closing)
                return p + 1;
            if (*p++ != ',')
                return NULL;
            p = json_skip_ws(p);
        }
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        if (*p == '-')
            p++;
        if (*p == '0')
            p++;
        else {
            if (*p < '1' || *p > '9')
                return NULL;
            while (*p >= '0' && *p <= '9')
                p++;
        }
        if (*p == '.') {
            p++;
            if (*p < '0' || *p > '9')
                return NULL;
            while (*p >= '0' && *p <= '9')
                p++;
        }
        if (*p == 'e' || *p == 'E') {
            p++;
            if (*p == '+' || *p == '-')
                p++;
            if (*p < '0' || *p > '9')
                return NULL;
            while (*p >= '0' && *p <= '9')
                p++;
        }
        return p;
    }
    if (strncmp(p, "true", 4) == 0 || strncmp(p, "null", 4) == 0)
        return p + 4;
    if (strncmp(p, "false", 5) == 0)
        return p + 5;
    return NULL;
}

static int json_object_find(struct json_span object, const char *wanted,
                            struct json_span *value)
{
    const char *p = json_skip_ws(object.start);
    char key[64];
    if (p == NULL || *p++ != '{')
        return -1;
    p = json_skip_ws(p);
    if (*p == '}')
        return 0;
    for (;;) {
        const char *after_key;
        const char *start;
        const char *end;
        if (*p != '"')
            return -1;
        after_key = json_string(p, key, sizeof(key), &p);
        if (after_key == NULL)
            return -1;
        p = json_skip_ws(p);
        if (*p++ != ':')
            return -1;
        p = json_skip_ws(p);
        start = p;
        end = json_skip_value(p, 0);
        if (end == NULL)
            return -1;
        if (strcmp(key, wanted) == 0) {
            value->start = start;
            value->end = end;
            return 1;
        }
        p = json_skip_ws(end);
        if (*p == '}')
            return 0;
        if (*p++ != ',')
            return -1;
        p = json_skip_ws(p);
    }
}

static int json_span_is_object(struct json_span value)
{
    const char *p = json_skip_ws(value.start);
    return p < value.end && *p == '{';
}

static int json_get_string(struct json_span object, const char *name,
                           char *out, size_t out_size)
{
    struct json_span value;
    const char *end;
    int found = json_object_find(object, name, &value);
    if (found != 1)
        return -1;
    if (json_string(value.start, out, out_size, &end) == NULL ||
        json_skip_ws(end) != value.end)
        return -1;
    return 0;
}

static int json_get_boolean(struct json_span object, const char *name,
                            int *out)
{
    struct json_span value;
    const char *start;
    size_t length;
    int found = json_object_find(object, name, &value);
    if (found != 1)
        return -1;
    start = json_skip_ws(value.start);
    length = (size_t)(value.end - start);
    if (length == 4 && !strncmp(start, "true", 4))
        *out = 1;
    else if (length == 5 && !strncmp(start, "false", 5))
        *out = 0;
    else
        return -1;
    return 0;
}

static int json_get_unsigned(struct json_span object, const char *name,
                             unsigned long *out)
{
    struct json_span value;
    char number[64];
    size_t length;
    char *end;
    unsigned long result;
    int found = json_object_find(object, name, &value);
    if (found != 1)
        return -1;
    length = (size_t)(value.end - value.start);
    if (length == 0 || length >= sizeof(number))
        return -1;
    memcpy(number, value.start, length);
    number[length] = '\0';
    if (number[0] == '-')
        return -1;
    errno = 0;
    result = strtoul(number, &end, 10);
    if (errno == ERANGE || end == number || *end != '\0')
        return -1;
    *out = result;
    return 0;
}

static int parse_request(const char *text, struct request *request)
{
    struct json_span root, value;
    const char *end;
    unsigned long number;

    memset(request, 0, sizeof(*request));
    root.start = json_skip_ws(text);
    end = json_skip_value(root.start, 0);
    if (end == NULL || *json_skip_ws(end) != '\0')
        return -1;
    root.end = end;

    if (json_get_unsigned(root, "v", &number) != 0 || number != 1)
        return -1;
    if (json_get_unsigned(root, "id", &request->id) != 0)
        return -1;
    if (json_get_string(root, "cmd", request->command,
                        sizeof(request->command)) != 0)
        return -1;
    if (json_object_find(root, "args", &value) == 1) {
        if (!json_span_is_object(value))
            return -1;
        request->args = value;
        request->have_args = 1;
    }
    request->version = (int)number;
    return 0;
}

static int get_arg_unsigned(const struct request *request, const char *name,
                            unsigned int *out, unsigned int max)
{
    unsigned long value;
    if (!request->have_args ||
        json_get_unsigned(request->args, name, &value) != 0 || value > max)
        return -1;
    *out = (unsigned int)value;
    return 0;
}

static int get_arg_owner(const struct request *request, char owner[32])
{
    char parsed[64];
    size_t i;

    if (!request->have_args ||
        json_get_string(request->args, "owner", parsed, sizeof(parsed)) != 0 ||
        parsed[0] == '\0' || strlen(parsed) > 31)
        return -1;
    for (i = 0; parsed[i] != '\0'; i++) {
        unsigned char c = (unsigned char)parsed[i];
        if (!isalnum(c) && c != '_' && c != '-')
            return -1;
    }
    memcpy(owner, parsed, i + 1);
    return 0;
}

static int get_arg_levels(const struct request *request,
                          unsigned int levels[RING_PIXELS])
{
    char text[64];
    size_t i;

    if (!request->have_args ||
        json_get_string(request->args, "levels", text, sizeof(text)) != 0 ||
        strlen(text) != RING_PIXELS * 2)
        return -1;
    for (i = 0; i < RING_PIXELS; i++) {
        int high = hex_digit(text[i * 2]);
        int low = hex_digit(text[i * 2 + 1]);
        if (high < 0 || low < 0)
            return -1;
        levels[i] = (unsigned int)((high << 4) | low);
    }
    return 0;
}

static int get_arg_profile_field(const struct request *request,
                                  const char *field, int *profile)
{
    char name[32];
    int i;
    if (!request->have_args ||
        json_get_string(request->args, field, name, sizeof(name)) != 0)
        return -1;
    for (i = 0; i < PROFILE_COUNT; i++) {
        if (strcmp(name, profile_names[i]) == 0) {
            *profile = i;
            return 0;
        }
    }
    return -1;
}

static int get_arg_profile(const struct request *request, int *profile)
{
    return get_arg_profile_field(request, "name", profile);
}

/* ----------------------------- State storage ---------------------------- */

static void default_state(struct led_state *state)
{
    memset(state, 0, sizeof(*state));
    state->boot.r = 0;
    state->boot.g = 96;
    state->boot.b = 255;
    state->boot.brightness = 100;
    state->current = state->boot;

    state->profiles[PROFILE_LISTENING] = (struct colour){72, 185, 255, 100};
    state->profiles[PROFILE_THINKING] = (struct colour){168, 115, 239, 100};
    state->profiles[PROFILE_ERROR] = (struct colour){239, 80, 80, 100};
    state->profiles[PROFILE_DND] = (struct colour){190, 35, 35, 100};
    /* Deep red at low brightness: red preserves dark adaptation, and 12%
       is legible in a dark room without lighting it. */
    state->profiles[PROFILE_NIGHT] = (struct colour){255, 40, 0, 12};
    state->night_enabled = 0;
    state->night_start_minute = 22 * 60;
    state->night_end_minute = 7 * 60;
    /* A resting ring shows the dim green front indicator by default (#110);
       events light the ring and it returns to the indicator. */
    state->idle_mode = IDLE_MODE_INDICATOR;
    /* Sleep light defaults: off, a dark-room-deep red at low brightness. */
    state->sleep_mode = SLEEP_MODE_OFF;
    state->sleep_brightness = 8U;
    state->sleep_period_ms = 8000U;
    state->sleep_timer_minutes = 0;
    state->sleep_restore_on_boot = 0;
}

static void read_colour(struct json_span object, struct colour *colour,
                        int require_brightness)
{
    unsigned int value;
    if (get_arg_unsigned(&(struct request){.args = object, .have_args = 1},
                         "r", &value, 255) == 0)
        colour->r = value;
    if (get_arg_unsigned(&(struct request){.args = object, .have_args = 1},
                         "g", &value, 255) == 0)
        colour->g = value;
    if (get_arg_unsigned(&(struct request){.args = object, .have_args = 1},
                         "b", &value, 255) == 0)
        colour->b = value;
    if (require_brightness &&
        get_arg_unsigned(&(struct request){.args = object, .have_args = 1},
                         "brightness", &value, 100) == 0)
        colour->brightness = value;
}

static void load_state(struct led_state *state)
{
    int fd;
    ssize_t n;
    char text[LE_ADAPTER_MSG_MAX + 1];
    struct json_span root, object;
    size_t i;

    fd = open(STATE_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        /* Carry a device forward from the old ramdisk location once; it is
           read-only here and the next save writes to the persistent path. */
        fd = open(LEGACY_STATE_PATH, O_RDONLY | O_CLOEXEC);
        if (fd >= 0)
            le_log_info("ledd: loading LED state from the legacy path");
    }
    if (fd < 0)
        return;
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0 || (size_t)n >= sizeof(text) - 1)
        return;
    text[n] = '\0';
    root.start = json_skip_ws(text);
    root.end = json_skip_value(root.start, 0);
    if (root.end == NULL || *json_skip_ws(root.end) != '\0' ||
        !json_span_is_object(root))
        return;

    if (json_object_find(root, "boot_profile", &object) == 1 &&
        json_span_is_object(object)) {
        read_colour(object, &state->boot, 1);
    }
    if (json_object_find(root, "current", &object) == 1 &&
        json_span_is_object(object)) {
        read_colour(object, &state->current, 1);
    }
    {
        struct request r = { .args = root, .have_args = 1 };
        unsigned int v;

        if (get_arg_unsigned(&r, "listening_direction", &v, 1) == 0)
            state->listening_direction = (int)v;
    }
    if (json_object_find(root, "night", &object) == 1 &&
        json_span_is_object(object)) {
        struct request r = { .args = object, .have_args = 1 };
        unsigned int v;

        if (get_arg_unsigned(&r, "enabled", &v, 1) == 0)
            state->night_enabled = (int)v;
        if (get_arg_unsigned(&r, "start_minute", &v, 1439) == 0)
            state->night_start_minute = (int)v;
        if (get_arg_unsigned(&r, "end_minute", &v, 1439) == 0)
            state->night_end_minute = (int)v;
    }
    if (json_object_find(root, "profiles", &object) == 1 &&
        json_span_is_object(object)) {
        for (i = 0; i < PROFILE_COUNT; i++) {
            struct json_span profile;
            if (json_object_find(object, profile_names[i], &profile) == 1 &&
                json_span_is_object(profile)) {
                read_colour(profile, &state->profiles[i], 1);
            }
        }
    }
    {
        unsigned int mode = (unsigned int)IDLE_MODE_INDICATOR, policy = 0U;

        if (json_object_find(root, "idle", &object) == 1 &&
            json_span_is_object(object)) {
            struct request r = { .args = object, .have_args = 1 };
            unsigned int v;
            if (get_arg_unsigned(&r, "mode", &v, IDLE_MODE_AURORA) == 0)
                mode = v;
            if (get_arg_unsigned(&r, "policy", &v, 0xffffU) == 0)
                policy = v;
            if (get_arg_unsigned(&r, "auto_off_minutes", &v, 60U) == 0 &&
                idle_auto_off_minutes_valid(v))
                state->idle_auto_off_minutes = (int)v;
        }
        if (policy >= IDLE_POLICY_VERSION) {
            state->idle_mode = (int)mode;
        } else {
            /* Upgrade: the stored mode (if any) was chosen under the old
               always-on or dark default; adopt the green front indicator. */
            state->idle_mode = IDLE_MODE_INDICATOR;
            state->idle_policy_upgraded = 1;
        }
    }
    if (json_object_find(root, "sleep", &object) == 1 &&
        json_span_is_object(object)) {
        struct request r = { .args = object, .have_args = 1 };
        unsigned int v;
        if (get_arg_unsigned(&r, "mode", &v, SLEEP_MODE_PULSE) == 0)
            state->sleep_mode = (int)v;
        if (get_arg_unsigned(&r, "brightness", &v, SLEEP_BRIGHTNESS_MAX) == 0)
            state->sleep_brightness = v;
        if (get_arg_unsigned(&r, "period_ms", &v, SLEEP_PERIOD_MAX_MS) == 0 &&
            v >= SLEEP_PERIOD_MIN_MS)
            state->sleep_period_ms = v;
        if (get_arg_unsigned(&r, "timer_minutes", &v,
                             (unsigned int)SLEEP_TIMER_MAX_MINUTES) == 0)
            state->sleep_timer_minutes = (int)v;
        if (get_arg_unsigned(&r, "restore_on_boot", &v, 1) == 0)
            state->sleep_restore_on_boot = (int)v;
    }
}

static int persist_state(const struct led_state *state);

/* Write an upgraded idle policy back once, so the reset happens on the first
   boot of the new release only.  A failed write is retried on the next boot;
   the in-memory mode is already the indicator either way. */
static void finish_idle_policy_upgrade(struct led_state *state)
{
    if (!state->idle_policy_upgraded)
        return;
    if (persist_state(state) == 0) {
        state->idle_policy_upgraded = 0;
        le_log_info("ledd: idle ring reset to the green indicator for this release");
    } else {
        le_log_warn("ledd: idle ring upgrade not persisted; will retry next boot");
    }
}

static int persist_state(const struct led_state *state)
{
    /* The persistent config directory exists on a provisioned device, but
       create it rather than losing the first save if it does not. */
    (void)mkdir("/data/libreecho", 0755);
    (void)mkdir("/data/libreecho/config", 0755);

    char text[4096];
    char temp_path[MAX_PATH];
    int n, fd;
    size_t i;

    n = snprintf(text, sizeof(text),
        "{\"current\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u},"
        "\"boot_profile\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u},"
        "\"night\":{\"enabled\":%d,\"start_minute\":%d,\"end_minute\":%d},"
        "\"idle\":{\"mode\":%d,\"policy\":%u,\"auto_off_minutes\":%d},"
        "\"sleep\":{\"mode\":%d,\"brightness\":%u,\"period_ms\":%u,"
        "\"timer_minutes\":%d,\"restore_on_boot\":%d},"
        "\"listening_direction\":%d,"
        "\"profiles\":{",
        state->current.r, state->current.g, state->current.b,
        state->current.brightness, state->boot.r, state->boot.g, state->boot.b,
        state->boot.brightness, state->night_enabled,
        state->night_start_minute, state->night_end_minute,
        state->idle_mode, IDLE_POLICY_VERSION, state->idle_auto_off_minutes,
        state->sleep_mode,
        state->sleep_brightness, state->sleep_period_ms,
        state->sleep_timer_minutes, state->sleep_restore_on_boot,
        state->listening_direction);
    if (n < 0 || (size_t)n >= sizeof(text))
        return -1;
    for (i = 0; i < PROFILE_COUNT; i++) {
        int added = snprintf(text + n, sizeof(text) - (size_t)n,
            "%s\"%s\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u}",
            i == 0 ? "" : ",", profile_names[i], state->profiles[i].r,
            state->profiles[i].g, state->profiles[i].b,
            state->profiles[i].brightness);
        if (added < 0 || (size_t)added >= sizeof(text) - (size_t)n)
            return -1;
        n += added;
    }
    if ((size_t)n + 3 >= sizeof(text))
        return -1;
    text[n++] = '}';
    text[n++] = '}';
    text[n] = '\0';

    /*
     * A fixed temporary name, not one suffixed with the pid.  The data
     * contract that guards /data matches file names exactly, so a uniquely
     * named leftover from an interrupted save would be an unknown file and
     * would block every service at the next boot.  There is a single writer
     * here, so a constant name is safe and always recognisable.
     */
    snprintf(temp_path, sizeof(temp_path), "%s.tmp", STATE_PATH);
    fd = open(temp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        le_log_warn( "cannot persist LED state at %s: %s",
                    STATE_PATH, strerror(errno));
        return -1;
    }
    if (write_all_fd(fd, text, strlen(text)) != 0 || fsync(fd) != 0 ||
        close(fd) != 0 || rename(temp_path, STATE_PATH) != 0) {
        le_log_warn( "atomic LED state write failed: %s",
                    strerror(errno));
        close(fd);
        unlink(temp_path);
        return -1;
    }
    return 0;
}

/* --------------------------- Protocol and loop -------------------------- */

static int response_escape(char *out, size_t size, const char *text)
{
    size_t used = 0;
    while (*text != '\0' && used + 2 < size) {
        unsigned char c = (unsigned char)*text++;
        if (c == '"' || c == '\\') {
            if (used + 2 >= size)
                return -1;
            out[used++] = '\\';
            out[used++] = (char)c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (used + 2 >= size)
                return -1;
            out[used++] = '\\';
            out[used++] = c == '\n' ? 'n' : c == '\r' ? 'r' : 't';
        } else if (c < 0x20U) {
            if (used + 6 >= size)
                return -1;
            used += (size_t)snprintf(out + used, size - used, "\\u%04x", c);
        } else {
            out[used++] = (char)c;
        }
    }
    if (*text != '\0' || used >= size)
        return -1;
    out[used] = '\0';
    return (int)used;
}

static int send_all(int fd, const char *buffer, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = send(fd, buffer + done, length - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = {fd, POLLOUT, 0};
            if (poll(&pfd, 1, 1000) <= 0)
                return -1;
            continue;
        }
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int send_response(int fd, unsigned long id, int ok, const char *data,
                         const char *error)
{
    char escaped[256];
    char response[LE_ADAPTER_MSG_MAX + 1];
    int n;

    if (ok) {
        n = snprintf(response, sizeof(response),
                     "{\"v\":1,\"id\":%lu,\"ok\":true,\"data\":%s}\n",
                     id, data != NULL ? data : "{}");
    } else {
        if (response_escape(escaped, sizeof(escaped),
                            error != NULL ? error : "request rejected") < 0)
            return -1;
        n = snprintf(response, sizeof(response),
                     "{\"v\":1,\"id\":%lu,\"ok\":false,\"error\":\"%s\"}\n",
                     id, escaped);
    }
    if (n < 0 || (size_t)n >= sizeof(response))
        return -1;
    return send_all(fd, response, (size_t)n);
}

static void apply_animated(struct daemon_context *ctx, double now)
{
    struct colour output = ctx->state.current;
    double phase = (now - ctx->animation_started) * 0.5;
    double wave;
    double multiplier;

    while (phase >= 1.0)
        phase -= 1.0;
    wave = 0.5 + 0.5 * sine_approx(phase * 6.28318530717958647692);
    multiplier = 0.30 + 0.70 * wave;
    hardware_apply_level(ctx, &output,
                         (double)ctx->state.current.brightness * multiplier);
}

static unsigned int visualizer_energy(unsigned int level)
{
    /* A gentle linear/quadratic blend keeps quiet detail without clipping. */
    return (level * level + 255U * level + 255U) / 510U;
}

static unsigned int group_delta(unsigned int a, unsigned int b)
{
    return a > b ? a - b : b - a;
}

static void pixel_add_scaled(struct pixel *pixel,
                             unsigned int r, unsigned int g, unsigned int b,
                             unsigned int scale)
{
    unsigned int add;

    add = r * scale / 255U;
    pixel->r = pixel->r + add > 255U ? 255U : pixel->r + add;
    add = g * scale / 255U;
    pixel->g = pixel->g + add > 255U ? 255U : pixel->g + add;
    add = b * scale / 255U;
    pixel->b = pixel->b + add > 255U ? 255U : pixel->b + add;
}

static void trigger_visualizer_rhythm(struct daemon_context *ctx,
                                      double now,
                                      unsigned int onset,
                                      unsigned int low_delta,
                                      unsigned int mid_delta,
                                      unsigned int high_delta)
{
    unsigned int pulse;
    unsigned int step = 1;

    if (now < ctx->visualizer_rhythm_ready_at || onset < 30U)
        return;

    if (high_delta > low_delta + 18U && high_delta > mid_delta)
        step = 2U;
    else if (mid_delta > low_delta + 14U && mid_delta >= high_delta)
        step = 1U;
    else if (low_delta > mid_delta + high_delta / 2U)
        step = 3U;

    ctx->visualizer_rhythm_step =
        (ctx->visualizer_rhythm_step + step) % RING_PIXELS;
    pulse = onset * 4U;
    if (high_delta > low_delta && high_delta > mid_delta)
        pulse += 24U;
    else if (mid_delta > low_delta)
        pulse += 16U;
    if (pulse > 170U)
        pulse = 170U;
    if (pulse > ctx->visualizer_rhythm_pulse)
        ctx->visualizer_rhythm_pulse = pulse;
    ctx->visualizer_rhythm_ready_at = now + VISUALIZER_RHYTHM_COOLDOWN_SECONDS;
}

static unsigned int visualizer_fall(unsigned int value, unsigned int per_step,
                                    double steps)
{
    double fall = (double)per_step * steps + 0.5;

    return (double)value > fall ? value - (unsigned int)fall : 0U;
}

/* Release beat/pulse/impact by the time elapsed since the last decay. */
static void visualizer_decay(struct daemon_context *ctx, double now)
{
    double elapsed = now - ctx->visualizer_decay_at;
    double steps;

    if (elapsed <= 0.0)
        return;
    ctx->visualizer_decay_at = now;
    if (elapsed > 0.5)
        elapsed = 0.5;
    steps = elapsed * 1000.0 / VISUALIZER_DECAY_STEP_MS;
    ctx->visualizer_beat = visualizer_fall(ctx->visualizer_beat, 14U, steps);
    ctx->visualizer_rhythm_pulse =
        visualizer_fall(ctx->visualizer_rhythm_pulse, 18U, steps);
    ctx->visualizer_impact = visualizer_fall(ctx->visualizer_impact, 12U, steps);
}

/*
 * Legacy v1 major music FX triggers are intentionally absent (UI#65).
 *
 * The compatibility path keeps compatible rendering -- the twelve-level
 * spectrum, the rhythm step/pulse, the beat halo, mood palettes and output
 * priority -- but it may not start a major overlay.  A generic transient
 * overlay cannot meet the structural (feature-vector) confidence bar the v2
 * director requires, and a purely elapsed-time or cooldown-expiry effect is
 * exactly the forbidden decoration.  Major transitions therefore live only in
 * the v2 director/render path (#64, #65).
 */
static int classify_visualizer_mood(unsigned int energy, unsigned int flux,
                                    unsigned int low, unsigned int mid,
                                    unsigned int high)
{
    /*
     * This is intentionally an acoustic mood estimate, not a genre claim.
     * Sustained high energy plus transients or a bright spectrum reads as
     * intense; quieter, low-flux material reads as calm.
     */
    if (energy >= 178U ||
        (energy >= 132U &&
         (flux >= 9U || mid + high / 2U > low + 18U)))
        return VISUALIZER_MOOD_INTENSE;
    if (energy >= 88U || flux >= 13U ||
        (energy >= 70U && high > low + 26U))
        return VISUALIZER_MOOD_ENERGETIC;
    if (energy <= 68U && flux <= 7U)
        return VISUALIZER_MOOD_CALM;
    return VISUALIZER_MOOD_BALANCED;
}

static void update_visualizer_mood(struct daemon_context *ctx,
                                   const unsigned int levels[RING_PIXELS],
                                   int first_frame)
{
    unsigned int energy = 0, low = 0, mid = 0, high = 0, flux = 0;
    int candidate;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++) {
        energy += levels[i];
        if (i < 4)
            low += levels[i];
        else if (i < 9)
            mid += levels[i];
        else
            high += levels[i];
        if (!first_frame && levels[i] > ctx->visualizer_levels[i])
            flux += levels[i] - ctx->visualizer_levels[i];
    }
    energy /= RING_PIXELS;
    low /= 4U;
    mid /= 5U;
    high /= 3U;
    flux /= RING_PIXELS;

    if (first_frame) {
        ctx->visualizer_energy_ema = energy;
        ctx->visualizer_flux_ema = flux;
    } else {
        ctx->visualizer_energy_ema =
            (ctx->visualizer_energy_ema * 3U + energy + 2U) / 4U;
        ctx->visualizer_flux_ema =
            (ctx->visualizer_flux_ema * 2U + flux + 1U) / 3U;
    }

    candidate = classify_visualizer_mood(ctx->visualizer_energy_ema,
                                         ctx->visualizer_flux_ema,
                                         low, mid, high);
    if (first_frame) {
        ctx->visualizer_mood = candidate;
        ctx->visualizer_mood_candidate = candidate;
        ctx->visualizer_mood_candidate_frames = 0;
    } else if (candidate == ctx->visualizer_mood) {
        ctx->visualizer_mood_candidate = candidate;
        ctx->visualizer_mood_candidate_frames = 0;
    } else if (candidate != ctx->visualizer_mood_candidate) {
        ctx->visualizer_mood_candidate = candidate;
        ctx->visualizer_mood_candidate_frames = 1;
    } else if (++ctx->visualizer_mood_candidate_frames >= 3U) {
        ctx->visualizer_mood = candidate;
        ctx->visualizer_mood_candidate_frames = 0;
    }

    if (flux * 3U > ctx->visualizer_impact) {
        ctx->visualizer_impact = flux * 3U;
        if (ctx->visualizer_impact > 100U)
            ctx->visualizer_impact = 100U;
    }
}

static void apply_visualizer(struct daemon_context *ctx, double now)
{
    static const struct pixel palettes[VISUALIZER_MOOD_COUNT][RING_PIXELS + 1] = {
        {
            {20, 118, 188}, {16, 158, 214}, {18, 190, 198},
            {42, 210, 176}, {80, 215, 178}, {72, 186, 224},
            {68, 138, 238}, {92, 104, 232}, {124, 92, 224},
            {142, 108, 220}, {96, 128, 230}, {46, 154, 222},
            {20, 118, 188}
        },
        {
            {255, 150, 28}, {245, 200, 34}, {136, 224, 54},
            {34, 218, 126}, {16, 196, 188}, {20, 150, 242},
            {62, 96, 244}, {126, 72, 238}, {202, 54, 218},
            {244, 56, 154}, {255, 76, 78}, {255, 112, 38},
            {255, 150, 28}
        },
        {
            {255, 42, 132}, {255, 54, 64}, {255, 142, 22},
            {250, 224, 28}, {74, 236, 54}, {16, 226, 166},
            {14, 196, 246}, {26, 108, 255}, {112, 52, 255},
            {214, 38, 246}, {255, 32, 190}, {255, 34, 104},
            {255, 42, 132}
        },
        {
            {255, 18, 8}, {255, 54, 8}, {255, 102, 8},
            {255, 162, 12}, {255, 74, 8}, {238, 24, 10},
            {206, 8, 20}, {255, 14, 54}, {218, 12, 86},
            {255, 28, 34}, {255, 72, 10}, {255, 30, 8},
            {255, 18, 8}
        }
    };
    static const double drift_rates[VISUALIZER_MOOD_COUNT] =
        {0.10, 0.22, 0.48, 0.78};
    const struct pixel *palette = palettes[ctx->visualizer_mood];
    struct pixel pixels[RING_PIXELS];
    double drift_phase = (now - ctx->visualizer_started) *
                         drift_rates[ctx->visualizer_mood];
    unsigned int drift;
    unsigned int average = 0;
    unsigned int base;
    unsigned int pulse;
    size_t i;

    visualizer_decay(ctx, now);
    pulse = ctx->visualizer_rhythm_pulse;
    for (i = 0; i < RING_PIXELS; i++)
        average += ctx->visualizer_smoothed[i];
    average /= RING_PIXELS;
    base = 10U + average / 5U;
    if (ctx->visualizer_mood >= VISUALIZER_MOOD_ENERGETIC)
        base += 10U;
    if (ctx->visualizer_mood == VISUALIZER_MOOD_INTENSE)
        base += 8U;

    while (drift_phase >= 1.0)
        drift_phase -= 1.0;
    drift = (unsigned int)((0.5 + 0.5 *
                            sine_approx(drift_phase *
                                        6.28318530717958647692)) * 48.0);
    for (i = 0; i < RING_PIXELS; i++) {
        unsigned int position =
            (i + RING_PIXELS - ctx->visualizer_rhythm_step) % RING_PIXELS;
        unsigned int band_energy =
            visualizer_energy(ctx->visualizer_smoothed[i]);
        unsigned int motif;
        unsigned int energy;
        unsigned int r, g, b;

        position %= 4U;
        motif = position == 0U ? 112U :
                position == 1U ? 62U :
                position == 3U ? 44U : 20U;
        r = (palette[i].r * (255U - drift) +
             palette[i + 1].r * drift + 127U) / 255U;
        g = (palette[i].g * (255U - drift) +
             palette[i + 1].g * drift + 127U) / 255U;
        b = (palette[i].b * (255U - drift) +
             palette[i + 1].b * drift + 127U) / 255U;
        energy = base + band_energy / 3U + motif * average / 255U +
                 motif * pulse / 128U;
        if (energy > 255U)
            energy = 255U;
        pixels[i].r = (r * energy * ctx->visualizer_brightness + 12750U) /
                      25500U;
        pixels[i].g = (g * energy * ctx->visualizer_brightness + 12750U) /
                      25500U;
        pixels[i].b = (b * energy * ctx->visualizer_brightness + 12750U) /
                      25500U;
        if (ctx->visualizer_impact > 0) {
            unsigned int impact = ctx->visualizer_impact *
                                  ctx->visualizer_brightness / 100U;
            pixels[i].r = pixels[i].r + r * impact / 510U > 255U
                        ? 255U : pixels[i].r + r * impact / 510U;
            pixels[i].g = pixels[i].g + g * impact / 510U > 255U
                        ? 255U : pixels[i].g + g * impact / 510U;
            pixels[i].b = pixels[i].b + b * impact / 510U > 255U
                        ? 255U : pixels[i].b + b * impact / 510U;
        }
    }

    /* A decaying halo follows full-spectrum rhythm hits, not just bass. */
    if (ctx->visualizer_beat > 0) {
        static const unsigned int accent_offsets[] = {0, 1, 11, 2, 10};
        static const unsigned int accent_weights[] = {100, 58, 50, 26, 22};
        for (i = 0; i < sizeof(accent_offsets) / sizeof(accent_offsets[0]); i++) {
            unsigned int at = (ctx->visualizer_rhythm_step +
                               accent_offsets[i]) % RING_PIXELS;
            unsigned int accent = ctx->visualizer_beat *
                                  accent_weights[i] *
                                  ctx->visualizer_brightness / 10000U;
            pixels[at].r = pixels[at].r + accent > 255U
                         ? 255U : pixels[at].r + accent;
            pixels[at].g = pixels[at].g + accent / 3U > 255U
                         ? 255U : pixels[at].g + accent / 3U;
        }
    }
    if (ctx->visualizer_fx_frames > 0) {
        unsigned int total = ctx->visualizer_fx_kind == 4U ? 10U : 5U;
        unsigned int age = total > ctx->visualizer_fx_frames
                         ? total - ctx->visualizer_fx_frames : 0U;
        unsigned int strength = ctx->visualizer_fx_kind == 4U
                              ? 132U - age * 10U
                              : 150U - age * 24U;
        unsigned int head = (ctx->visualizer_fx_phase + age) % RING_PIXELS;

        if (ctx->visualizer_fx_kind == 4U) {
            pixel_add_scaled(&pixels[head], 245U, 255U, 255U, strength);
            pixel_add_scaled(&pixels[(head + 11U) % RING_PIXELS],
                             40U, 190U, 255U, strength * 3U / 4U);
            pixel_add_scaled(&pixels[(head + 10U) % RING_PIXELS],
                             90U, 80U, 255U, strength / 2U);
            pixel_add_scaled(&pixels[(head + 9U) % RING_PIXELS],
                             255U, 70U, 190U, strength / 4U);
        } else if (ctx->visualizer_fx_kind == 2U) {
            pixel_add_scaled(&pixels[head], 255U, 230U, 120U, strength);
            pixel_add_scaled(&pixels[(head + 6U) % RING_PIXELS],
                             80U, 210U, 255U, strength * 3U / 4U);
            pixel_add_scaled(&pixels[(head + 1U) % RING_PIXELS],
                             255U, 90U, 190U, strength / 2U);
            pixel_add_scaled(&pixels[(head + 5U) % RING_PIXELS],
                             80U, 120U, 255U, strength / 2U);
        } else if (ctx->visualizer_fx_kind == 3U) {
            for (i = 0; i < RING_PIXELS; i += 3U)
                pixel_add_scaled(&pixels[(head + i) % RING_PIXELS],
                                 210U, 245U, 255U, strength * 2U / 3U);
        } else {
            pixel_add_scaled(&pixels[head], 255U, 255U, 210U, strength);
            pixel_add_scaled(&pixels[(head + 11U) % RING_PIXELS],
                             255U, 132U, 28U, strength * 2U / 3U);
            pixel_add_scaled(&pixels[(head + 10U) % RING_PIXELS],
                             255U, 48U, 120U, strength / 3U);
        }
        ctx->visualizer_fx_frames--;
        if (ctx->visualizer_fx_frames == 0)
            ctx->visualizer_fx_kind = 0;
    }
    if (ctx->music_active) {
        apply_music_v2(ctx, now);
    } else {
        struct led_rgb frame[RING_PIXELS];
        size_t p;

        for (p = 0; p < RING_PIXELS; p++)
            frame[p] = (struct led_rgb){pixels[p].r, pixels[p].g, pixels[p].b};
        output_music_rgb(ctx, frame, ctx->visualizer_brightness);
    }
}

static void expire_visualizer(struct daemon_context *ctx, double now)
{
    if (ctx->visualizer_active &&
        now - ctx->visualizer_last_frame > VISUALIZER_TIMEOUT_SECONDS) {
        ctx->visualizer_active = 0;
        ctx->visualizer_owner[0] = '\0';
        ctx->visualizer_impact = 0;
        ctx->visualizer_rhythm_pulse = 0;
        ctx->visualizer_rhythm_ready_at = 0.0;
        ctx->visualizer_fx_kind = 0;
        ctx->visualizer_fx_frames = 0;
        /* An expired stream releases the v2 session so a resumed producer is
           treated as a fresh start rather than as stale/reordered frames. */
        ctx->music_active = 0;
        le_music_stream_reset(&ctx->music_stream);
    }
}

static void copy_pattern_owner(char *destination, const char *source);

/*
 * Render a 0..100 reading as a filled arc around the ring.  The IS31FL3236
 * backend drives all twelve pixels individually, so a level can be shown as
 * a proportion of the ring rather than as a colour change.  On the
 * single-RGB backends hardware_write_pixels() averages the pixels down, so
 * the same arc degrades to proportional dimming instead of being lost.
 */
static void apply_meter(struct daemon_context *ctx)
{
    struct pixel pixels[RING_PIXELS];
    unsigned int scaled = ctx->meter_value * RING_PIXELS;
    unsigned int filled = scaled / 100U;
    unsigned int partial = scaled % 100U;
    unsigned int brightness = ctx->meter_colour.brightness;
    size_t i;

    for (i = 0; i < RING_PIXELS; i++) {
        unsigned int level;

        if (i < filled)
            level = 100U;
        else if (i == filled && partial)
            level = partial;
        else
            level = METER_TRACK_PERCENT;
        /*
         * A reading of zero still lights the first pixel at the track level,
         * which keeps "volume 0" distinguishable from "ring off" -- pressing
         * volume-down to silence should still acknowledge the press.
         *
         * level is a spatial arc fraction; the master brightness is applied
         * once by the output stage, not baked in here.
         */
        pixels[i].r = ctx->meter_colour.r * level / 100U;
        pixels[i].g = ctx->meter_colour.g * level / 100U;
        pixels[i].b = ctx->meter_colour.b * level / 100U;
    }
    output_pixels(ctx, pixels, brightness);
}

static void start_meter(struct daemon_context *ctx, unsigned int value,
                        const struct colour *colour, unsigned int hold_ms,
                        const char *owner, double now)
{
    ctx->meter_value = value > 100U ? 100U : value;
    ctx->meter_colour = *colour;
    if (!hold_ms || hold_ms > METER_MAX_HOLD_MS)
        hold_ms = METER_DEFAULT_HOLD_MS;
    ctx->meter_expires = now + hold_ms / 1000.0;
    copy_pattern_owner(ctx->meter_owner, owner);
    ctx->meter_active = 1;
    if (ctx->music_active)
        le_music_director_interrupt(&ctx->music_director);
}

/*
 * Smooth sleep pulse (#364).  The IS31FL3236 has 8-bit PWM and the output is
 * gamma 2, so at sleep brightness the whole breath spans almost no PWM codes:
 * at the default 8% the red channel only ever drives 1 or 2, and the ring
 * visibly jumps between the two.  Rounding the brightness more finely cannot
 * help; the hardware has no finer step.
 *
 * Instead the target is followed in continuous PWM units along the same
 * gamma-2 curve.  When the kernel offers the IS31 current scale
 * (scaled_frame), each channel can also show c/2, c/3 and c/4 codes, so the
 * breath steps through the fine levels between codes (12 up to code 2 rather
 * than 2) and each LED changes by at most a quarter of a code at the bottom.
 * What is left between two reachable levels is spread over the ring: the
 * fraction is shown by how many of the 12 pixels sit on the upper level,
 * filled in a fixed order that spreads them round the ring.  Without the
 * current scale the same dither runs between whole codes.  The trough and crest use exactly the codes the
 * stepped pulse used, so the brightness cap, the never-black trough and the
 * peak are unchanged.
 */

/* Old integer path, kept for the endpoints: percent -> logical -> gamma. */
static unsigned int sleep_pulse_code(unsigned int channel, unsigned int percent)
{
    return led_output_gamma((channel * percent + 50U) / 100U);
}

static void sleep_pulse_channel(const struct hardware *hw, unsigned int channel,
                                unsigned int brightness, double wave,
                                unsigned int out[RING_PIXELS])
{
    const double floor_wave = (double)SLEEP_PULSE_FLOOR_PERCENT / 100.0;
    unsigned int lo_code = sleep_pulse_code(
        channel, (unsigned int)((double)brightness * floor_wave + 0.5));
    unsigned int hi_code = sleep_pulse_code(channel, brightness);
    double shape = (wave * wave - floor_wave * floor_wave) /
                   (1.0 - floor_wave * floor_wave);
    double target;
    unsigned int below, above, lit, i;

    if (shape < 0.0)
        shape = 0.0;
    if (shape > 1.0)
        shape = 1.0;
    /* Follow the breath in fine units, then dither between the two nearest
       levels the hardware can show: the fraction sets how many of the 12
       pixels sit on the upper one. */
    target = ((double)lo_code + (double)(hi_code - lo_code) * shape) *
             (double)FINE_UNITS;
    below = (unsigned int)target;
    if (below >= hi_code * FINE_UNITS) {
        below = hi_code * FINE_UNITS;
        above = below;
    } else {
        while (!fine_level_reachable(hw, below))
            below--;
        above = below + 1U;
        while (!fine_level_reachable(hw, above))
            above++;
    }
    lit = above == below ? 0U
        : (unsigned int)((target - (double)below) / (double)(above - below) *
                         RING_PIXELS + 0.5);
    for (i = 0; i < RING_PIXELS; i++)
        out[sleep_dither_order[i]] = i < lit ? above : below;
}

static void sleep_pulse_render(struct daemon_context *ctx,
                               const struct colour *c, double wave)
{
    struct colour capped = night_capped(ctx, *c);
    unsigned int r[RING_PIXELS], g[RING_PIXELS], b[RING_PIXELS];
    struct led_rgb frame[RING_PIXELS];
    int exact = 1;
    size_t i;

    sleep_pulse_channel(&ctx->hw, capped.r, capped.brightness, wave, r);
    sleep_pulse_channel(&ctx->hw, capped.g, capped.brightness, wave, g);
    sleep_pulse_channel(&ctx->hw, capped.b, capped.brightness, wave, b);
    for (i = 0; i < RING_PIXELS; i++)
        frame[i] = (struct led_rgb){fine_to_code(r[i]), fine_to_code(g[i]),
                                    fine_to_code(b[i])};
    /* Already in PWM units: linear transfer at full brightness, so only the
       calibration gain and frame budget apply on top. */
    output_render_transfer(ctx, frame, 100U, LE_OUTPUT_TRANSFER_LINEAR);
    /* When those left the frame alone (the default calibration, a sleep
       light far under the budget), show the fine levels instead.  Otherwise
       keep the adjusted whole codes rather than bypass them. */
    for (i = 0; i < RING_PIXELS && exact; i++)
        exact = ctx->rendered_pixels[i].r == frame[i].r &&
                ctx->rendered_pixels[i].g == frame[i].g &&
                ctx->rendered_pixels[i].b == frame[i].b;
    if (exact)
        for (i = 0; i < RING_PIXELS; i++)
            ctx->rendered_fine[i] = (struct pixel){r[i], g[i], b[i]};
    (void)output_flush(ctx, monotonic_seconds(), 0);
}

/* Sleep light (#101): a low-priority persistent owner.  The pulse phase is
   absolute from activation, so pre-emption and resume are continuous rather
   than restarting the waveform. */
static void apply_sleep_light(struct daemon_context *ctx, double now)
{
    struct colour c = {255U, 40U, 0U, ctx->state.sleep_brightness};

    if (c.brightness > SLEEP_BRIGHTNESS_MAX)
        c.brightness = SLEEP_BRIGHTNESS_MAX;
    if (ctx->state.sleep_mode == SLEEP_MODE_PULSE &&
        ctx->state.sleep_period_ms > 0U) {
        double period = ctx->state.sleep_period_ms / 1000.0;
        double phase = (now - ctx->sleep_started) / period;
        double wave;

        phase -= (double)(long long)phase;
        if (phase < 0.0)
            phase += 1.0;
        wave = (double)SLEEP_PULSE_FLOOR_PERCENT / 100.0 +
               (1.0 - (double)SLEEP_PULSE_FLOOR_PERCENT / 100.0) *
               (0.5 + 0.5 * sine_approx(phase * 6.28318530717958647692));
        sleep_pulse_render(ctx, &c, wave);
        return;
    }
    hardware_apply(ctx, &c);
}

static void sleep_tick(struct daemon_context *ctx, double now)
{
    /* A timed sleep light that expired while persist_state() failed still owes
     * the OFF state to disk: the in-memory light is off but the file would
     * restore it on the next boot.  Retry on a bounded cadence until the write
     * lands, logging once per failure streak. */
    if (ctx->sleep_persist_pending && now >= ctx->sleep_persist_next) {
        if (persist_state(&ctx->state) == 0) {
            ctx->sleep_persist_pending = 0;
            ctx->sleep_persist_logged = 0;
        } else {
            ctx->sleep_persist_next = now + SLEEP_PERSIST_RETRY_S;
        }
    }
    if (!ctx->sleep_active)
        return;
    if (ctx->sleep_expires > 0.0 && now >= ctx->sleep_expires) {
        ctx->sleep_active = 0;
        ctx->sleep_expires = 0.0;
        ctx->state.sleep_mode = SLEEP_MODE_OFF;
        if (persist_state(&ctx->state) != 0) {
            ctx->sleep_persist_pending = 1;
            ctx->sleep_persist_next = now + SLEEP_PERSIST_RETRY_S;
            if (!ctx->sleep_persist_logged) {
                ctx->sleep_persist_logged = 1;
                le_log_warn("ledd: sleep-light expiry not yet persisted; retrying");
            }
        } else {
            ctx->sleep_persist_pending = 0;
            ctx->sleep_persist_logged = 0;
        }
        apply_base_layer(ctx, now);
    }
}

/*
 * The single idle/sleep base renderer (#110, #101).  Every reset path funnels
 * here, so there is one definition of "resting".  The dim green front
 * indicator is the default; the sleep light, when active, is the base owner;
 * night mode caps whichever base is selected rather than replacing it.
 */
static unsigned int sunrise_mix(unsigned int from, unsigned int to, double p)
{
    double v = (double)from + ((double)to - (double)from) * p;

    return v <= 0.0 ? 0U : v >= 255.0 ? 255U : (unsigned int)(v + 0.5);
}

static double sunrise_progress(const struct daemon_context *ctx, double now)
{
    double p = (now - ctx->sunrise_started) / ctx->sunrise_seconds;

    return p <= 0.0 ? 0.0 : p >= 1.0 ? 1.0 : p;
}

/* Dark red to the named warm white, brightness rising to a restrained peak.
   Drawn through hardware_apply(), so the night cap, calibration, transfer and
   IS31 current scaling are the same ones the sleep light and dimming use. */
static void apply_sunrise_light(struct daemon_context *ctx, double now)
{
    struct led_rgb warm = {255U, 200U, 150U};
    struct colour c;
    double p = sunrise_progress(ctx, now);

    (void)led_output_accent(LE_ACCENT_WARM_WHITE, &warm);
    c.r = sunrise_mix(SUNRISE_START_R, warm.r, p);
    c.g = sunrise_mix(0U, warm.g, p);
    c.b = sunrise_mix(0U, warm.b, p);
    c.brightness = SUNRISE_BRIGHTNESS_START +
                   (unsigned int)((SUNRISE_BRIGHTNESS_PEAK -
                                   SUNRISE_BRIGHTNESS_START) * p + 0.5);
    hardware_apply(ctx, &c);
}

static unsigned int aurora_mix(unsigned int from, unsigned int to, double p)
{
    double v = (double)from + ((double)to - (double)from) * p;

    return v <= 0.0 ? 0U : v >= 255.0 ? 255U : (unsigned int)(v + 0.5);
}

/* Calm ambient colour cycle across the whole ring: emerald, moss green,
   chartreuse, warm gold and amber, then back the same way.  Reds, pinks,
   violets and light blue / cyan are deliberately left out so mute, error,
   do-not-disturb, thinking and listening stay unmistakable. Drawn through
   hardware_apply(), so master brightness, night mode, calibration, gamma-2
   and IS31 fine smoothing all apply. */
static void apply_idle_aurora(struct daemon_context *ctx, double now)
{
    static const struct led_rgb palette[IDLE_AURORA_STOPS] = {
        { 32U, 255U, 112U}, /* emerald */
        {112U, 255U,  48U}, /* moss green */
        {184U, 255U,  32U}, /* chartreuse */
        {255U, 204U,  26U}, /* warm gold */
        {255U, 140U,  16U}, /* amber */
        {255U, 204U,  26U}, /* warm gold (return) */
        {184U, 255U,  32U}, /* chartreuse (return) */
        {112U, 255U,  48U}  /* moss green (return) */
    };
    double elapsed = now - ctx->idle_aurora_started;
    double period = IDLE_AURORA_STEP_SECONDS * (double)IDLE_AURORA_STOPS;
    double cycles, phase, pos, frac;
    size_t idx, next;
    struct colour c;

    if (elapsed < 0.0)
        elapsed = 0.0;
    cycles = elapsed / period;
    phase = cycles - (double)(unsigned long long)cycles;
    pos = phase * (double)IDLE_AURORA_STOPS;
    idx = (size_t)pos;
    if (idx >= IDLE_AURORA_STOPS)
        idx = IDLE_AURORA_STOPS - 1U;
    next = (idx + 1U) % IDLE_AURORA_STOPS;
    frac = pos - (double)idx;
    c.r = aurora_mix(palette[idx].r, palette[next].r, frac);
    c.g = aurora_mix(palette[idx].g, palette[next].g, frac);
    c.b = aurora_mix(palette[idx].b, palette[next].b, frac);
    c.brightness = ctx->state.current.brightness;
    hardware_apply(ctx, &c);
}

static void apply_base_state(struct daemon_context *ctx, double now)
{
    struct pixel pixels[RING_PIXELS];
    size_t i;

    /* Sunrise is a wake signal, so it outranks the idle and sleep bases. */
    if (ctx->sunrise_active) {
        apply_sunrise_light(ctx, now);
        return;
    }
    if (ctx->sleep_active) {
        apply_sleep_light(ctx, now);
        return;
    }
    if (ctx->idle_base_asleep) {
        /* Idle auto-off (#323) darkens only this resting base; anything drawn
           above it (mute, setup, errors, voice, playback) is unaffected. */
        for (i = 0; i < RING_PIXELS; i++)
            pixels[i] = (struct pixel){0, 0, 0};
        output_pixels(ctx, pixels, 0U);
        return;
    }
    if (ctx->state.idle_mode == IDLE_MODE_AURORA) {
        apply_idle_aurora(ctx, now);
        return;
    }
    if (ctx->state.idle_mode == IDLE_MODE_ALWAYS) {
        hardware_apply(ctx, &ctx->state.current);
        return;
    }
    for (i = 0; i < RING_PIXELS; i++)
        pixels[i] = (struct pixel){0, 0, 0};
    if (ctx->state.idle_mode == IDLE_MODE_INDICATOR) {
        pixels[IDLE_INDICATOR_PIXEL_A] =
            (struct pixel){0U, IDLE_INDICATOR_GREEN, 0U};
        pixels[IDLE_INDICATOR_PIXEL_B] =
            (struct pixel){0U, IDLE_INDICATOR_GREEN, 0U};
        output_pixels(ctx, pixels, IDLE_INDICATOR_BRIGHTNESS);
        return;
    }
    /* IDLE_MODE_OFF: an explicitly dark resting ring. */
    output_pixels(ctx, pixels, 0U);
}

/*
 * Idle auto-off (UI #323).  Any request other than a status read is activity:
 * a button, the wake word, playback frames, a meter, an announcement or the
 * owner changing a setting.  Activity restarts the countdown and wakes a
 * sleeping base.  When the countdown expires the base idle ring goes dark; the
 * sleep light suspends the countdown, and idle "off" has nothing to darken.
 */
static int base_layer_visible(const struct daemon_context *ctx)
{
    return !ctx->visualizer_active && !ctx->animation_active &&
           !ctx->pattern_active && !ctx->test_active && !ctx->meter_active &&
           !ctx->startup_animation_active;
}

static int idle_aurora_active(const struct daemon_context *ctx)
{
    return ctx->state.idle_mode == IDLE_MODE_AURORA &&
           base_layer_visible(ctx) && !ctx->sunrise_active &&
           !ctx->sleep_active && !ctx->idle_base_asleep &&
           ctx->state.current.brightness > 0U;
}

/* Milliseconds until the next Aurora idle frame, or -1 when inactive. */
static int idle_aurora_timeout(const struct daemon_context *ctx)
{
    return idle_aurora_active(ctx) ? IDLE_AURORA_FRAME_MS : -1;
}

static double idle_auto_off_deadline(const struct daemon_context *ctx)
{
    if (ctx->state.idle_auto_off_minutes <= 0 || ctx->idle_base_asleep ||
        ctx->sleep_active || ctx->state.idle_mode == IDLE_MODE_OFF)
        return -1.0;
    return ctx->idle_last_activity +
           (double)ctx->state.idle_auto_off_minutes * 60.0;
}

static void idle_note_activity(struct daemon_context *ctx, double now)
{
    ctx->idle_last_activity = now;
    if (!ctx->idle_base_asleep)
        return;
    ctx->idle_base_asleep = 0;
    if (base_layer_visible(ctx))
        apply_base_state(ctx, now);
}

static void idle_auto_off_tick(struct daemon_context *ctx, double now)
{
    double deadline = idle_auto_off_deadline(ctx);

    if (deadline < 0.0 || now < deadline)
        return;
    ctx->idle_base_asleep = 1;
    if (base_layer_visible(ctx))
        apply_base_state(ctx, now);
}

/* Milliseconds until the auto-off deadline, or -1 when none is pending. */
static int idle_auto_off_timeout(const struct daemon_context *ctx, double now)
{
    double deadline = idle_auto_off_deadline(ctx), remaining;

    if (deadline < 0.0)
        return -1;
    remaining = (deadline - now) * 1000.0;
    return remaining <= 1.0 ? 1 : remaining >= 2147483647.0 ? 2147483647 :
           (int)remaining;
}

static void apply_base_layer(struct daemon_context *ctx, double now)
{
    expire_visualizer(ctx, now);
    sleep_tick(ctx, now);
    if (ctx->visualizer_active)
        apply_visualizer(ctx, now);
    else if (ctx->animation_active)
        apply_animated(ctx, now);
    else
        apply_base_state(ctx, now);
}

/* Sunrise timing: draw the ramp while the base is showing, hold once it has
   settled, and end the fade after the safety cap whatever timerd says. */
static void sunrise_tick(struct daemon_context *ctx, double now)
{
    if (!ctx->sunrise_active)
        return;
    if (now >= ctx->sunrise_started + ctx->sunrise_seconds +
                   SUNRISE_HOLD_MAX_SECONDS) {
        ctx->sunrise_active = 0;
        ctx->sunrise_settled = 0;
        apply_base_layer(ctx, now);
        return;
    }
    if (ctx->sunrise_settled || !base_layer_visible(ctx))
        return;
    apply_base_state(ctx, now);
    if (now >= ctx->sunrise_started + ctx->sunrise_seconds)
        ctx->sunrise_settled = 1;
}

/* Milliseconds until sunrise needs a frame or expires, or -1 when inactive. */
static int sunrise_timeout(const struct daemon_context *ctx, double now)
{
    double remaining;

    if (!ctx->sunrise_active)
        return -1;
    if (!ctx->sunrise_settled && base_layer_visible(ctx))
        return FRAME_MS;
    remaining = (ctx->sunrise_started + ctx->sunrise_seconds +
                 SUNRISE_HOLD_MAX_SECONDS - now) * 1000.0;
    return remaining <= 1.0 ? 1 : remaining >= 2147483647.0 ? 2147483647 :
           (int)remaining;
}

static void apply_current(struct daemon_context *ctx)
{
    apply_base_layer(ctx, monotonic_seconds());
}

static const char *pattern_name(int kind)
{
    return kind == PATTERN_PULSE ? "pulse" :
           kind == PATTERN_FLASH ? "flash" :
           kind == PATTERN_SOLID ? "solid" :
           kind == PATTERN_DIRECTION ? "direction" : "none";
}

static void copy_pattern_owner(char *destination, const char *source)
{
    size_t i;

    destination[0] = '\0';
    if (!source)
        return;
    for (i = 0; source[i] && i < 31; i++) {
        unsigned char c = (unsigned char)source[i];
        if (!isalnum(c) && c != '_' && c != '-')
            return;
        destination[i] = (char)c;
        destination[i + 1] = '\0';
    }
}

static void stop_pattern(struct daemon_context *ctx, const char *owner,
                         double now)
{
    if (!owner || !owner[0] || !strcmp(owner, "mute"))
        ctx->mute_pattern_active = 0;
    if (!ctx->pattern_active)
        return;
    if (owner && owner[0]) {
        if (strcmp(ctx->pattern_owner, owner)) {
            if (!strcmp(ctx->pattern_previous_owner, owner)) {
                ctx->pattern_previous_kind = PATTERN_NONE;
                ctx->pattern_previous_owner[0] = '\0';
            }
            return;
        }
        if (ctx->pattern_previous_kind != PATTERN_NONE) {
            ctx->pattern_kind = ctx->pattern_previous_kind;
            ctx->pattern_colour = ctx->pattern_previous_colour;
            ctx->pattern_repeats = ctx->pattern_previous_repeats;
            ctx->pattern_has_azimuth = ctx->pattern_previous_has_azimuth;
            ctx->pattern_azimuth = ctx->pattern_previous_azimuth;
            ctx->pattern_width = ctx->pattern_previous_width;
            copy_pattern_owner(ctx->pattern_owner,
                               ctx->pattern_previous_owner);
            ctx->pattern_previous_kind = PATTERN_NONE;
            ctx->pattern_previous_has_azimuth = 0;
            ctx->pattern_previous_owner[0] = '\0';
            ctx->pattern_started = now;
            return;
        }
    }
    if (owner && owner[0] && ctx->mute_pattern_active) {
        ctx->pattern_kind = PATTERN_SOLID;
        ctx->pattern_colour = ctx->mute_pattern_colour;
        ctx->pattern_repeats = 0;
        copy_pattern_owner(ctx->pattern_owner, "mute");
        ctx->pattern_started = now;
        return;
    }
    ctx->pattern_active = 0;
    ctx->pattern_kind = PATTERN_NONE;
    ctx->pattern_previous_kind = PATTERN_NONE;
    ctx->pattern_has_azimuth = 0;
    ctx->pattern_previous_has_azimuth = 0;
    ctx->pattern_owner[0] = '\0';
    ctx->pattern_previous_owner[0] = '\0';
    ctx->state.current = ctx->pattern_saved;
    ctx->animation_active = ctx->pattern_saved_animation;
    if (ctx->animation_active)
        ctx->animation_started = monotonic_seconds();
    apply_base_layer(ctx, now);
}

static void start_pattern(struct daemon_context *ctx, int kind,
                          const struct colour *colour, unsigned int repeats,
                          const char *owner, double now)
{
    /* Only one owner can be saved. A periodic alarm flash yields to a
       transient over DND in either arrival order; timerd retries next tick. */
    if (ctx->pattern_active && !strcmp(ctx->pattern_previous_owner, "dnd") &&
        owner && owner[0] && strcmp(ctx->pattern_owner, owner)) {
        if (!strcmp(owner, "alarm"))
            return;
        if (!strcmp(ctx->pattern_owner, "alarm") && strcmp(owner, "mute"))
            stop_pattern(ctx, "alarm", now);
    }
    /* Mute is a persistent underlay, not another transient stack entry.
       Heartbeats update it without interrupting an action or pairing cue. */
    if (owner && !strcmp(owner, "mute")) {
        ctx->mute_pattern_active = 1;
        ctx->mute_pattern_colour = *colour;
        if (ctx->pattern_active && strcmp(ctx->pattern_owner, "mute")) {
            if (!strcmp(ctx->pattern_previous_owner, "mute"))
                ctx->pattern_previous_colour = *colour;
            return;
        }
    }
    if (ctx->pattern_active) {
        if (!owner || !owner[0] || strcmp(ctx->pattern_owner, owner)) {
            ctx->pattern_previous_kind = ctx->pattern_kind;
            ctx->pattern_previous_colour = ctx->pattern_colour;
            ctx->pattern_previous_repeats = ctx->pattern_repeats;
            ctx->pattern_previous_has_azimuth = ctx->pattern_has_azimuth;
            ctx->pattern_previous_azimuth = ctx->pattern_azimuth;
            ctx->pattern_previous_width = ctx->pattern_width;
            copy_pattern_owner(ctx->pattern_previous_owner, ctx->pattern_owner);
        }
    } else {
        ctx->pattern_saved = ctx->state.current;
        ctx->pattern_saved_animation = ctx->animation_active;
        ctx->pattern_previous_kind = PATTERN_NONE;
        ctx->pattern_previous_has_azimuth = 0;
        ctx->pattern_previous_owner[0] = '\0';
    }
    ctx->pattern_active = 1;
    ctx->pattern_kind = kind;
    ctx->pattern_colour = *colour;
    ctx->pattern_repeats = repeats;
    ctx->pattern_has_azimuth = 0;
    ctx->pattern_azimuth = 0;
    ctx->pattern_width = DIRECTION_DEFAULT_WIDTH_DEG;
    copy_pattern_owner(ctx->pattern_owner, owner);
    ctx->pattern_started = now;
    ctx->animation_active = 0;
    /* A higher-priority owner takes the ring: abort any music transition
       immediately rather than letting it replay later. */
    if (ctx->music_active)
        le_music_director_interrupt(&ctx->music_director);
}

/* The do-not-disturb ring is a steady pattern owned by "dnd" that the web API
 * starts once when the switch turns on (#492). A manual colour or brightness
 * change clears every pattern, so remember a held "dnd" pattern (running or
 * stacked under another owner) and put it back after the change. */
static int dnd_pattern_held(const struct daemon_context *ctx, struct colour *colour)
{
    if (ctx->pattern_active && !strcmp(ctx->pattern_owner, "dnd") &&
        ctx->pattern_kind == PATTERN_SOLID) {
        *colour = ctx->pattern_colour;
        return 1;
    }
    if (ctx->pattern_active && !strcmp(ctx->pattern_previous_owner, "dnd") &&
        ctx->pattern_previous_kind == PATTERN_SOLID) {
        *colour = ctx->pattern_previous_colour;
        return 1;
    }
    return 0;
}

static int meter_over_dnd(const struct daemon_context *ctx)
{
    return ctx->meter_active && !strcmp(ctx->meter_owner, "buttons") &&
           ctx->pattern_active && ctx->pattern_kind == PATTERN_SOLID &&
           !strcmp(ctx->pattern_owner, "dnd");
}

static void update_pattern(struct daemon_context *ctx, double now);

/*
 * The ring's front centre sits between pixels 10 and 11 (measured on hardware
 * for the idle indicator, #110).  Mic azimuths are clockwise from front, so
 * pixel i's centre is RING_CHAIN_DIRECTION * 30 * (i - 10.5) degrees: with a
 * clockwise chain pixel 11 is at 15, pixel 10 at 345 and pixel 0 at 45; the
 * mirror image swaps the sides.  See RING_CHAIN_DIRECTION for what is and is
 * not verified about that sign.
 */
static unsigned int direction_pixel_angle(size_t pixel)
{
    /* Twice the angle keeps the half-pixel offset in integers. */
    int doubled = RING_CHAIN_DIRECTION *
                  (int)RING_PIXEL_STEP_DEG * (2 * (int)pixel - 21);
    int angle = (doubled / 2) % 360;

    return (unsigned int)(angle < 0 ? angle + 360 : angle);
}

static unsigned int direction_distance(unsigned int a, unsigned int b)
{
    unsigned int distance = a > b ? a - b : b - a;

    return distance > 180U ? 360U - distance : distance;
}

/* 0 at the edge of the segment, 100 on its axis. */
static unsigned int direction_pointer_level(unsigned int distance,
                                            unsigned int half_width)
{
    if (half_width == 0U || distance >= half_width)
        return 0U;
    return (half_width - distance) * 100U / half_width;
}

/*
 * Alexa-style listening cue: a dim ring in the Listening theme colour with a
 * brighter segment at the selected talker beam.  The segment is interpolated
 * across neighbouring pixels so a 12-pixel ring still reads as a direction
 * rather than a single hard-edged LED.
 */
static void apply_direction_pattern(struct daemon_context *ctx)
{
    struct led_rgb frame[RING_PIXELS];
    const struct colour *colour = &ctx->pattern_colour;
    unsigned int base_r = colour->r * DIRECTION_BASE_PERCENT / 100U;
    unsigned int base_g = colour->g * DIRECTION_BASE_PERCENT / 100U;
    unsigned int base_b = colour->b * DIRECTION_BASE_PERCENT / 100U;
    unsigned int pointer_r =
        colour->r + (255U - colour->r) * 85U / 100U;
    unsigned int pointer_g =
        colour->g + (255U - colour->g) * 85U / 100U;
    unsigned int pointer_b =
        colour->b + (255U - colour->b) * 85U / 100U;
    unsigned int half_width = ctx->pattern_width / 2U;
    size_t i;

    if (half_width < 15U)
        half_width = 15U;
    if (half_width > 90U)
        half_width = 90U;
    for (i = 0; i < RING_PIXELS; i++) {
        unsigned int level = 0U;

        if (ctx->pattern_has_azimuth) {
            unsigned int distance = direction_distance(
                direction_pixel_angle(i), ctx->pattern_azimuth);
            level = direction_pointer_level(distance, half_width);
        }
        frame[i].r = base_r + (pointer_r - base_r) * level / 100U;
        frame[i].g = base_g + (pointer_g - base_g) * level / 100U;
        frame[i].b = base_b + (pointer_b - base_b) * level / 100U;
    }
    output_logical_rgb(ctx, frame, colour->brightness);
}

static void update_pattern(struct daemon_context *ctx, double now)
{
    double elapsed = now - ctx->pattern_started;
    struct colour output = ctx->pattern_colour;
    int on = 1;

    if (meter_over_dnd(ctx)) {
        apply_meter(ctx);
        return;
    }
    if (ctx->pattern_kind == PATTERN_DIRECTION) {
        apply_direction_pattern(ctx);
        return;
    }
    if (ctx->pattern_kind == PATTERN_PULSE) {
        double phase = elapsed * 0.6666666667;
        double wave;
        while (phase >= 1.0) phase -= 1.0;
        wave = 0.20 + 0.80 * (0.5 + 0.5 * sine_approx(phase * 6.28318530717958647692));
        hardware_apply_level(ctx, &output,
                             (double)ctx->pattern_colour.brightness * wave);
        return;
    } else if (ctx->pattern_kind == PATTERN_FLASH) {
        unsigned int cycle = (unsigned int)(elapsed / 0.20);
        on = (cycle % 2U) == 0;
        if (ctx->pattern_repeats && cycle >= ctx->pattern_repeats * 2U) {
            if (ctx->pattern_previous_kind != PATTERN_NONE) {
                ctx->pattern_kind = ctx->pattern_previous_kind;
                ctx->pattern_colour = ctx->pattern_previous_colour;
                ctx->pattern_repeats = ctx->pattern_previous_repeats;
                ctx->pattern_has_azimuth = ctx->pattern_previous_has_azimuth;
                ctx->pattern_azimuth = ctx->pattern_previous_azimuth;
                ctx->pattern_width = ctx->pattern_previous_width;
                copy_pattern_owner(ctx->pattern_owner,
                                   ctx->pattern_previous_owner);
                ctx->pattern_previous_kind = PATTERN_NONE;
                ctx->pattern_previous_has_azimuth = 0;
                ctx->pattern_previous_owner[0] = '\0';
                ctx->pattern_started = now;
                update_pattern(ctx, now);
            } else {
                char finished_owner[32];
                copy_pattern_owner(finished_owner, ctx->pattern_owner);
                stop_pattern(ctx, finished_owner, now);
            }
            return;
        }
        if (!on) output.brightness = 0;
    }
    hardware_apply(ctx, &output);
}

static void start_visualizer(struct daemon_context *ctx,
                             const unsigned int levels[RING_PIXELS],
                             unsigned int brightness, const char *owner,
                             double now)
{
    unsigned int bass;
    unsigned int flux = 0;
    unsigned int peak_jump = 0;
    unsigned int low = 0, mid = 0, high = 0;
    unsigned int previous_low = 0, previous_mid = 0, previous_high = 0;
    unsigned int low_delta, mid_delta, high_delta, onset;
    int first_frame = !ctx->visualizer_active;
    double since_frame = now - ctx->visualizer_last_frame;
    size_t i;

    if (!ctx->visualizer_enabled)
        return;

    /* A v1 spectrum frame supersedes a v2 music stream. */
    if (ctx->music_active) {
        ctx->music_active = 0;
        le_music_stream_reset(&ctx->music_stream);
        ctx->visualizer_active = 0;
        first_frame = 1;
    }

    if (first_frame) {
        ctx->visualizer_started = now;
        ctx->visualizer_bass_floor =
            (levels[0] + levels[1] + levels[2]) / 3U;
        ctx->visualizer_beat = 0;
        ctx->visualizer_impact = 0;
        ctx->visualizer_rhythm_step = 0;
        ctx->visualizer_rhythm_pulse = 0;
        ctx->visualizer_rhythm_ready_at = 0.0;
        ctx->visualizer_fx_kind = 0;
        ctx->visualizer_fx_frames = 0;
        ctx->visualizer_fx_phase = 0;
        ctx->visualizer_decay_at = now;
        for (i = 0; i < RING_PIXELS; i++)
            ctx->visualizer_smoothed[i] = levels[i];
    } else {
        /* Release earlier hits before this frame adds new ones. */
        visualizer_decay(ctx, now);
        for (i = 0; i < RING_PIXELS; i++) {
            unsigned int previous = ctx->visualizer_smoothed[i];
            unsigned int raw_previous = ctx->visualizer_levels[i];
            unsigned int delta = levels[i] > raw_previous
                               ? levels[i] - raw_previous
                               : raw_previous - levels[i];

            flux += delta;
            if (levels[i] > raw_previous &&
                levels[i] - raw_previous > peak_jump)
                peak_jump = levels[i] - raw_previous;
            if (i < 4) {
                low += levels[i];
                previous_low += raw_previous;
            } else if (i < 9) {
                mid += levels[i];
                previous_mid += raw_previous;
            } else {
                high += levels[i];
                previous_high += raw_previous;
            }
            ctx->visualizer_smoothed[i] =
                levels[i] >= previous
                    ? (levels[i] * 11U + previous * 5U + 8U) / 16U
                    : (levels[i] * 5U + previous * 3U + 4U) / 8U;
        }
    }
    update_visualizer_mood(ctx, levels, first_frame);
    memcpy(ctx->visualizer_levels, levels, sizeof(ctx->visualizer_levels));
    ctx->visualizer_brightness = brightness;
    copy_pattern_owner(ctx->visualizer_owner, owner);
    ctx->visualizer_active = 1;
    ctx->visualizer_last_frame = now;

    bass = (levels[0] + levels[1] + levels[2]) / 3U;
    if (!first_frame) {
        flux = (flux + RING_PIXELS / 2U) / RING_PIXELS;
        low = (low + 2U) / 4U;
        previous_low = (previous_low + 2U) / 4U;
        mid = (mid + 2U) / 5U;
        previous_mid = (previous_mid + 2U) / 5U;
        high = (high + 1U) / 3U;
        previous_high = (previous_high + 1U) / 3U;
        low_delta = group_delta(low, previous_low);
        mid_delta = group_delta(mid, previous_mid);
        high_delta = group_delta(high, previous_high);
        onset = flux + peak_jump / 3U +
                (low_delta + mid_delta + high_delta + 1U) / 3U;
        trigger_visualizer_rhythm(ctx, now, onset, low_delta, mid_delta,
                                  high_delta);
        /*
         * No major FX transition here: legacy compatibility may not start a
         * timer- or transient-driven overlay (UI#65).  Ordinary beat, rhythm
         * and spectrum motion below is preserved for the v1 path.
         */
        if (onset > 22U) {
            unsigned int accent = onset * 2U;
            if (high_delta > low_delta && high_delta >= mid_delta)
                accent += 28U;
            else if (mid_delta >= low_delta)
                accent += 18U;
            if (accent > 120U)
                accent = 120U;
            if (accent > ctx->visualizer_beat)
                ctx->visualizer_beat = accent;
        }
    }
    if (bass > ctx->visualizer_bass_floor + 24U && bass > 64U) {
        unsigned int beat = (bass - ctx->visualizer_bass_floor) * 2U;
        if (beat > 110U)
            beat = 110U;
        if (beat > ctx->visualizer_beat)
            ctx->visualizer_beat = beat;
    }
    /* Bass floor: a 1/16 step per ~85 ms frame, by elapsed time. */
    {
        double a, floor = (double)ctx->visualizer_bass_floor;
        if (first_frame || since_frame < 0.0)
            since_frame = 0.0;
        a = since_frame / (since_frame + VISUALIZER_BASS_FLOOR_SECONDS);
        floor += ((double)bass - floor) * a;
        ctx->visualizer_bass_floor = (unsigned int)(floor + 0.5);
    }
    if (!ctx->test_active && !ctx->pattern_active)
        apply_visualizer(ctx, now);
}

/*
 * v2 music path (#64, #65).  The director decides grammar/palette/transition
 * and the renderer produces the logical frame; the output stage then applies
 * brightness, calibration and the frame budget.
 */
static void apply_music_v2(struct daemon_context *ctx, double now)
{
    struct le_music_scene scene;
    struct led_rgb logical[RING_PIXELS];
    double since = now - ctx->visualizer_last_frame;
    unsigned int clock_ms;

    /* Re-renders between producer frames (~85 ms apart) extend the frame's
       timeline so motion and onset release keep running every 33 ms. */
    if (since < 0.0)
        since = 0.0;
    if (since > VISUALIZER_TIMEOUT_SECONDS)
        since = VISUALIZER_TIMEOUT_SECONDS;
    clock_ms = ctx->music_features.timestamp_ms + (unsigned int)(since * 1000.0);
    le_music_director_scene(&ctx->music_director, now, &scene);
    le_music_render_at(&scene, &ctx->music_features, &ctx->music_render,
                       clock_ms, logical);
    output_music_rgb(ctx, logical, ctx->music_brightness);
}

static void start_music_v2(struct daemon_context *ctx,
                           const struct le_music_features *features,
                           unsigned int brightness, const char *owner,
                           double now)
{
    if (!ctx->visualizer_enabled)
        return;
    if (!ctx->music_active || features->session != ctx->music_session) {
        le_music_director_reset(&ctx->music_director, features->session, NULL);
        le_music_render_state_reset(&ctx->music_render, features->session);
        ctx->music_session = features->session;
    }
    ctx->music_features = *features;
    le_music_director_update(&ctx->music_director, features, now);
    ctx->music_active = 1;
    ctx->music_brightness = brightness;
    copy_pattern_owner(ctx->visualizer_owner, owner);
    ctx->visualizer_active = 1;
    ctx->visualizer_last_frame = now;
    if (!ctx->test_active && !ctx->pattern_active)
        apply_music_v2(ctx, now);
}

static void stop_visualizer(struct daemon_context *ctx, const char *owner,
                            double now)
{
    if (!ctx->visualizer_active ||
        (owner && owner[0] && strcmp(owner, ctx->visualizer_owner)))
        return;
    ctx->visualizer_active = 0;
    ctx->visualizer_owner[0] = '\0';
    ctx->visualizer_impact = 0;
    ctx->visualizer_rhythm_pulse = 0;
    ctx->visualizer_rhythm_ready_at = 0.0;
    ctx->visualizer_fx_kind = 0;
    ctx->visualizer_fx_frames = 0;
    ctx->music_active = 0;
    le_music_stream_reset(&ctx->music_stream);
    if (!ctx->test_active && !ctx->pattern_active)
        apply_base_layer(ctx, now);
}

static void set_visualizer_enabled(struct daemon_context *ctx, int enabled,
                                   double now)
{
    ctx->visualizer_enabled = enabled;
    if (enabled)
        return;
    stop_visualizer(ctx, NULL, now);
    memset(ctx->visualizer_levels, 0, sizeof(ctx->visualizer_levels));
    memset(ctx->visualizer_smoothed, 0, sizeof(ctx->visualizer_smoothed));
    ctx->visualizer_beat = 0;
    ctx->visualizer_impact = 0;
    ctx->visualizer_rhythm_step = 0;
    ctx->visualizer_rhythm_pulse = 0;
    ctx->visualizer_rhythm_ready_at = 0.0;
    ctx->visualizer_fx_kind = 0;
    ctx->visualizer_fx_frames = 0;
    ctx->visualizer_fx_phase = 0;
    ctx->visualizer_energy_ema = 0;
    ctx->visualizer_flux_ema = 0;
    ctx->music_active = 0;
    le_music_stream_reset(&ctx->music_stream);
}

static void start_test(struct daemon_context *ctx, double now)
{
    stop_pattern(ctx, NULL, now);
    if (ctx->music_active)
        le_music_director_interrupt(&ctx->music_director);
    if (!ctx->test_active) {
        ctx->test_saved = ctx->state.current;
        ctx->test_saved_animation = ctx->animation_active;
    }
    ctx->test_active = 1;
    ctx->test_started = now;
    ctx->animation_active = 0;
}

static void update_animation(struct daemon_context *ctx, double now)
{
    static const struct colour test_colours[] = {
        {255, 0, 0, 100}, {0, 255, 0, 100}, {0, 0, 255, 100},
        {255, 255, 255, 100}
    };
    double elapsed;
    int visualizer_was_active = ctx->visualizer_active;

    if (ctx->startup_animation_active) {
        if (path_is_file(ctx->startup_ready_path)) {
            stop_startup_animation(ctx);
            return;
        }
        if (now < ctx->startup_animation_next_frame)
            return;
        apply_startup_animation(ctx, now);
        ctx->startup_animation_next_frame = now + STARTUP_FRAME_MS / 1000.0;
        return;
    }

    expire_visualizer(ctx, now);
    sleep_tick(ctx, now);
    if (ctx->meter_active && now >= ctx->meter_expires) {
        ctx->meter_active = 0;
        ctx->meter_owner[0] = '\0';
        if (!ctx->test_active && !ctx->pattern_active) {
            apply_base_layer(ctx, now);
            return;
        }
    }
    if (ctx->test_active) {
        elapsed = now - ctx->test_started;
        if (elapsed >= 2.0) {
            ctx->test_active = 0;
            ctx->state.current = ctx->test_saved;
            ctx->animation_active = ctx->test_saved_animation;
            if (ctx->animation_active)
                ctx->animation_started = now;
            apply_base_layer(ctx, now);
            return;
        }
        {
            unsigned int index = (unsigned int)(elapsed / 0.5);
            struct colour output = test_colours[index < 4 ? index : 3];
            output.brightness = ctx->test_saved.brightness;
            hardware_apply(ctx, &output);
        }
    } else if (ctx->pattern_active) {
        update_pattern(ctx, now);
    } else if (ctx->meter_active) {
        apply_meter(ctx);
    } else if (ctx->visualizer_active) {
        apply_visualizer(ctx, now);
    } else if (ctx->animation_active) {
        apply_animated(ctx, now);
    } else if (visualizer_was_active) {
        apply_base_state(ctx, now);
    } else if (ctx->sleep_active &&
               ctx->state.sleep_mode == SLEEP_MODE_PULSE) {
        apply_sleep_light(ctx, now);
    } else if (idle_aurora_active(ctx)) {
        apply_idle_aurora(ctx, now);
    }
}

static unsigned int sleep_remaining_ms(const struct daemon_context *ctx)
{
    double now, remaining;
    if (!ctx->sleep_active || ctx->sleep_expires <= 0.0)
        return 0U;
    now = monotonic_seconds();
    remaining = ctx->sleep_expires - now;
    if (remaining <= 0.0)
        return 0U;
    if (remaining > 4294967.0)
        return 4294967U;
    return (unsigned int)(remaining * 1000.0 + 0.5);
}

static const char *idle_mode_name(int mode)
{
    return mode == IDLE_MODE_INDICATOR ? "indicator" :
           mode == IDLE_MODE_ALWAYS ? "always" :
           mode == IDLE_MODE_AURORA ? "aurora" : "off";
}

static const char *sleep_mode_name(int mode)
{
    return mode == SLEEP_MODE_SOLID ? "solid" :
           mode == SLEEP_MODE_PULSE ? "pulse" : "off";
}

static int status_json(const struct daemon_context *ctx, char *out,
                       size_t out_size)
{
    int n;
    size_t used = 0;
    size_t i;

    n = snprintf(out, out_size,
        "{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u,"
        "\"animation_active\":%s,\"animation_profile\":\"%s\","
        "\"startup_animation_active\":%s,"
        "\"pattern_active\":%s,\"pattern\":\"%s\",\"pattern_owner\":\"%s\","
        "\"visualizer_enabled\":%s,\"visualizer_active\":%s,"
        "\"listening_direction\":%s,"
        "\"visualizer_owner\":\"%s\","
        "\"visualizer_mood\":\"%s\","
        "\"meter_active\":%s,\"meter_value\":%u,\"meter_owner\":\"%s\","
        "\"night\":{\"enabled\":%s,\"active\":%s,"
        "\"start_minute\":%d,\"end_minute\":%d},"
        "\"idle_mode\":\"%s\","
        "\"idle_auto_off\":{\"minutes\":%d,\"asleep\":%s},"
        "\"sleep_light\":{\"mode\":\"%s\",\"active\":%s,\"brightness\":%u,"
        "\"period_ms\":%u,\"timer_minutes\":%d,\"remaining_ms\":%u,"
        "\"restore_on_boot\":%s},"
        "\"sunrise\":{\"active\":%s,\"progress_percent\":%u},"
        "\"output\":{\"effective_brightness\":%u,\"frame_load\":%u,"
        "\"max_load\":%u,\"limited\":%s,\"slew_limited\":%s},"
        "\"music\":{\"active\":%s,\"grammar\":\"%s\",\"mood\":\"%s\","
        "\"effect\":\"%s\","
        "\"session\":%u},"
        "\"boot_profile\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u},"
        "\"profiles\":{",
        ctx->state.current.r, ctx->state.current.g, ctx->state.current.b,
        ctx->state.current.brightness, ctx->animation_active ? "true" : "false",
        ctx->animation_active && ctx->animation_profile >= 0 &&
                ctx->animation_profile < PROFILE_COUNT
            ? profile_names[ctx->animation_profile] : "none",
        ctx->startup_animation_active ? "true" : "false",
        ctx->pattern_active ? "true" : "false", pattern_name(ctx->pattern_kind),
        ctx->pattern_owner,
        ctx->visualizer_enabled ? "true" : "false",
        ctx->visualizer_active ? "true" : "false",
        ctx->state.listening_direction ? "true" : "false",
        ctx->visualizer_owner,
        ctx->visualizer_active &&
                ctx->visualizer_mood >= 0 &&
                ctx->visualizer_mood < VISUALIZER_MOOD_COUNT
            ? visualizer_mood_names[ctx->visualizer_mood] : "idle",
        ctx->meter_active ? "true" : "false", ctx->meter_value,
        ctx->meter_owner,
        ctx->state.night_enabled ? "true" : "false",
        night_mode_active(&ctx->state) ? "true" : "false",
        ctx->state.night_start_minute, ctx->state.night_end_minute,
        idle_mode_name(ctx->state.idle_mode),
        ctx->state.idle_auto_off_minutes,
        ctx->idle_base_asleep ? "true" : "false",
        sleep_mode_name(ctx->state.sleep_mode),
        ctx->sleep_active ? "true" : "false", ctx->state.sleep_brightness,
        ctx->state.sleep_period_ms, ctx->state.sleep_timer_minutes,
        (unsigned int)sleep_remaining_ms(ctx),
        ctx->state.sleep_restore_on_boot ? "true" : "false",
        ctx->sunrise_active ? "true" : "false",
        ctx->sunrise_active
            ? (unsigned int)(100.0 * sunrise_progress(ctx, monotonic_seconds()))
            : 0U,
        ctx->output_diag.effective_brightness, ctx->output_diag.frame_load,
        ctx->output_diag.max_load,
        ctx->output_diag.limited ? "true" : "false",
        ctx->output_diag.slew_limited ? "true" : "false",
        ctx->music_active ? "true" : "false",
        ctx->music_active ? le_music_grammar_name(ctx->music_director.grammar)
                          : "none",
        ctx->music_active ? le_music_mood_name(ctx->music_director.mood)
                          : "none",
        ctx->music_active ? le_music_effect_name(ctx->music_director.effect)
                          : "none",
        ctx->music_session,
        ctx->state.boot.r, ctx->state.boot.g,
        ctx->state.boot.b, ctx->state.boot.brightness);
    if (n < 0 || (size_t)n >= out_size)
        return -1;
    used = (size_t)n;
    for (i = 0; i < PROFILE_COUNT; i++) {
        n = snprintf(out + used, out_size - used,
            "%s\"%s\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u}",
            i == 0 ? "" : ",", profile_names[i], ctx->state.profiles[i].r,
            ctx->state.profiles[i].g, ctx->state.profiles[i].b,
            ctx->state.profiles[i].brightness);
        if (n < 0 || (size_t)n >= out_size - used)
            return -1;
        used += (size_t)n;
    }
    if (used + 1 >= out_size)
        return -1;
    out[used++] = '}';
    n = snprintf(out + used, out_size - used, ",\"visualizer_levels\":[");
    if (n < 0 || (size_t)n >= out_size - used)
        return -1;
    used += (size_t)n;
    for (i = 0; i < RING_PIXELS; i++) {
        n = snprintf(out + used, out_size - used, "%s%u",
                     i == 0 ? "" : ",", ctx->visualizer_levels[i]);
        if (n < 0 || (size_t)n >= out_size - used)
            return -1;
        used += (size_t)n;
    }
    n = snprintf(out + used, out_size - used, "],\"pixels\":[");
    if (n < 0 || (size_t)n >= out_size - used)
        return -1;
    used += (size_t)n;
    for (i = 0; i < RING_PIXELS; i++) {
        n = snprintf(out + used, out_size - used,
                     "%s{\"r\":%u,\"g\":%u,\"b\":%u}",
                     i == 0 ? "" : ",", ctx->rendered_pixels[i].r,
                     ctx->rendered_pixels[i].g, ctx->rendered_pixels[i].b);
        if (n < 0 || (size_t)n >= out_size - used)
            return -1;
        used += (size_t)n;
    }
    if (used + 3 >= out_size)
        return -1;
    out[used++] = ']';
    out[used++] = '}';
    out[used] = '\0';
    return (int)used;
}

static int handle_request(struct daemon_context *ctx, int fd,
                          const char *line)
{
    struct request request;
    struct colour colour, dnd_colour;
    int dnd_held = 0;
    char data[2048];
    unsigned int r, g, b, brightness;
    unsigned int repeats = 0;
    char pattern[32];
    int profile;
    double now = monotonic_seconds();

    if (parse_request(line, &request) != 0)
        return send_response(fd, 0, 0, NULL, "malformed request");

    if (strcmp(request.command, "status") == 0) {
        if (status_json(ctx, data, sizeof(data)) < 0)
            return send_response(fd, request.id, 0, NULL, "status too large");
        return send_response(fd, request.id, 1, data, NULL);
    }

    /* Patterns and meters count when one is shown, or when a stop ends one
       that was showing: a sender that clears an owner it never set must not
       hold the ring awake.  Every other request is activity on receipt. */
    if (strcmp(request.command, "pattern") != 0 &&
        strcmp(request.command, "meter") != 0)
        idle_note_activity(ctx, now);

    if (strcmp(request.command, "activity") == 0)
        return send_response(fd, request.id, 1, "{\"activity\":true}", NULL);

    if (strcmp(request.command, "set_colour") == 0) {
        if (get_arg_unsigned(&request, "r", &r, 255) != 0 ||
            get_arg_unsigned(&request, "g", &g, 255) != 0 ||
            get_arg_unsigned(&request, "b", &b, 255) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_colour requires r, g and b in 0..255");
        dnd_held = dnd_pattern_held(ctx, &dnd_colour);
        stop_pattern(ctx, NULL, now);
        ctx->state.current.r = r;
        ctx->state.current.g = g;
        ctx->state.current.b = b;
        ctx->animation_active = 0;
        apply_current(ctx);
        persist_state(&ctx->state);
        if (dnd_held) {
            start_pattern(ctx, PATTERN_SOLID, &dnd_colour, 0, "dnd", now);
            update_pattern(ctx, now);
        }
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "set_brightness") == 0) {
        if (get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "brightness must be in 0..100");
        dnd_held = dnd_pattern_held(ctx, &dnd_colour);
        stop_pattern(ctx, NULL, now);
        ctx->state.current.brightness = brightness;
        ctx->animation_active = 0;
        apply_current(ctx);
        persist_state(&ctx->state);
        if (dnd_held) {
            start_pattern(ctx, PATTERN_SOLID, &dnd_colour, 0, "dnd", now);
            update_pattern(ctx, now);
        }
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "set_visualizer_enabled") == 0) {
        int enabled;
        if (!request.have_args ||
            json_get_boolean(request.args, "enabled", &enabled) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "enabled must be boolean");
        set_visualizer_enabled(ctx, enabled, now);
        return send_response(fd, request.id, 1,
                             enabled
                                 ? "{\"visualizer_enabled\":true}"
                                 : "{\"visualizer_enabled\":false}",
                             NULL);
    }

    if (strcmp(request.command, "set_listening_direction") == 0) {
        int enabled;
        if (!request.have_args ||
            json_get_boolean(request.args, "enabled", &enabled) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "enabled must be boolean");
        {
            int before = ctx->state.listening_direction;

            ctx->state.listening_direction = enabled ? 1 : 0;
            /* Like the other persisted settings: a failed save is reported
               and the running value stays what is on disk. */
            if (persist_state(&ctx->state) != 0) {
                ctx->state.listening_direction = before;
                return send_response(fd, request.id, 0, NULL,
                                     "listening direction could not be saved");
            }
        }
        return send_response(fd, request.id, 1,
                             enabled
                                 ? "{\"listening_direction\":true}"
                                 : "{\"listening_direction\":false}",
                             NULL);
    }

    if (strcmp(request.command, "set_boot_profile") == 0) {
        colour = ctx->state.boot;
        if (get_arg_unsigned(&request, "r", &r, 255) != 0 ||
            get_arg_unsigned(&request, "g", &g, 255) != 0 ||
            get_arg_unsigned(&request, "b", &b, 255) != 0 ||
            get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_boot_profile requires r, g, b and brightness");
        colour.r = r;
        colour.g = g;
        colour.b = b;
        colour.brightness = brightness;
        ctx->state.boot = colour;
        persist_state(&ctx->state);
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "set_profile") == 0) {
        if (get_arg_profile(&request, &profile) != 0 ||
            get_arg_unsigned(&request, "r", &r, 255) != 0 ||
            get_arg_unsigned(&request, "g", &g, 255) != 0 ||
            get_arg_unsigned(&request, "b", &b, 255) != 0 ||
            get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_profile requires a valid name and r, g, b");
        ctx->state.profiles[profile].r = r;
        ctx->state.profiles[profile].g = g;
        ctx->state.profiles[profile].b = b;
        ctx->state.profiles[profile].brightness = brightness;
        persist_state(&ctx->state);
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "pattern") == 0) {
        char owner[32] = "";

        if (!request.have_args ||
            json_get_string(request.args, "name", pattern, sizeof(pattern)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "pattern requires a name");
        if (json_get_string(request.args, "owner", owner, sizeof(owner)) != 0)
            owner[0] = '\0';
        if (!strcmp(pattern, "stop")) {
            int was_active = ctx->pattern_active;
            char was_owner[sizeof(ctx->pattern_owner)];

            memcpy(was_owner, ctx->pattern_owner, sizeof(was_owner));
            stop_pattern(ctx, owner, now);
            if (was_active && (!ctx->pattern_active ||
                               strcmp(was_owner, ctx->pattern_owner)))
                idle_note_activity(ctx, now);
            return send_response(fd, request.id, 1, "{\"pattern\":\"none\"}", NULL);
        }
        if (!strcmp(pattern, "pulse") || !strcmp(pattern, "flash") ||
            !strcmp(pattern, "full_ring_flash") ||
            !strcmp(pattern, "solid") ||
            !strcmp(pattern, "direction")) {
            int kind = !strcmp(pattern, "pulse") ? PATTERN_PULSE :
                       !strcmp(pattern, "solid") ? PATTERN_SOLID :
                       !strcmp(pattern, "direction") ? PATTERN_DIRECTION :
                       PATTERN_FLASH;
            int pattern_profile, have_profile, profile_colour = 0;
            struct json_span profile_colour_span;
            unsigned int azimuth = 0U;
            unsigned int width = DIRECTION_DEFAULT_WIDTH_DEG;
            int has_azimuth = 0;

            if (get_arg_unsigned(&request, "r", &r, 255) != 0 ||
                get_arg_unsigned(&request, "g", &g, 255) != 0 ||
                get_arg_unsigned(&request, "b", &b, 255) != 0 ||
                get_arg_unsigned(&request, "brightness", &brightness, 100) != 0 ||
                get_arg_unsigned(&request, "repeats", &repeats, 100) != 0)
                return send_response(fd, request.id, 0, NULL,
                                     "pattern requires r, g, b, brightness and repeats");
            have_profile = get_arg_profile_field(&request, "profile",
                                                  &pattern_profile) == 0;
            if (json_object_find(request.args, "profile_colour",
                                 &profile_colour_span) == 1 &&
                json_get_boolean(request.args, "profile_colour",
                                  &profile_colour) != 0)
                return send_response(fd, request.id, 0, NULL,
                                     "profile_colour must be a boolean");
            if (profile_colour && !have_profile)
                return send_response(fd, request.id, 0, NULL,
                                     "profile_colour requires a valid profile");
            if (kind == PATTERN_DIRECTION) {
                has_azimuth = get_arg_unsigned(
                    &request, "azimuth", &azimuth, 359) == 0;
                (void)get_arg_unsigned(&request, "width", &width, 180);
            }
            /*
             * An optional "profile" takes the brightness from that state
             * theme instead of the literal above. The wake indicator uses it
             * so that turning the ring down to zero for idle does not also
             * silence the one thing that says the device started listening --
             * the user sets that level by editing the Listening theme, which
             * the settings page already offers, rather than through a knob
             * invented for this.
             *
             * By default only brightness is taken. Colour stays the caller's, so
             * the wake pulse remains red rather than becoming the theme's idle
             * colour. A profile brightness of zero is honoured: someone who
             * turns the indicator off means it. Voice state themes can opt into
             * the saved RGB too with profile_colour=true; this leaves fixed-red
             * wake indicators and explicit HA light colours unchanged. The
             * direction cue always takes the theme colour when a profile is
             * given: the whole listening ring is that theme, with a brighter
             * segment.
             *
             * Unlike "animate", nothing here is written to state.current or
             * persisted -- a transient indicator must leave the saved ring
             * settings as it found them.
             */
            if (have_profile)
                brightness =
                    (unsigned int)ctx->state.profiles[pattern_profile].brightness;
            if (have_profile &&
                (profile_colour || kind == PATTERN_DIRECTION)) {
                r = ctx->state.profiles[pattern_profile].r;
                g = ctx->state.profiles[pattern_profile].g;
                b = ctx->state.profiles[pattern_profile].b;
            }
            colour.r = r;
            colour.g = g;
            colour.b = b;
            colour.brightness = brightness;
            idle_note_activity(ctx, now);
            start_pattern(ctx, kind, &colour, repeats, owner, now);
            if (kind == PATTERN_DIRECTION) {
                ctx->pattern_has_azimuth = has_azimuth;
                ctx->pattern_azimuth = azimuth;
                ctx->pattern_width = width;
            }
            update_pattern(ctx, now);
            return send_response(fd, request.id, 1, "{\"pattern_active\":true}", NULL);
        }
        if (!strcmp(pattern, "half_ring") || !strcmp(pattern, "chase") ||
            !strcmp(pattern, "dance") || !strcmp(pattern, "random"))
            return send_response(fd, request.id, 0, NULL,
                                 "pattern is reserved until per-pixel LED hardware is available");
        return send_response(fd, request.id, 0, NULL, "unknown LED pattern");
    }

    if (strcmp(request.command, "set_night") == 0) {
        unsigned int enabled, start, end;

        if (!request.have_args ||
            get_arg_unsigned(&request, "enabled", &enabled, 1) != 0 ||
            get_arg_unsigned(&request, "start_minute", &start, 1439) != 0 ||
            get_arg_unsigned(&request, "end_minute", &end, 1439) != 0)
            return send_response(
                fd, request.id, 0, NULL,
                "set_night requires enabled, start_minute and end_minute");
        ctx->state.night_enabled = (int)enabled;
        ctx->state.night_start_minute = (int)start;
        ctx->state.night_end_minute = (int)end;
        persist_state(&ctx->state);
        /* Re-apply immediately so turning night mode on is visible now
           rather than at the next state change. */
        apply_base_layer(ctx, now);
        return send_response(fd, request.id, 1, "{\"night\":true}", NULL);
    }

    if (strcmp(request.command, "meter") == 0) {
        unsigned int value, hold = METER_DEFAULT_HOLD_MS;
        char owner[32];

        if (!request.have_args || get_arg_owner(&request, owner) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "meter requires a valid owner");
        if (json_get_string(request.args, "action", pattern,
                            sizeof(pattern)) == 0 && !strcmp(pattern, "stop")) {
            if (ctx->meter_active &&
                (!owner[0] || !strcmp(owner, ctx->meter_owner))) {
                int restore_dnd = meter_over_dnd(ctx);
                idle_note_activity(ctx, now);
                ctx->meter_active = 0;
                ctx->meter_owner[0] = '\0';
                if (!ctx->test_active && restore_dnd)
                    update_pattern(ctx, now);
                else if (!ctx->test_active && !ctx->pattern_active)
                    apply_base_layer(ctx, now);
            }
            return send_response(fd, request.id, 1,
                                 "{\"meter_active\":false}", NULL);
        }
        if (get_arg_unsigned(&request, "value", &value, 100) != 0 ||
            get_arg_unsigned(&request, "r", &r, 255) != 0 ||
            get_arg_unsigned(&request, "g", &g, 255) != 0 ||
            get_arg_unsigned(&request, "b", &b, 255) != 0 ||
            get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
            return send_response(
                fd, request.id, 0, NULL,
                "meter requires value, r, g, b and brightness");
        (void)get_arg_unsigned(&request, "hold_ms", &hold, METER_MAX_HOLD_MS);
        colour.r = r;
        colour.g = g;
        colour.b = b;
        colour.brightness = brightness;
        idle_note_activity(ctx, now);
        start_meter(ctx, value, &colour, hold, owner, now);
        if (!ctx->test_active && (!ctx->pattern_active || meter_over_dnd(ctx)))
            apply_meter(ctx);
        return send_response(fd, request.id, 1, "{\"meter_active\":true}",
                             NULL);
    }

    if (strcmp(request.command, "visualizer") == 0) {
        unsigned int levels[RING_PIXELS];
        char action[16];
        char owner[32];

        if (!request.have_args ||
            json_get_string(request.args, "action", action,
                            sizeof(action)) != 0 ||
            get_arg_owner(&request, owner) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "visualizer requires a valid action and owner");
        if (!strcmp(action, "frame")) {
            struct le_music_features features;
            int parsed;

            if (get_arg_levels(&request, levels) != 0 ||
                get_arg_unsigned(&request, "brightness", &brightness, 100) != 0)
                return send_response(fd, request.id, 0, NULL,
                                     "visualizer frame requires 12 hex levels and brightness in 0..100");
            parsed = le_music_parse_v2(request.args.start,
                                       (size_t)(request.args.end -
                                                request.args.start),
                                       &features);
            if (parsed < 0)
                return send_response(fd, request.id, 0, NULL,
                                     "malformed v2 feature frame");
            if (parsed == 1) {
                /* Stale/duplicate/reordered frames are accepted silently but
                   do not mutate scene state. */
                int accepted = le_music_stream_accept(&ctx->music_stream,
                                                      &features);
                if (accepted)
                    start_music_v2(ctx, &features, brightness, owner, now);
                return send_response(fd, request.id, 1,
                                     ctx->visualizer_active
                                         ? (accepted
                                            ? "{\"visualizer_active\":true,\"accepted\":true}"
                                            : "{\"visualizer_active\":true,\"accepted\":false}")
                                         : (accepted
                                            ? "{\"visualizer_active\":false,\"accepted\":true}"
                                            : "{\"visualizer_active\":false,\"accepted\":false}"),
                                     NULL);
            }
            start_visualizer(ctx, levels, brightness, owner, now);
            return send_response(fd, request.id, 1,
                                 ctx->visualizer_active
                                     ? "{\"visualizer_active\":true}"
                                     : "{\"visualizer_active\":false}",
                                 NULL);
        }
        if (!strcmp(action, "stop")) {
            stop_visualizer(ctx, owner, now);
            return send_response(fd, request.id, 1,
                                 "{\"visualizer_active\":false}", NULL);
        }
        return send_response(fd, request.id, 0, NULL,
                             "unknown visualizer action");
    }

    if (strcmp(request.command, "test") == 0) {
        start_test(ctx, now);
        update_animation(ctx, now);
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "animate") == 0) {
        if (get_arg_profile_field(&request, "profile", &profile) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "animate requires a valid profile");
        stop_pattern(ctx, NULL, now);
        ctx->state.current = ctx->state.profiles[profile];
        ctx->animation_profile = profile;
        ctx->animation_active = 1;
        ctx->animation_started = now;
        apply_animated(ctx, now);
        persist_state(&ctx->state);
        return send_response(fd, request.id, 1, "{}", NULL);
    }

    if (strcmp(request.command, "set_idle_mode") == 0) {
        char mode[16];
        int previous_idle_mode = ctx->state.idle_mode;
        int previous_auto_off = ctx->state.idle_auto_off_minutes;
        unsigned int auto_off = (unsigned int)previous_auto_off;
        struct json_span auto_off_field;

        if (!request.have_args ||
            json_get_string(request.args, "mode", mode, sizeof(mode)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "set_idle_mode requires a mode");
        if (!strcmp(mode, "off"))
            ctx->state.idle_mode = IDLE_MODE_OFF;
        else if (!strcmp(mode, "indicator"))
            ctx->state.idle_mode = IDLE_MODE_INDICATOR;
        else if (!strcmp(mode, "always"))
            ctx->state.idle_mode = IDLE_MODE_ALWAYS;
        else if (!strcmp(mode, "aurora"))
            ctx->state.idle_mode = IDLE_MODE_AURORA;
        else
            return send_response(fd, request.id, 0, NULL,
                                 "idle mode must be off, indicator, always or aurora");
        if (json_object_find(request.args, "auto_off_minutes",
                             &auto_off_field) == 1 &&
            (get_arg_unsigned(&request, "auto_off_minutes", &auto_off, 60U) != 0 ||
             !idle_auto_off_minutes_valid(auto_off))) {
            ctx->state.idle_mode = previous_idle_mode;
            return send_response(fd, request.id, 0, NULL,
                                 "auto_off_minutes must be 0, 5, 10, 30 or 60");
        }
        ctx->state.idle_auto_off_minutes = (int)auto_off;
        /*
         * Persist before reporting success.  If the state cannot be saved,
         * revert the in-memory mode so the daemon keeps the idle behaviour it
         * will actually restore on the next boot -- reporting success left the
         * owner believing the mode had stuck when the next restart dropped it.
         */
        if (persist_state(&ctx->state) != 0) {
            ctx->state.idle_mode = previous_idle_mode;
            ctx->state.idle_auto_off_minutes = previous_auto_off;
            return send_response(fd, request.id, 0, NULL,
                                 "cannot persist idle mode");
        }
        if (ctx->state.idle_mode == IDLE_MODE_AURORA &&
            previous_idle_mode != IDLE_MODE_AURORA)
            ctx->idle_aurora_started = now;
        if (!ctx->visualizer_active && !ctx->animation_active &&
            !ctx->pattern_active && !ctx->test_active && !ctx->meter_active &&
            !ctx->startup_animation_active)
            apply_base_state(ctx, now);
        return send_response(fd, request.id, 1, "{\"idle_mode\":true}", NULL);
    }

    if (strcmp(request.command, "sleep_light") == 0) {
        char mode[16];
        unsigned long value;
        unsigned int new_brightness = ctx->state.sleep_brightness;
        unsigned int new_period = ctx->state.sleep_period_ms;
        int new_timer = ctx->state.sleep_timer_minutes;
        int new_restore = ctx->state.sleep_restore_on_boot;
        int new_mode;
        struct json_span span;

        if (!request.have_args ||
            json_get_string(request.args, "mode", mode, sizeof(mode)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "sleep_light requires a mode");
        if (!strcmp(mode, "off"))
            new_mode = SLEEP_MODE_OFF;
        else if (!strcmp(mode, "solid"))
            new_mode = SLEEP_MODE_SOLID;
        else if (!strcmp(mode, "pulse"))
            new_mode = SLEEP_MODE_PULSE;
        else
            return send_response(fd, request.id, 0, NULL,
                                 "sleep_light mode must be off, solid or pulse");
        /*
         * Optional fields: when present they must parse and be in range.  A
         * malformed or out-of-range value is rejected rather than clamped or
         * silently ignored, so the caller learns the request was not honoured.
         */
        if (json_object_find(request.args, "brightness", &span) == 1) {
            if (json_get_unsigned(request.args, "brightness", &value) != 0 ||
                value > SLEEP_BRIGHTNESS_MAX)
                return send_response(fd, request.id, 0, NULL,
                                     "sleep_light brightness must be 0..20");
            new_brightness = (unsigned int)value;
        }
        if (json_object_find(request.args, "period_ms", &span) == 1) {
            if (json_get_unsigned(request.args, "period_ms", &value) != 0 ||
                value < SLEEP_PERIOD_MIN_MS || value > SLEEP_PERIOD_MAX_MS)
                return send_response(fd, request.id, 0, NULL,
                                     "sleep_light period_ms must be 3000..15000");
            new_period = (unsigned int)value;
        }
        if (json_object_find(request.args, "timer_minutes", &span) == 1) {
            if (json_get_unsigned(request.args, "timer_minutes", &value) != 0 ||
                value > (unsigned long)SLEEP_TIMER_MAX_MINUTES)
                return send_response(fd, request.id, 0, NULL,
                                     "sleep_light timer_minutes must be 0..720");
            new_timer = (int)value;
        }
        if (json_object_find(request.args, "restore_on_boot", &span) == 1 &&
            json_get_boolean(request.args, "restore_on_boot", &new_restore) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "sleep_light restore_on_boot must be true or false");

        {
            struct led_state previous = ctx->state;
            int previous_sleep_active = ctx->sleep_active;
            double previous_sleep_expires = ctx->sleep_expires;
            double previous_sleep_started = ctx->sleep_started;

            ctx->state.sleep_mode = new_mode;
            ctx->state.sleep_brightness = new_brightness;
            ctx->state.sleep_period_ms = new_period;
            ctx->state.sleep_timer_minutes = new_timer;
            ctx->state.sleep_restore_on_boot = new_restore ? 1 : 0;
            if (new_mode == SLEEP_MODE_OFF) {
                ctx->sleep_active = 0;
                ctx->sleep_expires = 0.0;
            } else {
                /* A fresh activation restarts the absolute pulse phase; a
                   pre-emption/resume does not (that is handled by the base
                   layer redrawing from the same start time). */
                if (!ctx->sleep_active)
                    ctx->sleep_started = now;
                ctx->sleep_active = 1;
                ctx->sleep_expires = new_timer > 0
                                   ? now + (double)new_timer * 60.0 : 0.0;
            }
            /*
             * Persist before reporting success.  If the state cannot be saved,
             * revert the in-memory change so the daemon keeps the settings it
             * will actually restore on the next boot -- reporting success left
             * the owner believing a setting (e.g. restore_on_boot) had stuck
             * when the next restart silently dropped it.
             */
            if (persist_state(&ctx->state) != 0) {
                ctx->state = previous;
                ctx->sleep_active = previous_sleep_active;
                ctx->sleep_expires = previous_sleep_expires;
                ctx->sleep_started = previous_sleep_started;
                return send_response(fd, request.id, 0, NULL,
                                     "cannot persist sleep light state");
            }
        }
        if (!ctx->visualizer_active && !ctx->animation_active &&
            !ctx->pattern_active && !ctx->test_active && !ctx->meter_active &&
            !ctx->startup_animation_active)
            apply_base_layer(ctx, now);
        return send_response(fd, request.id, 1,
                             new_mode == SLEEP_MODE_OFF
                                 ? "{\"sleep_light\":\"off\"}"
                                 : "{\"sleep_light\":\"active\"}",
                             NULL);
    }

    if (strcmp(request.command, "sunrise") == 0) {
        char action[16];
        unsigned int seconds = 0;

        if (!request.have_args ||
            json_get_string(request.args, "action", action, sizeof(action)) != 0)
            return send_response(fd, request.id, 0, NULL,
                                 "sunrise requires an action");
        if (!strcmp(action, "start")) {
            if (get_arg_unsigned(&request, "seconds", &seconds,
                                 SUNRISE_SECONDS_MAX) != 0 ||
                seconds < SUNRISE_SECONDS_MIN)
                return send_response(fd, request.id, 0, NULL,
                                     "sunrise seconds out of range");
            ctx->sunrise_active = 1;
            ctx->sunrise_started = now;
            ctx->sunrise_seconds = (double)seconds;
            ctx->sunrise_settled = 0;
            apply_base_layer(ctx, now);
            return send_response(fd, request.id, 1,
                                 "{\"sunrise\":\"active\"}", NULL);
        }
        if (!strcmp(action, "stop")) {
            ctx->sunrise_active = 0;
            ctx->sunrise_settled = 0;
            apply_base_layer(ctx, now);
            return send_response(fd, request.id, 1,
                                 "{\"sunrise\":\"off\"}", NULL);
        }
        return send_response(fd, request.id, 0, NULL,
                             "sunrise action must be start or stop");
    }

    return send_response(fd, request.id, 0, NULL, "unknown command");
}

static void close_client(struct client *client)
{
    if (client->fd >= 0)
        close(client->fd);
    client->fd = -1;
    client->length = 0;
}

static void process_client_input(struct daemon_context *ctx,
                                 struct client *client)
{
    char *newline;
    size_t line_length;

    for (;;) {
        newline = memchr(client->input, '\n', client->length);
        if (newline == NULL)
            return;
        line_length = (size_t)(newline - client->input);
        if (line_length > 0 && client->input[line_length - 1] == '\r')
            line_length--;
        client->input[line_length] = '\0';
        if (handle_request(ctx, client->fd, client->input) != 0) {
            close_client(client);
            return;
        }
        line_length = (size_t)(newline - client->input) + 1;
        client->length -= line_length;
        memmove(client->input, client->input + line_length, client->length);
    }
}

static void receive_client(struct daemon_context *ctx, struct client *client)
{
    for (;;) {
        ssize_t n;
        if (client->length >= LE_ADAPTER_MSG_MAX) {
            send_response(client->fd, 0, 0, NULL, "message too large");
            close_client(client);
            return;
        }
        n = recv(client->fd, client->input + client->length,
                 LE_ADAPTER_MSG_MAX - client->length, 0);
        if (n > 0) {
            client->length += (size_t)n;
            process_client_input(ctx, client);
            if (client->fd < 0)
                return;
            continue;
        }
        if (n == 0) {
            close_client(client);
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        close_client(client);
        return;
    }
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -1;
    return 0;
}

static void accept_clients(struct daemon_context *ctx)
{
    for (;;) {
        int fd;
        int slot = -1;
        size_t i;
        fd = accept(ctx->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            le_log_warn( "accept failed: %s", strerror(errno));
            return;
        }
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (ctx->clients[i].fd < 0) {
                slot = (int)i;
                break;
            }
        }
        if (slot < 0) {
            close(fd);
            continue;
        }
        if (set_nonblocking(fd) != 0) {
            close(fd);
            continue;
        }
        ctx->clients[slot].fd = fd;
        ctx->clients[slot].length = 0;
    }
}

static int mkdir_p(const char *path)
{
    char copy[MAX_PATH];
    char *p;
    size_t length;

    length = strlen(path);
    if (length == 0 || length >= sizeof(copy))
        return -1;
    memcpy(copy, path, length + 1);
    for (p = copy + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(copy, 0755) != 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(copy, 0755) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

static int make_listener(const char *path)
{
    struct sockaddr_un address;
    struct stat st;
    int fd;

    if (strlen(path) >= sizeof(address.sun_path)) {
        le_log_error( "socket path is too long");
        return -1;
    }
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            le_log_error( "refusing to unlink non-socket %s", path);
            return -1;
        }
        if (unlink(path) != 0) {
            le_log_error( "cannot unlink stale socket %s: %s", path,
                        strerror(errno));
            return -1;
        }
    } else if (errno != ENOENT) {
        le_log_error( "cannot inspect socket %s: %s", path,
                    strerror(errno));
        return -1;
    }

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path) + 1);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(fd, LED_LISTEN_BACKLOG) != 0 || chmod(path, 0660) != 0 ||
        set_nonblocking(fd) != 0) {
        le_log_error( "cannot create LED socket %s: %s", path,
                    strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

static int daemonize_process(void)
{
    pid_t pid;
    int null_fd;

    pid = fork();
    if (pid < 0)
        return -1;
    if (pid > 0)
        _exit(0);
    if (setsid() < 0)
        return -1;
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid > 0)
        _exit(0);
    umask(027);
    if (chdir("/") != 0)
        return -1;
    null_fd = open("/dev/null", O_RDWR);
    if (null_fd < 0)
        return -1;
    dup2(null_fd, STDIN_FILENO);
    dup2(null_fd, STDOUT_FILENO);
    dup2(null_fd, STDERR_FILENO);
    if (null_fd > STDERR_FILENO)
        close(null_fd);
    return 0;
}

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s [--socket PATH] [--foreground] [--stub] [--startup-animation] [--startup-ready PATH]\n",
            program);
}

int main(int argc, char **argv)
{
    struct daemon_context ctx;
    struct sigaction action;
    int force_stub = 0;
    int startup_animation_requested = 0;
    int i;

    memset(&ctx, 0, sizeof(ctx));
    ctx.visualizer_enabled = 1;
    ctx.listen_fd = -1;
    strncpy(ctx.socket_path, LE_ADAPTER_LED_SOCK,
            sizeof(ctx.socket_path) - 1);
    strncpy(ctx.startup_ready_path, STARTUP_READY_PATH,
            sizeof(ctx.startup_ready_path) - 1);
    for (i = 0; i < MAX_CLIENTS; i++)
        ctx.clients[i].fd = -1;
    le_log_init("ledd", argc, argv);

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--foreground") == 0) {
            ctx.foreground = 1;
        } else if (strcmp(argv[i], "--stub") == 0) {
            force_stub = 1;
        } else if (strcmp(argv[i], "--startup-animation") == 0) {
            startup_animation_requested = 1;
        } else if (strcmp(argv[i], "--startup-ready") == 0 && i + 1 < argc) {
            i++;
            if (argv[i][0] == '\0' || strlen(argv[i]) >= sizeof(ctx.startup_ready_path)) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            strncpy(ctx.startup_ready_path, argv[i],
                    sizeof(ctx.startup_ready_path) - 1);
            ctx.startup_ready_path[sizeof(ctx.startup_ready_path) - 1] = '\0';
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            i++;
            if (strlen(argv[i]) >= sizeof(ctx.socket_path)) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            strncpy(ctx.socket_path, argv[i], sizeof(ctx.socket_path) - 1);
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "--debug") == 0 ||
                   strcmp(argv[i], "--quiet") == 0 || strcmp(argv[i], "--syslog") == 0) {
            /* handled by le_log_init */
        } else {
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (mkdir_p("/run/libreecho") != 0 && strcmp(ctx.socket_path,
                                                   LE_ADAPTER_LED_SOCK) == 0) {
        le_log_error( "cannot create /run/libreecho: %s",
                    strerror(errno));
        return EXIT_FAILURE;
    }
    if (strcmp(ctx.socket_path, LE_ADAPTER_LED_SOCK) != 0) {
        char parent[MAX_PATH];
        char *slash;
        strncpy(parent, ctx.socket_path, sizeof(parent) - 1);
        parent[sizeof(parent) - 1] = '\0';
        slash = strrchr(parent, '/');
        if (slash != NULL && slash != parent) {
            *slash = '\0';
            if (mkdir_p(parent) != 0) {
                le_log_error( "cannot create socket directory %s: %s",
                            parent, strerror(errno));
                return EXIT_FAILURE;
            }
        }
    }

    default_state(&ctx.state);
    load_state(&ctx.state);
    finish_idle_policy_upgrade(&ctx.state);
    /* Sleep light persists its settings but starts off unless the owner
       explicitly opted into restoring it.  Boot diagnostics remain higher
       priority: the base layer is the lowest owner. */
    if (ctx.state.sleep_restore_on_boot &&
        ctx.state.sleep_mode != SLEEP_MODE_OFF) {
        ctx.sleep_active = 1;
        ctx.sleep_started = monotonic_seconds();
        ctx.sleep_expires = ctx.state.sleep_timer_minutes > 0
                          ? ctx.sleep_started +
                            (double)ctx.state.sleep_timer_minutes * 60.0 : 0.0;
    }
    /*
     * Do not overwrite the restored ring colour with the boot profile.
     *
     * The two mean different things: "boot" is what shows while the device
     * starts, "current" is the resting state the owner chose.  Assigning
     * boot over current discarded the setting that had just been loaded, so
     * a ring deliberately turned down to 0% came back at the boot profile's
     * brightness after every restart -- the saved value was read from disk
     * and thrown away on the next line.
     *
     * The startup animation below still uses the boot profile for the boot
     * display; stop_startup_animation() then applies "current", which now
     * really is the owner's setting.
     */
    hardware_detect(&ctx.hw, force_stub);
    if (hardware_claim(&ctx.hw) != 0)
        return EXIT_FAILURE;
    ctx.idle_aurora_started = monotonic_seconds();
    apply_base_state(&ctx, ctx.idle_aurora_started);
    if (startup_animation_requested && !path_is_file(ctx.startup_ready_path)) {
        ctx.startup_animation_active = 1;
        ctx.startup_animation_started = monotonic_seconds();
        ctx.startup_animation_next_frame = ctx.startup_animation_started;
        apply_startup_animation(&ctx, ctx.startup_animation_started);
        le_log_info("green startup animation started");
    }

    if (!ctx.foreground && daemonize_process() != 0) {
        le_log_error( "daemonization failed: %s", strerror(errno));
        return EXIT_FAILURE;
    }

    ctx.listen_fd = make_listener(ctx.socket_path);
    if (ctx.listen_fd < 0)
        return EXIT_FAILURE;

    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    le_log_info( "LED daemon listening on %s", ctx.socket_path);
    while (!stop_requested) {
        struct pollfd fds[1 + MAX_CLIENTS];
        int slots[1 + MAX_CLIENTS];
        nfds_t nfds = 1;
        int timeout = -1;
        int poll_result;
        double now = monotonic_seconds();
        size_t j;

        night_schedule_tick(&ctx, now);
        idle_auto_off_tick(&ctx, now);
        fds[0].fd = ctx.listen_fd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        slots[0] = -1;
        if (ctx.startup_animation_active)
            timeout = STARTUP_FRAME_MS;
        else if (ctx.test_active || ctx.animation_active || ctx.pattern_active ||
                 ctx.visualizer_active || ctx.meter_active)
            timeout = FRAME_MS;
        else if (ctx.sleep_active &&
                 ctx.state.sleep_mode == SLEEP_MODE_PULSE)
            timeout = FRAME_MS;
        else if (ctx.sleep_active && ctx.sleep_expires > 0.0) {
            double remaining = (ctx.sleep_expires - now) * 1000.0;
            timeout = remaining <= 1.0 ? 1 : (int)remaining;
        } else if (ctx.sleep_persist_pending) {
            /* Wake for the owed sleep-state write instead of blocking. */
            double remaining = (ctx.sleep_persist_next - now) * 1000.0;
            timeout = remaining <= 1.0 ? 1 : (int)remaining;
        } else if (ctx.state.night_enabled)
            timeout = night_schedule_timeout(&ctx, now);
        {
            int flush_timeout = output_flush_timeout(&ctx, now);
            int auto_off_timeout = idle_auto_off_timeout(&ctx, now);
            if (flush_timeout >= 0 && (timeout < 0 || flush_timeout < timeout))
                timeout = flush_timeout;
            if (auto_off_timeout >= 0 &&
                (timeout < 0 || auto_off_timeout < timeout))
                timeout = auto_off_timeout;
            {
                int sunrise_wait = sunrise_timeout(&ctx, now);
                int aurora_wait = idle_aurora_timeout(&ctx);

                if (sunrise_wait >= 0 && (timeout < 0 || sunrise_wait < timeout))
                    timeout = sunrise_wait;
                if (aurora_wait >= 0 && (timeout < 0 || aurora_wait < timeout))
                    timeout = aurora_wait;
            }
        }

        for (j = 0; j < MAX_CLIENTS; j++) {
            if (ctx.clients[j].fd >= 0) {
                fds[nfds].fd = ctx.clients[j].fd;
                fds[nfds].events = POLLIN;
                fds[nfds].revents = 0;
                slots[nfds] = (int)j;
                nfds++;
            }
        }

        poll_result = poll(fds, nfds, timeout);
        if (poll_result < 0) {
            if (errno == EINTR)
                continue;
            le_log_error( "poll failed: %s", strerror(errno));
            break;
        }
        if (fds[0].revents & POLLIN)
            accept_clients(&ctx);
        for (j = 1; j < nfds; j++) {
            int slot = slots[j];
            if (slot >= 0 && ctx.clients[slot].fd >= 0 &&
                (fds[j].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)))
                receive_client(&ctx, &ctx.clients[slot]);
        }
        now = monotonic_seconds();
        if (ctx.startup_animation_active || ctx.test_active ||
            ctx.animation_active || ctx.pattern_active ||
            ctx.visualizer_active || ctx.meter_active ||
            (ctx.sleep_active &&
             ctx.state.sleep_mode == SLEEP_MODE_PULSE) ||
            idle_aurora_active(&ctx))
            update_animation(&ctx, now);
        sleep_tick(&ctx, now);
        sunrise_tick(&ctx, now);
        night_schedule_tick(&ctx, now);
        (void)output_flush(&ctx, monotonic_seconds(), 0);
    }

    for (i = 0; i < MAX_CLIENTS; i++)
        close_client(&ctx.clients[i]);
    hardware_apply(&ctx, &(struct colour){0, 0, 0, 0});
    (void)output_flush(&ctx, monotonic_seconds(), 1);
    if (ctx.listen_fd >= 0)
        close(ctx.listen_fd);
    unlink(ctx.socket_path);
    le_log_info( "LED daemon stopped");
    return EXIT_SUCCESS;
}
