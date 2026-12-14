#define _POSIX_C_SOURCE 200809L
#define LE_TIMERD_TESTING
#define main timerd_program_main
#include "../src/adapter/timerd.c"
#undef main

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/*
 * The scheduled times below are written as UTC offsets from SYNCED_EPOCH
 * (`+ 7 * 3600 + 1800` for 07:30), while the scheduler resolves a wall-clock
 * hour with mktime() in the host's zone.  Pinning TZ makes the two agree; on a
 * host set to Europe/Zurich the same test failed by exactly one hour.
 */
static void pin_utc_zone(void)
{
    if (setenv("TZ", "UTC", 1) == 0)
        tzset();
}

#define BOOT_EPOCH 10LL
#define SYNCED_EPOCH 1767225600LL

static void write_text(const char *path, const char *text)
{
    FILE *file = fopen(path, "w");

    assert(file != NULL);
    assert(fputs(text, file) >= 0);
    assert(fclose(file) == 0);
}

static void read_text(const char *path, char *out, size_t size)
{
    FILE *file = fopen(path, "r");
    size_t length;

    assert(file != NULL);
    length = fread(out, 1, size - 1, file);
    assert(!ferror(file));
    out[length] = '\0';
    assert(fclose(file) == 0);
}

static void assert_audio_refresh_and_snapshot(const char *path,
                                              const char *backup)
{
    struct context context;
    char text[256];

    memset(&context, 0, sizeof(context));
    context.state_path = path;
    context.state_loaded = 1;
    le_timer_set_init(&context.timers);
    unlink(path);
    unlink(backup);
    unlink("/tmp/libreecho-timer-persistence-test.tmp");
    unlink("/tmp/libreecho-timer-persistence-test.bak.tmp");
    assert(le_timer_add_countdown(&context.timers, 1, "ring", 0, NULL) ==
           LE_TIMER_OK);
    assert(le_timer_add_countdown(&context.timers, 10, "pending", 1000,
                                  NULL) == LE_TIMER_OK);
    le_timerd_test_monotonic_enabled = 1;
    le_timerd_test_monotonic_ms = 1000;
    assert(le_timer_step(&context.timers, 1000, SYNCED_EPOCH, NULL, 0) == 1);
    assert(!alarm_ringing(&context));
    context.timers.timers[0].kind = LE_TIMER_ALARM;
    assert(alarm_ringing(&context));
    context.timers.timers[0].reminder = 1;
    assert(!alarm_ringing(&context));
    context.timers.timers[0].reminder = 0;
    context.timers.timers[0].kind = LE_TIMER_COUNTDOWN;
    context.next_ring_ms = 0;
    le_timerd_test_block_audio_ms = 2000;
    ring_tick(&context, 1000);
    assert(le_timerd_test_monotonic_ms == 3000);
    assert(context.next_ring_ms == 5000);

    context.dirty = 1;
    save_if_dirty(&context, monotonic_ms(), SYNCED_EPOCH);
    assert(context.dirty == 0);
    read_text(path, text, sizeof(text));
    /* A stale pre-cue snapshot would serialize 1767225610 instead. */
    assert(strstr(text, "v3 countdown 2 1767225608 @hex:70656e64696e67") != NULL);
    le_timerd_test_monotonic_enabled = 0;
}

static void assert_post_commit_retry(const char *path, const char *backup,
                                     int *failure_hook)
{
    struct context context;
    char text[256];

    memset(&context, 0, sizeof(context));
    context.state_path = path;
    context.state_loaded = 1;
    le_timer_set_init(&context.timers);
    unlink(path);
    unlink(backup);
    write_text(path, "old schedule\n");
    assert(le_timer_add_countdown(&context.timers, 600, "committed", 0,
                                  NULL) == LE_TIMER_OK);
    *failure_hook = 1;
    assert(state_save(&context) == STATE_SAVE_COMMITTED_DURABILITY_FAILED);
    assert(context.state_commit_pending == 1);
    read_text(path, text, sizeof(text));
    assert(strstr(text, "@hex:636f6d6d6974746564") != NULL);
    read_text(backup, text, sizeof(text));
    assert(!strcmp(text, "old schedule\n"));

    /* The committed state remains dirty until durability succeeds, but retry
       must not rotate the new file over the old backup. */
    context.dirty = 1;
    save_if_dirty(&context, 1000, SYNCED_EPOCH);
    assert(context.dirty == 0);
    assert(context.state_commit_pending == 0);
    read_text(backup, text, sizeof(text));
    assert(!strcmp(text, "old schedule\n"));
    read_text(path, text, sizeof(text));
    assert(strstr(text, "@hex:636f6d6d6974746564") != NULL);
}

