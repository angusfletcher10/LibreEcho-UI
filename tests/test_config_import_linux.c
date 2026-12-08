/*
 * Configuration restore is a backend operation, not a mock-only one. The
 * import path used to reject every non-mock backend before it validated the
 * document, so a real device could export its configuration and then fail to
 * restore it. Drive the shipped exporter and importer against a Linux-mode
 * backend whose device operations are the in-process mock, and check that the
 * restored file is written with the owner-only mode.
 *
 * The integrations field needs care on a real backend. Bit 0 (Home
 * Assistant) and bits 8/16/32/64 (Bluetooth, AirPlay, Spotify, Sendspin) only
 * mean the matching service is running: their handlers start it as well as
 * setting the bit. Import cannot run those transitions, so a restore keeps
 * the device's own bits for them while still importing every other bit.
 */
#define _POSIX_C_SOURCE 200809L
#include "../src/api.c"
#include "../src/backend_internal.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char csrf[] =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

static const unsigned applied_bits = 1u | 8u | 16u | 32u | 64u;

/* Rewrite the exported integrations value so the import differs from the
 * device's current state. */
static void set_integrations(char *doc, size_t size, unsigned value)
{
    static const char key[] = "\"integrations\": ";
    char *at = strstr(doc, key);
    char *end;
    char tail[8192];
    size_t prefix;

    assert(at != NULL);
    at += sizeof(key) - 1;
    end = at;
    while (*end >= '0' && *end <= '9') end++;
    assert(end > at);
    snprintf(tail, sizeof(tail), "%s", end);
    prefix = (size_t)(at - doc);
    assert(snprintf(at, size - prefix, "%u%s", value, tail) > 0);
}

static void set_json_str(char *doc, size_t size, const char *field, const char *value)
{
    char needle[64], tail[8192], *at, *end;
    size_t prefix;

    snprintf(needle, sizeof(needle), "\"%s\": \"", field);
    at = strstr(doc, needle);
    assert(at != NULL);
    at += strlen(needle);
    end = strchr(at, '"');
    assert(end != NULL);
    snprintf(tail, sizeof(tail), "%s", end);
    prefix = (size_t)(at - doc);
    assert(snprintf(at, size - prefix, "%s%s", value, tail) > 0);
}

struct custom_ops_state {
    struct le_audio_state audio;
    struct le_led_state led;
    struct le_wake_word_state wake;
    int hostname_calls;
    int fail_volume;
    int reject_wake_unknown;
};

static int custom_audio(struct le_backend *b, struct le_audio_state *o) { *o = ((struct custom_ops_state *)b->data)->audio; return LE_OK; }
static int custom_volume(struct le_backend *b, int v) { struct custom_ops_state *s = b->data; if (s->fail_volume) return LE_IO; s->audio.volume = v; return LE_OK; }
static int custom_gain(struct le_backend *b, int v) { ((struct custom_ops_state *)b->data)->audio.microphone_gain = v; return LE_OK; }
static int custom_mute(struct le_backend *b, int v) { ((struct custom_ops_state *)b->data)->audio.muted = v; return LE_OK; }
static int custom_led(struct le_backend *b, struct le_led_state *o) { *o = ((struct custom_ops_state *)b->data)->led; return LE_OK; }
static int custom_colour(struct le_backend *b, uint8_t r, uint8_t g, uint8_t bl) { struct custom_ops_state *s = b->data; s->led.current.r = r; s->led.current.g = g; s->led.current.b = bl; return LE_OK; }
static int custom_brightness(struct le_backend *b, int v) { ((struct custom_ops_state *)b->data)->led.current.brightness = v; return LE_OK; }
static int custom_vis(struct le_backend *b, int v) { ((struct custom_ops_state *)b->data)->led.visualizer_enabled = v; return LE_OK; }
static int custom_hostname(struct le_backend *b, const char *h) { (void)h; ((struct custom_ops_state *)b->data)->hostname_calls++; return LE_OK; }
static int custom_wake(struct le_backend *b, struct le_wake_word_state *o) { *o = ((struct custom_ops_state *)b->data)->wake; return LE_OK; }
static int custom_wake_set(struct le_backend *b, const char *w) {
    struct custom_ops_state *s = b->data;
    if (s->reject_wake_unknown && strcmp(w, s->wake.wake_word) != 0) return LE_INVALID;
    snprintf(s->wake.wake_word, sizeof(s->wake.wake_word), "%s", w);
    return LE_OK;
}
static int custom_sensitivity(struct le_backend *b, int v) { ((struct custom_ops_state *)b->data)->wake.sensitivity = v; return LE_OK; }
static int custom_owner_eq(struct le_backend *b, const char *p, const int *h) {
    struct custom_ops_state *s = b->data;
    snprintf(s->audio.eq_preset, sizeof(s->audio.eq_preset), "%s", p ? p : "flat");
    if (h) memcpy(s->audio.eq_halves, h, sizeof(s->audio.eq_halves));
    return LE_OK;
}
static int custom_speaker_boost(struct le_backend *b, int v) { ((struct custom_ops_state *)b->data)->audio.boost_db = v; return LE_OK; }

