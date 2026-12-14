#ifndef LE_BACKEND_INTERNAL_H
#define LE_BACKEND_INTERNAL_H
#include "backend.h"
#ifdef LE_MOCK_TESTING
#include <time.h>
#endif
struct le_backend_ops {
 void (*destroy)(struct le_backend*); int (*status)(struct le_backend*,struct le_system_status*); int (*device)(struct le_backend*,struct le_device_info*);
 int (*audio)(struct le_backend*,struct le_audio_state*); int (*volume)(struct le_backend*,int); int (*gain)(struct le_backend*,int); int (*mute)(struct le_backend*,int); int (*tone)(struct le_backend*); int (*tts_voice)(struct le_backend*,const char*); int (*announce)(struct le_backend*,const char*); int (*stop_speech)(struct le_backend*); int (*noise_start)(struct le_backend*,const char*,int,int); int (*noise_stop)(struct le_backend*); int (*simulate_audio)(struct le_backend*,const char*); int (*radio_play)(struct le_backend*,const char*); int (*radio_stop)(struct le_backend*); int (*radio_playing)(struct le_backend*,struct le_radio_status*);
 int (*led)(struct le_backend*,struct le_led_state*); int (*colour)(struct le_backend*,uint8_t,uint8_t,uint8_t); int (*brightness)(struct le_backend*,int); int (*visualizer_enabled)(struct le_backend*,int); int (*boot_led)(struct le_backend*,const struct le_led_profile*); int (*profile)(struct le_backend*,const char*,const struct le_led_profile*); int (*night)(struct le_backend*,int,int,int); int (*led_test)(struct le_backend*);
 int (*network)(struct le_backend*,struct le_network_state*); int (*scan)(struct le_backend*,struct le_wifi_scan*); int (*connect)(struct le_backend*,const struct le_wifi_credentials*); int (*disconnect)(struct le_backend*); int (*hostname)(struct le_backend*,const char*);
 int (*wake)(struct le_backend*,struct le_wake_word_state*); int (*wake_set)(struct le_backend*,const char*); int (*sensitivity)(struct le_backend*,int); int (*wake_test)(struct le_backend*);
 int (*bluetooth)(struct le_backend*,struct le_bluetooth_state*); int (*bluetooth_set)(struct le_backend*,int); int (*bluetooth_scan)(struct le_backend*,int); int (*bluetooth_pair)(struct le_backend*,const char*,int,int); int (*bluetooth_unpair)(struct le_backend*,const char*,int); int (*bluetooth_disconnect)(struct le_backend*,const char*,int); int (*bluetooth_pairing_response)(struct le_backend*,const char*,int,const char*,unsigned int,const char*); int (*bluetooth_discoverable)(struct le_backend*,int); int (*bluetooth_connectable)(struct le_backend*,int); int (*bluetooth_pairing_mode)(struct le_backend*,int); int (*bluetooth_clock_resync)(struct le_backend*); int (*bluetooth_wall_clock)(struct le_backend*,int);
 int (*airplay)(struct le_backend*,struct le_airplay_state*); int (*airplay_set)(struct le_backend*,int);
 int (*playback)(struct le_backend*,struct le_playback_state*);
 int (*reboot)(struct le_backend*); int (*shutdown)(struct le_backend*); int (*reset)(struct le_backend*); int (*tick)(struct le_backend*); int (*control)(struct le_backend*,const char*,const char*);
 /* Spotify Connect. Appended last: the backends fill this struct
    positionally, so anything inserted above silently shifts every op
    after it. Null here reports the feature unsupported. */
 int (*spotify)(struct le_backend*,struct le_spotify_state*);
 int (*spotify_set)(struct le_backend*,int);
 /* Ambient light detail. Appended after existing operations to preserve positional backends. */
 int (*light)(struct le_backend*,struct le_light_state*);