int main(void)
{
    const char *path = "/tmp/libreecho-timer-persistence-test";

    pin_utc_zone();
    char backup[128];
    char text[256];
    struct context context;
    struct stat info;
    unsigned int fired[LE_TIMER_MAX];

    snprintf(backup, sizeof(backup), "%s.bak", path);
    unlink(path);
    unlink(backup);
    unlink("/tmp/libreecho-timer-persistence-test.tmp");
    unlink("/tmp/libreecho-timer-persistence-test.bak.tmp");

    memset(&context, 0, sizeof(context));
    context.state_path = path;
    le_timer_set_init(&context.timers);
    write_text(path, "alarm 1767225630 wake\ncountdown 1767225630 pasta\n");

    /* An invalid boot clock must leave the file and records untouched. */
    assert(state_load_at(&context, 1000, BOOT_EPOCH) == 0);
    assert(le_timer_active_count(&context.timers) == 0);
    read_text(path, text, sizeof(text));
    assert(strstr(text, "alarm 1767225630 wake") != NULL);

    /* Deferred restoration must be retried before the normal 60-second poll
       cap, otherwise NTP can leave the persisted schedule invisible. */
    assert(timer_poll_timeout(&context, 1000, BOOT_EPOCH) == RESTORE_RETRY_MS);
    context.state_loaded = 1;
    assert(timer_poll_timeout(&context, 1000, BOOT_EPOCH) == POLL_CAP_MS);
    context.state_loaded = 0;

    /* A change made before NTP must remain dirty until a valid save. */
    assert(le_timer_add_countdown(&context.timers, 600, "new", 1000, NULL) ==
           LE_TIMER_OK);
    context.dirty = 1;
    save_if_dirty(&context, 1000, BOOT_EPOCH);
    assert(context.dirty == 1);
    read_text(path, text, sizeof(text));
    assert(strstr(text, "alarm 1767225630 wake") != NULL);

    /* A wall-clock transition must restore deferred state before allowing the
       dirty pre-sync change to replace the persisted schedule. The save path
       owns this ordering so every save caller gets the same protection. */
    assert(context.state_loaded == 0);
    save_if_dirty(&context, 1500, SYNCED_EPOCH);
    assert(context.state_loaded == 1);
    assert(context.dirty == 0);
    assert(le_timer_active_count(&context.timers) == 3);
    read_text(path, text, sizeof(text));
    assert(strstr(text, "v3 alarm 2 1767225630 @hex:77616b65") != NULL);
    assert(strstr(text, "v3 countdown 3 1767225630 @hex:7061737461") != NULL);
    assert(strstr(text, "v3 countdown 1 1767226199 @hex:6e6577") != NULL);

    /* Once NTP makes the clock valid, both records restore deterministically. */
    le_timer_set_init(&context.timers);
    write_text(path, "alarm 1767225630 wake\ncountdown 1767225630 pasta\n");
    assert(state_load_at(&context, 5000, SYNCED_EPOCH + 60) == 1);
    assert(le_timer_active_count(&context.timers) == 2);
    assert(le_timer_step(&context.timers, 5000, SYNCED_EPOCH + 60,
                         fired, LE_TIMER_MAX) == 2);
    assert(le_timer_ringing_count(&context.timers) == 2);

    /* Records older than the scheduler grace are reported as missed. */
    le_timer_set_init(&context.timers);
    write_text(path, "alarm 1767225599 stale\n");
    assert(state_load_at(&context, 5000, SYNCED_EPOCH + 60) == 1);
    assert(le_timer_active_count(&context.timers) == 0);
    assert(context.timers.missed == 1);

    /* Saves are private, preserve the previous copy, and leave no temp file. */
    le_timer_set_init(&context.timers);
    assert(le_timer_add_countdown(&context.timers, 600, "new", 0, NULL) ==
           LE_TIMER_OK);
    write_text(path, "old state\n");
    assert(chmod(path, 0644) == 0);
    assert(state_save(&context) == 1);
    assert(stat(path, &info) == 0 && (info.st_mode & 0777) == 0600);
    assert(stat(backup, &info) == 0 && (info.st_mode & 0777) == 0600);
    read_text(backup, text, sizeof(text));
    assert(!strcmp(text, "old state\n"));
    read_text(path, text, sizeof(text));
    assert(strstr(text, "v3 countdown ") == text);
    assert(access("/tmp/libreecho-timer-persistence-test.tmp", F_OK) < 0);
    assert(access("/tmp/libreecho-timer-persistence-test.bak.tmp", F_OK) < 0);

    /* New records encode labels so leading whitespace survives the restart
       boundary that the legacy whitespace-delimited format could not preserve. */
    {
        struct context whitespace;
        struct le_timer *timer;

        memset(&whitespace, 0, sizeof(whitespace));
        whitespace.state_path = path;
        whitespace.state_loaded = 1;
        le_timer_set_init(&whitespace.timers);
        assert(le_timer_add_countdown(&whitespace.timers, 600, "  tea", 0,
                                      NULL) == LE_TIMER_OK);
        assert(state_save_at(&whitespace, 0, SYNCED_EPOCH) == STATE_SAVE_OK);
        read_text(path, text, sizeof(text));
        assert(strstr(text, "v3 countdown 1 1767226200 @hex:2020746561") != NULL);

        le_timer_set_init(&whitespace.timers);
        assert(state_load_at(&whitespace, 0, SYNCED_EPOCH) == 1);
        timer = le_timer_find(&whitespace.timers, 1);
        assert(timer != NULL && !strcmp(timer->label, "  tea"));
        unlink(path);
        unlink(backup);
    }

    /* Legacy records have no format marker, so an @hex: prefix is literal
       user data rather than the v2 encoding. */
    {
        struct context legacy;
        struct le_timer *timer;

        memset(&legacy, 0, sizeof(legacy));
        legacy.state_path = path;
        le_timer_set_init(&legacy.timers);
        write_text(path, "countdown 1767226200 @hex:tea\n");
        assert(state_load_at(&legacy, 0, SYNCED_EPOCH) == 1);
        timer = le_timer_find(&legacy.timers, 1);
        assert(timer != NULL && !strcmp(timer->label, "@hex:tea"));
        le_timer_set_init(&legacy.timers);
        write_text(path, "countdown 1767226200   tea\n");
        assert(state_load_at(&legacy, 0, SYNCED_EPOCH) == 1);
        timer = le_timer_find(&legacy.timers, 1);
        assert(timer != NULL && !strcmp(timer->label, "  tea"));
        unlink(path);
        unlink(backup);
    }

    /* V3 records preserve sparse ids and advance allocation past the highest
       restored id instead of renumbering the schedule. */
    {
        struct context with_ids;
        struct le_timer *first;
        struct le_timer *second;
        unsigned int next = 0;

        memset(&with_ids, 0, sizeof(with_ids));
        with_ids.state_path = path;
        le_timer_set_init(&with_ids.timers);
        write_text(path,
                   "v3 countdown 2 1767226200 @hex:74776f\n"
                   "v3 countdown 3 1767226200 @hex:7468726565\n");
        assert(state_load_at(&with_ids, 0, SYNCED_EPOCH) == 1);
        first = le_timer_find(&with_ids.timers, 2);
        second = le_timer_find(&with_ids.timers, 3);
        assert(first != NULL && second != NULL);
        assert(le_timer_add_countdown(&with_ids.timers, 60, "four",
                                      0, &next) == LE_TIMER_OK);
        assert(next == 4);
        unlink(path);
        unlink(backup);
    }

    unlink(path);
    unlink(backup);

    /* A present malformed id is a protocol error, not dismiss-all. */
    {
        char response[256];
        struct context protocol;

        memset(&protocol, 0, sizeof(protocol));
        le_timer_set_init(&protocol.timers);
        assert(le_timer_add_countdown(&protocol.timers, 1, "ring", 0, NULL) ==
               LE_TIMER_OK);
        assert(le_timer_step(&protocol.timers, 1000, SYNCED_EPOCH, NULL, 0) ==
               1);
        assert(dispatch(&protocol, "dismiss", "{\"id\":\"bad\"}", 7,
                        response, sizeof(response)) > 0);
        assert(strstr(response, "\"ok\":false") != NULL);
        assert(le_timer_ringing_count(&protocol.timers) == 1);
        assert(dispatch(&protocol, "dismiss", "{\"id\":0}", 7, response,
                        sizeof(response)) > 0);
        assert(strstr(response, "\"ok\":false") != NULL);
        assert(le_timer_ringing_count(&protocol.timers) == 1);
        assert(dispatch(&protocol, "dismiss", "{\"id\":1.5}", 7,
                        response, sizeof(response)) > 0);
        assert(strstr(response, "\"ok\":false") != NULL);
        assert(le_timer_ringing_count(&protocol.timers) == 1);
        assert(dispatch(&protocol, "dismiss", "{}", 7, response,
                        sizeof(response)) > 0);
        assert(strstr(response, "\"ok\":true") != NULL);
        assert(le_timer_ringing_count(&protocol.timers) == 0);
    }

    /* A direct cancel at the due boundary must step before checking state. */
    {
        struct context boundary;
        char response[256];

        memset(&boundary, 0, sizeof(boundary));
        le_timer_set_init(&boundary.timers);
        assert(le_timer_add_countdown(&boundary.timers, 1, "boundary", 0,
                                      NULL) == LE_TIMER_OK);
        le_timerd_test_monotonic_enabled = 1;
        le_timerd_test_monotonic_ms = 1000;
        assert(dispatch(&boundary, "cancel", "{\"id\":1}", 8,
                         response, sizeof(response)) > 0);
        assert(strstr(response, "\"ok\":false") != NULL);
        assert(le_timer_ringing_count(&boundary.timers) == 1);
        le_timerd_test_monotonic_enabled = 0;
    }

    assert_audio_refresh_and_snapshot(path, backup);
    assert_post_commit_retry(path, backup, &le_timerd_test_fail_chmod);
    assert_post_commit_retry(path, backup, &le_timerd_test_fail_parent_fsync);

    /* A repeating alarm persists as a v4 record with its days and its set
       time, and reloads as the same alarm. */
    {
        struct context repeat;
        struct context restored;
        char rtext[512];
        unsigned int alarm_id = 0;
        struct le_timer *timer;
        long long due;

        unlink(path);
        unlink(backup);
        memset(&repeat, 0, sizeof(repeat));
        repeat.state_path = path;
        repeat.state_loaded = 1;
        le_timer_set_init(&repeat.timers);
        assert(le_timer_add_repeat_alarm(&repeat.timers, 7, 30, 0x3eU, "work",
                                         SYNCED_EPOCH, &alarm_id) == LE_TIMER_OK);
        assert(state_save_at(&repeat, 1000, SYNCED_EPOCH) == STATE_SAVE_OK);
        read_text(path, rtext, sizeof(rtext));
        assert(strstr(rtext, "v4 alarm ") != NULL);
        assert(strstr(rtext, " 62 7 30 ") != NULL);

        memset(&restored, 0, sizeof(restored));
        restored.state_path = path;
        le_timer_set_init(&restored.timers);
        assert(state_load_at(&restored, 1000, SYNCED_EPOCH) == 1);
        timer = le_timer_find(&restored.timers, alarm_id);
        assert(timer && timer->repeat_days == 0x3eU && timer->hour == 7 &&
               timer->minute == 30 && !strcmp(timer->label, "work"));
        assert(timer->due_epoch == SYNCED_EPOCH + 7 * 3600LL + 1800LL);
        assert(restored.timers.missed == 0);

        /* A snoozed repeating alarm keeps its repeat and its set time, while
           its due instant moves to the snooze. */
        due = timer->due_epoch;
        repeat.state_loaded = 1;
        assert(le_timer_step(&repeat.timers, 2000, due, NULL, 0) == 1);
        assert(le_timer_snooze_ringing(&repeat.timers, due + 5) == 1);
        assert(state_save_at(&repeat, 3000, due + 5) == STATE_SAVE_OK);
        memset(&restored, 0, sizeof(restored));
        restored.state_path = path;
        le_timer_set_init(&restored.timers);
        assert(state_load_at(&restored, 1000, due + 10) == 1);
        timer = le_timer_find(&restored.timers, alarm_id);
        assert(timer && timer->repeat_days == 0x3eU && timer->hour == 7 &&
               timer->minute == 30);
        assert(timer->due_epoch == due + 5 + LE_TIMER_SNOOZE_SECONDS);
    }

    /* Reminders persist as v5 records with their time and days, reload as
       reminders, and a v5 line this build cannot parse is skipped. */
    {
        struct context reminders;
        struct context restored;
        char rtext[768];
        unsigned int once_id = 0, repeat_id = 0, countdown_id = 0;
        struct le_timer *timer;

        unlink(path);
        unlink(backup);
        memset(&reminders, 0, sizeof(reminders));
        reminders.state_path = path;
        reminders.state_loaded = 1;
        le_timer_set_init(&reminders.timers);
        assert(le_timer_add_reminder(&reminders.timers, 7, 30, 0, "pills",
                                     SYNCED_EPOCH, &once_id) == LE_TIMER_OK);
        assert(le_timer_add_reminder(&reminders.timers, 8, 0, 0x3eU,
                                     "standup", SYNCED_EPOCH, &repeat_id) ==
               LE_TIMER_OK);
        assert(le_timer_add_countdown(&reminders.timers, 600, "tea", 1000,
                                      &countdown_id) == LE_TIMER_OK);
        assert(state_save_at(&reminders, 1000, SYNCED_EPOCH) == STATE_SAVE_OK);
        read_text(path, rtext, sizeof(rtext));
        /* Fresh schedule: the one-off is id 1, the repeat id 2, the countdown 3. */
        assert(once_id == 1 && repeat_id == 2 && countdown_id == 3);
        assert(strstr(rtext, "v5 reminder 1 ") != NULL);
        assert(strstr(rtext, " 0 7 30 @hex:70696c6c73") != NULL);
        assert(strstr(rtext, "v5 reminder 2 ") != NULL);
        assert(strstr(rtext, " 62 8 0 @hex:7374616e647570") != NULL);
        assert(strstr(rtext, "v3 countdown 3 ") != NULL);
        assert(strstr(rtext, "v4 alarm ") == NULL);

        memset(&restored, 0, sizeof(restored));
        restored.state_path = path;
        le_timer_set_init(&restored.timers);
        assert(state_load_at(&restored, 1000, SYNCED_EPOCH) == 1);
        timer = le_timer_find(&restored.timers, once_id);
        assert(timer && timer->reminder == 1 && timer->repeat_days == 0 &&
               timer->hour == 7 && timer->minute == 30 &&
               !strcmp(timer->label, "pills"));
        timer = le_timer_find(&restored.timers, repeat_id);
        assert(timer && timer->reminder == 1 && timer->repeat_days == 0x3eU &&
               timer->hour == 8 && timer->minute == 0);
        timer = le_timer_find(&restored.timers, countdown_id);
        assert(timer && timer->reminder == 0 && timer->kind == LE_TIMER_COUNTDOWN);
        assert(restored.timers.missed == 0);

        /* An unparseable v5 line is skipped and the rest still loads. */
        write_text(path, "v5 reminder notanid 1 0 7 30 @hex:61\n"
                         "v3 countdown 9 1767226200 @hex:6f6e65\n");
        memset(&restored, 0, sizeof(restored));
        restored.state_path = path;
        le_timer_set_init(&restored.timers);
        assert(state_load_at(&restored, 1000, SYNCED_EPOCH) == 1);
        assert(le_timer_active_count(&restored.timers) == 1);
        assert(le_timer_find(&restored.timers, 9) != NULL);

        /* A due reminder is announced once and cleared; a one-off leaves the
           schedule, a repeating reminder moves to its next occurrence. The
           speech socket does not exist here, so the announcement is logged
           and dropped, which is the documented fallback. */
        memset(&reminders, 0, sizeof(reminders));
        reminders.state_path = path;
        reminders.state_loaded = 1;
        reminders.tts_socket = "/nonexistent/tts.sock";
        reminders.audio_sock = "/nonexistent/audio.sock";
        le_timer_set_init(&reminders.timers);
        assert(le_timer_add_reminder(&reminders.timers, 7, 30, 0, "pills",
                                     SYNCED_EPOCH, &once_id) == LE_TIMER_OK);
        assert(le_timer_add_reminder(&reminders.timers, 8, 0, 0x7fU, "daily",
                                     SYNCED_EPOCH, &repeat_id) == LE_TIMER_OK);
        le_timerd_test_block_audio_ms = 1;
        /* The loop's step rings a due reminder first; announce then clears it. */
        assert(le_timer_step(&reminders.timers, 1000, SYNCED_EPOCH + 7 * 3600LL + 1800LL,
                             NULL, 0) == 1);
        announce_reminder(&reminders, once_id, SYNCED_EPOCH + 7 * 3600LL + 1800LL);
        assert(le_timer_find(&reminders.timers, once_id) == NULL);
        /* The daily reminder was not announced, so it keeps its 08:00 instant. */
        timer = le_timer_find(&reminders.timers, repeat_id);
        assert(timer && timer->state == LE_TIMER_STATE_PENDING);
        assert(timer->due_epoch == SYNCED_EPOCH + 8 * 3600LL);
        assert(reminders.dirty == 1);

        /* Announcing the daily one moves it to the next day, not the same time. */
        assert(le_timer_step(&reminders.timers, 1000, SYNCED_EPOCH + 8 * 3600LL,
                             NULL, 0) == 1);
        announce_reminder(&reminders, repeat_id, SYNCED_EPOCH + 8 * 3600LL);
        timer = le_timer_find(&reminders.timers, repeat_id);
        assert(timer && timer->state == LE_TIMER_STATE_PENDING);
        assert(timer->due_epoch == SYNCED_EPOCH + 86400LL + 8 * 3600LL);
    }

    /* A one-off alarm keeps its local time across a restart (saved as a v4
       record with no repeat days, which older daemons read as a one-off) so a
       later zone change can move it; a snoozed one is saved as a plain v3
       one-off because its due instant is relative time. Old v3 files load
       without a local time. */
    {
        struct context zone;
        unsigned int plain = 0, snz = 0;

        setenv("TZ", "UTC0", 1);
        tzset();
        memset(&zone, 0, sizeof(zone));
        zone.state_path = path;
        zone.state_loaded = 1;
        le_timer_set_init(&zone.timers);
        unlink(path);
        assert(le_timer_add_alarm(&zone.timers, SYNCED_EPOCH + 9 * 3600LL,
                                  "p", SYNCED_EPOCH, &plain) == LE_TIMER_OK);
        assert(le_timer_add_alarm(&zone.timers, SYNCED_EPOCH + 10 * 3600LL,
                                  "s", SYNCED_EPOCH, &snz) == LE_TIMER_OK);
        le_timer_find(&zone.timers, snz)->snoozed = 1;
        assert(state_save_at(&zone, 1000, SYNCED_EPOCH) == STATE_SAVE_OK);
        read_text(path, text, sizeof(text));
        assert(strstr(text, "v4 alarm 1 1767258000 0 9 0 @hex:70") != NULL);
        assert(strstr(text, "v3 alarm 2 1767261600 @hex:73") != NULL);

        le_timer_set_init(&zone.timers);
        assert(state_load_at(&zone, 1000, SYNCED_EPOCH) == 1);
        assert(le_timer_find(&zone.timers, 1)->local_time == 1);
        assert(le_timer_find(&zone.timers, 2)->local_time == 0);
        /* The loop's zone hook: a new zone moves the restored 09:00 alarm. */
        setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
        tzset();
        assert(le_timer_rezone(&zone.timers, SYNCED_EPOCH) == 1);
        assert(le_timer_find(&zone.timers, 1)->due_epoch ==
               SYNCED_EPOCH + 8 * 3600LL);
        assert(le_timer_find(&zone.timers, 2)->due_epoch ==
               SYNCED_EPOCH + 10 * 3600LL);
        setenv("TZ", "UTC0", 1);
        tzset();
    }

    puts("timer persistence: ok");
    return 0;
}