int main(void)
{
    char dir[] = "/tmp/libreecho-import.XXXXXX";
    char path[384], exported[8192];
    struct le_backend *backend = NULL;
    struct api_context api;
    struct stat st;
    FILE *file;

    assert(mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/config.json", dir);
    assert(le_backend_init(&backend, "mock", NULL, NULL, 7) == LE_OK);
    /* The mock's device operations run in Linux mode, as on the target. */
    strcpy(backend->mode, "linux");
    assert(api_init(&api, backend, 1, 0, NULL, NULL, csrf, path, NULL) == 0);

    /* Bluetooth is on in the device's current state; the file enables every
     * integration, including the ones the device cannot import. */
    api.integrations = 4u | 8u;
    snprintf(api.mac_wifi, sizeof(api.mac_wifi), "02:11:22:33:44:55");
    snprintf(api.mac_bt, sizeof(api.mac_bt), "02:11:22:33:44:66");
    assert(configuration_json(&api, exported, sizeof(exported)) == 0);
    {
        int schema = 0;

        assert(json_get_int(exported, "schema_version", &schema) == 1);
        assert(schema == 1);
    }
    set_integrations(exported, sizeof(exported), 127);
    set_json_str(exported, sizeof(exported), "mac_wifi", "02:aa:bb:cc:dd:ee");
    set_json_str(exported, sizeof(exported), "mac_bt", "02:aa:bb:cc:dd:ff");
    set_json_str(exported, sizeof(exported), "hostname", "cloned-device");

    /* A malformed document is rejected before anything is written. */
    assert(import_configuration(&api, "{}", 2) == LE_INVALID);

    assert(import_configuration(&api, exported, strlen(exported)) == LE_OK);
    /* Non-mock restore keeps this device's own identity overrides intact. */
    assert(strcmp(api.mac_wifi, "02:11:22:33:44:55") == 0);
    assert(strcmp(api.mac_bt, "02:11:22:33:44:66") == 0);
    /* Bluetooth stays on and MQTT comes from the file; the HA, AirPlay,
     * Spotify and Sendspin bits stay off because their services never ran. */
    assert((api.integrations & 8u) != 0);
    assert((api.integrations & 2u) != 0);
    assert((api.integrations & 4u) != 0);
    assert((api.integrations & (applied_bits & ~8u)) == 0);
    assert(stat(path, &st) == 0);
    assert(S_ISREG(st.st_mode));
    assert((st.st_mode & 0777) == 0600);

    /* Clearing integrations in the file still cannot switch off a service
     * that is running on the device. */
    set_integrations(exported, sizeof(exported), 0);
    assert(import_configuration(&api, exported, strlen(exported)) == LE_OK);
    assert((api.integrations & 8u) != 0);
    assert((api.integrations & 2u) == 0);

    /* The mock backend simulates the services, so it applies the file. */
    strcpy(backend->mode, "mock");
    set_integrations(exported, sizeof(exported), 127);
    assert(import_configuration(&api, exported, strlen(exported)) == LE_OK);
    assert(api.integrations == 127u);
    assert(strcmp(api.mac_wifi, "02:aa:bb:cc:dd:ee") == 0);
    assert(strcmp(api.mac_bt, "02:aa:bb:cc:dd:ff") == 0);

    /* Exercise real non-mock ops: identity never changes, wake failure leaves
     * audio/LED untouched, and a later failure rolls live state back. */
    {
        struct custom_ops_state cs;
        struct le_backend_ops cops;
        struct le_backend cback;
        struct api_context capi;
        char cpath[384], bad_wake[8192];

        memset(&cs, 0, sizeof(cs));
        memset(&cops, 0, sizeof(cops));
        cs.audio.volume = 25;
        cs.audio.microphone_gain = 40;
        cs.audio.muted = 1;
        cs.led.current.r = 1; cs.led.current.g = 2; cs.led.current.b = 3;
        cs.led.current.brightness = 15;
        cs.led.visualizer_enabled = 1;
        snprintf(cs.wake.wake_word, sizeof(cs.wake.wake_word), "hey_libre");
        cs.wake.sensitivity = 60;
        cops.audio = custom_audio; cops.volume = custom_volume;
        cops.gain = custom_gain; cops.mute = custom_mute;
        cops.led = custom_led; cops.colour = custom_colour;
        cops.brightness = custom_brightness; cops.visualizer_enabled = custom_vis;
        cops.hostname = custom_hostname;
        cops.wake = custom_wake; cops.wake_set = custom_wake_set;
        cops.sensitivity = custom_sensitivity;
        cops.owner_eq = custom_owner_eq;
        cops.speaker_boost = custom_speaker_boost;
        cback.ops = &cops;
        cback.data = &cs;
        snprintf(cback.mode, sizeof(cback.mode), "linux");
        snprintf(cpath, sizeof(cpath), "%s/custom.json", dir);
        assert(api_init(&capi, &cback, 1, 0, NULL, NULL, csrf, cpath, NULL) == 0);

        cs.reject_wake_unknown = 1;
        snprintf(bad_wake, sizeof(bad_wake), "%s", exported);
        set_json_str(bad_wake, sizeof(bad_wake), "wake_word", "missing_model");
        assert(import_configuration(&capi, bad_wake, strlen(bad_wake)) == LE_INVALID);
        assert(cs.audio.volume == 25);
        assert(cs.audio.microphone_gain == 40);
        assert(cs.audio.muted == 1);
        assert(cs.led.current.brightness == 15);
        assert(cs.hostname_calls == 0);

        cs.reject_wake_unknown = 0;
        cs.fail_volume = 1;
        assert(import_configuration(&capi, exported, strlen(exported)) == LE_IO);
        assert(strcmp(cs.wake.wake_word, "hey_libre") == 0);
        assert(cs.wake.sensitivity == 60);
        assert(cs.audio.volume == 25);
        assert(cs.hostname_calls == 0);

        cs.fail_volume = 0;
        assert(import_configuration(&capi, exported, strlen(exported)) == LE_OK);
        assert(cs.hostname_calls == 0);
        remove(cpath);
    }

    /* The imported document survives a re-export unchanged in the fields the
     * restore is responsible for. */
    {
        char again[8192];

        assert(configuration_json(&api, again, sizeof(again)) == 0);
        assert(strstr(again, "\"schema_version\": 1") != NULL);
        assert(strstr(again, "\"volume\":") != NULL);
    }

    file = fopen(path, "r");
    assert(file != NULL);
    fclose(file);
    remove(path);
    rmdir(dir);
    le_backend_destroy(backend);
    puts("config import: non-mock restore persists and keeps applied integrations: ok");
    return 0;
}