 /* Play one bundled sound by name, for previewing the action-button
    rotation. Appended last on purpose: the backends initialise this
    struct positionally, so anything added in the middle would silently
    shift every op after it. A backend that leaves it null reports the
    feature unsupported, which is the right answer for the mock. */
 int (*sound_sample)(struct le_backend*,const char*);
 int (*timers)(struct le_backend*,struct le_timer_list*); int (*timer_add)(struct le_backend*,int,const char*,unsigned*); int (*timer_cancel)(struct le_backend*,unsigned); int (*timer_dismiss)(struct le_backend*,int*); int (*timer_add_alarm)(struct le_backend*,long long,const char*,unsigned*);
 /* Extended noise, sleep lighting and recovery. Appended last for the same
    positional-init reason as everything above; a backend that leaves one null
    reports the feature unsupported. */
 int (*noise_start_ex)(struct le_backend*,const struct le_noise_request*);
 int (*led_idle_mode)(struct le_backend*,const char*,int);
 int (*led_sleep)(struct le_backend*,const struct le_led_sleep_request*);
 int (*recovery_configure)(struct le_backend*,int,int,int);
 int (*recovery_prepare)(struct le_backend*,char*,size_t);
 int (*recovery_stop)(struct le_backend*);
 /* Recovery-portal probe with a short, bounded adapter I/O timeout. The
    static-file path asks this on every GET/HEAD, so it must never block the
    single event loop on a stalled networkd. Appended last for the positional
    init reason above; a backend that leaves it null falls back to the normal
    network op. */
 int (*network_portal)(struct le_backend*,struct le_network_state*);
 /* Restart into the bootloader's installer (fastboot). Appended last for the same positional-init reason; null reports unsupported. */
 int (*reboot_bootloader)(struct le_backend*);
 /* Music volume leveling on/off. Appended last for the positional-init reason; null reports unsupported. */
 int (*volume_leveling)(struct le_backend*,int);
 /* Sendspin player. Appended last for the positional-init reason; null reports unsupported. */
 int (*sendspin)(struct le_backend*,struct le_sendspin_state*);
 int (*sendspin_set)(struct le_backend*,int);
 int (*sendspin_pairing_token)(struct le_backend*,char*,size_t);
 int (*sendspin_reset_pairing)(struct le_backend*);
 /* Separate reply volume: (custom, volume); custom 0 follows the master. Appended last for the positional-init reason; null reports unsupported. */
 int (*reply_volume)(struct le_backend*,int,int);
 /* Mic array mixing mode ("beamformer", "average", "single"). Appended last for the positional-init reason; null reports unsupported. */
 int (*microphone_mix)(struct le_backend*,const char*);
 /* Single-mode array lane, -1 for automatic. Appended after microphone_mix; null reports unsupported. */
 int (*microphone_lane)(struct le_backend*,int);
 /* Repeating alarms and snooze. Appended last: the backends initialise this
    struct positionally. A backend that leaves one null reports the feature
    unsupported. */
 int (*timer_add_repeat)(struct le_backend*,int,int,unsigned,const char*,unsigned*);
 int (*timer_snooze)(struct le_backend*,int*);
 /* Spoken reminders. Appended last, like the alarm entries above. */
 int (*timer_add_reminder)(struct le_backend*,int,int,unsigned,const char*,unsigned*);
 /* Sunrise wake light lead time (UI #447). Appended last, see above. */
 int (*timer_sunrise_get)(struct le_backend*,int*);
 int (*timer_sunrise_set)(struct le_backend*,int);
 int (*sendspin_set_unpaired)(struct le_backend*,int);
 /* Do-not-disturb switch. Appended last for the positional-init reason above; null reports unsupported. */
 int (*do_not_disturb)(struct le_backend*,int);
 /* Owner equaliser (canonical preset, four half-dB gains) and speaker boost
    (0/3/6 dB). Appended last for the positional-init reason above; null
    reports unsupported. */
 int (*owner_eq)(struct le_backend*,const char*,const int*);
 int (*speaker_boost)(struct le_backend*,int);
 /* Opt-in directional listening ring (PR #531), held by ledd. Appended last
    for the positional-init reason above; null reports unsupported. */
 int (*led_listening_direction)(struct le_backend*,int);
 /* Residual media level while ducked, percent: (custom, percent); custom 0
    returns to the engine default. Appended last for the positional-init
    reason above; null reports unsupported. */
 int (*duck_percent)(struct le_backend*,int,int);
 int (*wake_engine_set)(struct le_backend*,const char*);
};
struct le_backend { const struct le_backend_ops *ops; void *data; char mode[16]; };
int le_mock_create(struct le_backend*,const char*,const char*,unsigned); int le_linux_create(struct le_backend*,const char*);
#ifdef LE_MOCK_TESTING
void le_mock_test_set_time(time_t); void le_mock_test_use_real_time(void);
#endif
#endif
