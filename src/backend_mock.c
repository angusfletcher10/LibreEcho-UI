#include "backend_internal.h"
#include "adapter/timer_schedule.h"
#include "config_store.h"
#include "json.h"
#include "adapter/wake_health.h"
#include "version.h"
#include "owner_eq.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct mock_state { int integrations_spotify; int sendspin_enabled; int sendspin_unpaired; int sendspin_unpaired_access; char spotify_device_name[64]; struct le_audio_state audio;struct le_led_state led;struct le_network_state net;struct le_wake_word_state wake;struct le_bluetooth_state bluetooth;struct le_airplay_state airplay;struct le_playback_state playback;struct le_wifi_scan scan;char device_name[64],config_path[384],pending_ssid[64],fail_next[32],power[24];unsigned rng;time_t started,connect_at,recover_at,bt_scan_ends;int temp_base,update_progress,wake_available; struct le_timer_entry timers[16];long long timer_due[16];int timer_count;unsigned next_timer_id,timer_missed;};
/* How long a mock Bluetooth discovery runs before the controller reports it
 * finished. Short enough for a browser test, long enough to observe. */
#define MOCK_BT_SCAN_SECONDS 3
#ifdef LE_MOCK_TESTING
static time_t mock_test_now;
static int mock_test_clock_enabled;

void le_mock_test_set_time(time_t now)
{
    mock_test_now = now;
    mock_test_clock_enabled = 1;
}

void le_mock_test_use_real_time(void)
{
    mock_test_clock_enabled = 0;
}
#endif

static long long mock_timer_now_ms(void)
{
    struct timespec ts;

#ifdef LE_MOCK_TESTING
    if (mock_test_clock_enabled)
        return (long long)mock_test_now * 1000LL;
#endif
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}
static struct mock_state*M(struct le_backend*b){return(struct mock_state*)b->data;} static void mock_timers_tick(struct mock_state*); static unsigned rnd(struct mock_state*m){m->rng=m->rng*1103515245u+12345u;return(m->rng>>16)&0x7fff;}
static void mock_sync_led(struct mock_state*m){size_t i;for(i=0;i<LE_LED_PIXELS;i++){m->led.pixels[i].r=(uint8_t)((m->led.current.r*m->led.current.brightness+50)/100);m->led.pixels[i].g=(uint8_t)((m->led.current.g*m->led.current.brightness+50)/100);m->led.pixels[i].b=(uint8_t)((m->led.current.b*m->led.current.brightness+50)/100);}}
/* The API owns the canonical configuration document. Mock controls may update
 * runtime state, but must never replace that document with a partial snapshot. */
static int save(struct mock_state*m){(void)m;return 0;}
static void defaults(struct mock_state*m,unsigned seed){static const char*ssids[]={"LibreNet-5G","LibreNet-IoT","Neighbourhood WiFi","Open Test Network"};static const char*secs[]={"wpa2","wpa2","wpa3","open"};size_t i;memset(m,0,sizeof(*m));m->rng=seed?seed:0x4c454348;m->next_timer_id=1;m->started=time(0);m->temp_base=47;m->wake_available=1;strcpy(m->power,"online");strcpy(m->device_name,"Kitchen LibreEcho");strcpy(m->spotify_device_name,"LibreEcho (mock)");strcpy(m->net.hostname,"libreecho-dev");strcpy(m->net.state,"connected");strcpy(m->net.connectivity,"healthy");strcpy(m->net.recovery_stage,"none");strcpy(m->net.ssid,"LibreNet-5G");strcpy(m->net.ip,"198.51.100.42");strcpy(m->net.gateway,"198.51.100.1");strcpy(m->net.dns,"198.51.100.1");m->net.signal=82;m->net.gateway_reachable=1;m->net.liveness_failures=0;m->net.internet=1;m->net.dhcp=1;m->scan.count=4;for(i=0;i<m->scan.count;i++){strcpy(m->scan.networks[i].ssid,ssids[i]);strcpy(m->scan.networks[i].security,secs[i]);m->scan.networks[i].signal=88-(int)i*17;}m->audio.volume=64;m->audio.microphone_gain=70;m->audio.notification_volume=55;m->audio.startup_sound=1;m->audio.amplifier_on=1;m->audio.output_available=1;m->audio.noise_remaining_seconds=-1;strcpy(m->audio.noise_colour,"white");strcpy(m->audio.tts_voice,"southern-female");m->audio.volume_leveling=0;m->led.current=(struct le_led_profile){72,216,118,72,50};m->led.boot=m->led.current;m->led.listening=(struct le_led_profile){72,185,255,80,50};m->led.thinking=(struct le_led_profile){168,115,239,80,70};m->led.error=(struct le_led_profile){239,80,80,90,40};m->led.dnd=(struct le_led_profile){190,35,35,45,20};m->led.night=(struct le_led_profile){255,40,0,12,50};m->led.night_enabled=0;m->led.night_start_minute=22*60;m->led.night_end_minute=7*60;m->led.visualizer_enabled=1;strcpy(m->wake.wake_word,"LibreEcho");strcpy(m->wake.model_status,"ready");m->wake.enabled=1;m->wake.health_available=1;m->wake.model_loaded=1;m->wake.capture_active=1;m->wake.inference_active=1;m->wake.processed_frames=1;m->wake.sensitivity=68;m->wake.cooldown_ms=1500;m->wake.cpu_cost=8;m->wake.memory_cost_mb=34;m->bluetooth.available=1;m->bluetooth.classic=1;m->bluetooth.le=1;m->bluetooth.ssp=1;m->bluetooth.secure_connection=1;m->bluetooth.connectable=1;m->bluetooth.bondable=1;strcpy(m->bluetooth.state,"off");strcpy(m->bluetooth.transport,"mock");strcpy(m->bluetooth.hci,"none");strcpy(m->bluetooth.local_name,"Kitchen LibreEcho");strcpy(m->bluetooth.profile_state,"pairing-only");strcpy(m->bluetooth.profile_error,"No userspace Bluetooth profile service is registered");strcpy(m->playback.state,"playing");strcpy(m->playback.source,"airplay2");m->playback.media_active=1;m->playback.metadata_available=1;strcpy(m->playback.title,"Open Source Radio");strcpy(m->playback.artist,"LibreEcho");strcpy(m->playback.album,"Development Sessions");
/* Portable idle/sleep lighting, the output stage and recovery status. The mock
   tracks fields and the sleep timer deterministically; it never claims a live
   hardware capability, so output.frame_load is a fixed model value and the
   recovery PSK is a clearly synthetic mock string. */
strcpy(m->net.mode,"client");
m->audio.microphone_lane=-1;
strcpy(m->net.recovery.mode,"off");
strcpy(m->net.recovery.trigger,"none");
strcpy(m->net.recovery.ssid,"LibreEcho-Setup-MOCK");
strcpy(m->net.recovery.ap_address,"192.168.4.1");
m->net.recovery.available=1;m->net.recovery.enabled=1;m->net.recovery.net_configured=1;
m->net.recovery.auto_timeout_ms=120000;
m->led.idle_mode=1;
strcpy(m->led.sleep_light.mode,"off");
m->led.sleep_light.period_ms=6000;
m->led.output.effective_brightness=m->led.current.brightness;
m->led.output.frame_load=200;m->led.output.max_load=1000;
strcpy(m->led.music.grammar,"none");strcpy(m->led.music.effect,"none");
strcpy(m->audio.noise_source,"white");strcpy(m->audio.noise_bed,"none");
m->audio.noise_tempo=60;m->audio.noise_fade_seconds=30;}
static void load_profile(struct mock_state*m,const char*p,unsigned cli_seed){char j[16384],*at;int v;size_t count=0;if(!p||config_read(p,j,sizeof(j))<0||!json_valid_object(j,strlen(j)))return;if(json_get_int(j,"temperature_c",&v)>0&&v>=0&&v<=120)m->temp_base=v;if(!cli_seed&&json_get_int(j,"seed",&v)>0)m->rng=(unsigned)v;at=j;while(count<LE_MAX_WIFI&&(at=strstr(at,"\"ssid\""))){char object[512],*end=strchr(at,'}');size_t n;if(!end)break;n=(size_t)(end-at+1);if(n>=sizeof(object)){at=end+1;continue;}memcpy(object,at,n);object[n]=0;if(json_get_string(object,"ssid",m->scan.networks[count].ssid,sizeof(m->scan.networks[count].ssid))>0){if(json_get_string(object,"security",m->scan.networks[count].security,sizeof(m->scan.networks[count].security))<1)strcpy(m->scan.networks[count].security,"wpa2");if(json_get_int(object,"signal",&v)<1)v=60;m->scan.networks[count].signal=v<0?0:v>100?100:v;count++;}at=end+1;}if(count)m->scan.count=count;}
/* The owner equaliser and boost as saved in the web configuration (the
   export keys eq_preset, eq_bass..eq_treble and boost_db); anything that
   does not parse exactly keeps the stock flat / 0 dB. */
static void mock_load_owner_eq(struct mock_state*m,const char*j){static const char*keys[LE_EQ_BANDS]={"eq_bass","eq_low_mid","eq_high_mid","eq_treble"};int h[LE_EQ_BANDS],i,v;char preset[LE_EQ_PRESET_MAX];const char*canonical;size_t n=strlen(j);if(json_get_int(j,"boost_db",&v)>0&&le_boost_valid(v))m->audio.boost_db=v;for(i=0;i<LE_EQ_BANDS;i++)if(le_eq_find_number(j,n,keys[i],&h[i])!=1)return;if(json_get_string(j,"eq_preset",preset,sizeof(preset))<1||!(canonical=le_eq_canonical_preset(preset,h)))return;memcpy(m->audio.eq_halves,h,sizeof(h));snprintf(m->audio.eq_preset,sizeof(m->audio.eq_preset),"%s",canonical);}
static void load(struct mock_state*m,const char*p){char j[16384],s[128];int v;if(!p||config_read(p,j,sizeof(j))<0||!json_valid_object(j,strlen(j)))return;/* Wake engine mirrors the daemon's boot-time persisted selection. */{struct le_wake_config wake_config;config_wake_defaults(&wake_config);if(!config_wake_parse(j,"wake_sensitivity",&wake_config))snprintf(m->wake.wake_engine,sizeof(m->wake.wake_engine),"%s",wake_config.wake_engine);}/* Like airplayd at boot, the player follows the saved Sendspin bit. */if(json_get_int(j,"integrations",&v)>0)m->sendspin_enabled=(v&64)!=0;if(json_get_string(j,"device_name",s,sizeof(s))>0)strcpy(m->device_name,s);if(json_get_string(j,"hostname",s,sizeof(s))>0)strcpy(m->net.hostname,s);if(json_get_int(j,"volume",&v)>0&&v>=0&&v<=100)m->audio.volume=v;if(json_get_int(j,"microphone_gain",&v)>0&&v>=0&&v<=100)m->audio.microphone_gain=v;if(json_get_bool(j,"microphone_muted",&v)>0)m->audio.muted=v;if(json_get_int(j,"led_r",&v)>0&&v>=0&&v<=255)m->led.current.r=(uint8_t)v;if(json_get_int(j,"led_g",&v)>0&&v>=0&&v<=255)m->led.current.g=(uint8_t)v;if(json_get_int(j,"led_b",&v)>0&&v>=0&&v<=255)m->led.current.b=(uint8_t)v;if(json_get_int(j,"led_brightness",&v)>0&&v>=0&&v<=100)m->led.current.brightness=v;if(json_get_bool(j,"led_visualizer_enabled",&v)>0)m->led.visualizer_enabled=v;if(json_get_string(j,"wake_word",s,sizeof(s))>0)strcpy(m->wake.wake_word,s);if(json_get_bool(j,"wake_enabled",&v)>0)m->wake.enabled=v;if(json_get_bool(j,"wake_model_loaded",&v)>0)m->wake.model_loaded=v;if(json_get_int(j,"wake_capture_age_ms",&v)>0&&v>=-1)m->wake.capture_age_ms=v;if(json_get_int(j,"wake_inference_age_ms",&v)>0&&v>=-1)m->wake.inference_age_ms=v;if(json_get_int(j,"wake_sensitivity",&v)>0&&v>=0&&v<=100)m->wake.sensitivity=v;if(json_get_int(j,"integrations",&v)>0&&v>=0)m->integrations_spotify=(v&32)!=0;mock_load_owner_eq(m,j);}
static int fail(struct mock_state*m,const char*op){if(!strcmp(m->fail_next,op)){m->fail_next[0]=0;return 1;}return 0;}
static void mock_cpu_status(struct mock_state*m,struct le_system_status*o){size_t i;o->cpu_count=4;for(i=0;i<o->cpu_count;i++){o->cpus[i].online=1;o->cpus[i].utilization=12+(int)(rnd(m)%36);o->cpus[i].frequency_khz=1200000+(int)(rnd(m)%4)*100000;}}
static void destroy(struct le_backend*b){save(M(b));free(b->data);}static int status(struct le_backend*b,struct le_system_status*o){struct mock_state*m=M(b);int drift=(int)(rnd(m)%7)-3;memset(o,0,sizeof(*o));o->uptime=difftime(time(0),m->started);o->cpu=14+(int)(rnd(m)%18);o->memory=44+(int)(rnd(m)%5);o->storage=19;o->light_lux=30+(int)(rnd(m)%120);o->storage_available=1;o->temperature=m->temp_base+drift;o->memory_total_mb=512;o->memory_used_mb=o->memory_total_mb*o->memory/100;o->storage_total_mb=4096;o->storage_used_mb=o->storage_total_mb*o->storage/100;strcpy(o->storage_state,"filesystem");strcpy(o->device_state,m->power);mock_cpu_status(m,o);return LE_OK;}
static int device(struct le_backend*b,struct le_device_info*o){struct mock_state*m=M(b);memset(o,0,sizeof(*o));strcpy(o->name,m->device_name);strcpy(o->hostname,m->net.hostname);strcpy(o->model,"Amazon Echo (2nd generation)");strcpy(o->serial,"DEV-MOCK-4C454348");snprintf(o->os_version,sizeof(o->os_version),"%s",LE_OS_VERSION_STRING);strcpy(o->kernel,"3.18-compatible mock");strcpy(o->hardware_revision,"MT8163 development profile");strcpy(o->backend,"mock");return LE_OK;}
static int audio(struct le_backend*b,struct le_audio_state*o){*o=M(b)->audio;if(!o->eq_preset[0])strcpy(o->eq_preset,"flat");if(!o->reply_volume_custom)o->reply_volume=o->volume;if(!o->duck_percent_custom)o->duck_percent=25;if(!o->microphone_mix[0])strcpy(o->microphone_mix,"beamformer");return LE_OK;}static int duck_percent_mock(struct le_backend*b,int custom,int v){if(custom&&(v<0||v>100))return LE_INVALID;if(fail(M(b),"duck-percent"))return LE_IO;M(b)->audio.duck_percent_custom=!!custom;if(custom)M(b)->audio.duck_percent=v;return save(M(b));}static int microphone_lane_mock(struct le_backend*b,int l){if(l<-1||l>6)return LE_INVALID;if(fail(M(b),"audio"))return LE_IO;M(b)->audio.microphone_lane=l;return save(M(b));}static int microphone_mix_mock(struct le_backend*b,const char*m){if(!m||(strcmp(m,"beamformer")&&strcmp(m,"average")&&strcmp(m,"single")))return LE_INVALID;if(fail(M(b),"audio"))return LE_IO;strcpy(M(b)->audio.microphone_mix,m);return save(M(b));}static int volume(struct le_backend*b,int v){if(v<0||v>100)return LE_INVALID;if(fail(M(b),"audio"))return LE_IO;M(b)->audio.volume=v;return save(M(b));}static int gain(struct le_backend*b,int v){if(v<0||v>100)return LE_INVALID;M(b)->audio.microphone_gain=v;return save(M(b));}static int mute(struct le_backend*b,int v){M(b)->audio.muted=!!v;return save(M(b));}static int tone(struct le_backend*b){return fail(M(b),"audio-test")?LE_IO:LE_OK;}static int reply_volume_mock(struct le_backend*b,int custom,int v){if(custom&&(v<0||v>100))return LE_INVALID;if(fail(M(b),"reply-volume"))return LE_IO;M(b)->audio.reply_volume_custom=!!custom;if(custom)M(b)->audio.reply_volume=v;return save(M(b));}static int volume_leveling_mock(struct le_backend*b,int v){if(fail(M(b),"volume-leveling"))return LE_IO;M(b)->audio.volume_leveling=!!v;return save(M(b));}static int tts_voice(struct le_backend*b,const char*v){if(strcmp(v,"northern-male")&&strcmp(v,"southern-female"))return LE_INVALID;strcpy(M(b)->audio.tts_voice,v);return save(M(b));}
static int led(struct le_backend*b,struct le_led_state*o){mock_sync_led(M(b));*o=M(b)->led;if(!o->visualizer_mood[0])strcpy(o->visualizer_mood,o->visualizer_active?"balanced":"idle");return LE_OK;}static int colour(struct le_backend*b,uint8_t r,uint8_t g,uint8_t bl){if(fail(M(b),"led"))return LE_IO;M(b)->led.current.r=r;M(b)->led.current.g=g;M(b)->led.current.b=bl;return save(M(b));}static int brightness(struct le_backend*b,int v){if(v<0||v>100)return LE_INVALID;M(b)->led.current.brightness=v;return save(M(b));}static int visualizer_enabled(struct le_backend*b,int v){if(v!=0&&v!=1)return LE_INVALID;M(b)->led.visualizer_enabled=v;if(!v){M(b)->led.visualizer_active=0;M(b)->led.visualizer_owner[0]=0;strcpy(M(b)->led.visualizer_mood,"idle");memset(M(b)->led.visualizer_levels,0,sizeof(M(b)->led.visualizer_levels));}return save(M(b));}static int boot_led(struct le_backend*b,const struct le_led_profile*p){M(b)->led.boot=*p;return save(M(b));}static int led_profile(struct le_backend*b,const char*n,const struct le_led_profile*p){if(!n||!p||p->brightness<0||p->brightness>100)return LE_INVALID;if(!strcmp(n,"listening"))M(b)->led.listening=*p;else if(!strcmp(n,"thinking"))M(b)->led.thinking=*p;else if(!strcmp(n,"error"))M(b)->led.error=*p;else if(!strcmp(n,"dnd"))M(b)->led.dnd=*p;else if(!strcmp(n,"night"))M(b)->led.night=*p;else return LE_INVALID;return save(M(b));}static int led_test(struct le_backend*b){return fail(M(b),"led-test")?LE_IO:LE_OK;}
static int network(struct le_backend*b,struct le_network_state*o){*o=M(b)->net;return LE_OK;}static void mock_wifi_details(struct le_wifi_network *network, size_t index)
{
    static const int frequencies[] = {5180, 2412, 2462, 2437};
    if (!network)
        return;
    network->frequency_mhz = frequencies[index % 4];
    network->channel = network->frequency_mhz >= 5000 ?
                       (network->frequency_mhz - 5000) / 5 :
                       (network->frequency_mhz - 2407) / 5;
    snprintf(network->band, sizeof(network->band), "%s",
             network->frequency_mhz >= 5000 ? "5 GHz" : "2.4 GHz");
    network->rssi_dbm = -35 - (int)index * 12;
    if (!strcmp(network->security, "wpa3-transition")) {
        snprintf(network->capabilities, sizeof(network->capabilities),
                 "WPA2-PSK, WPA3-SAE");
        network->wpa2_attempt = 1;
    } else if (!strcmp(network->security, "wpa3-only")) {
        snprintf(network->capabilities, sizeof(network->capabilities),
                 "WPA3-SAE");
        network->wpa2_attempt = 0;
    } else if (!strcmp(network->security, "wpa2")) {
        snprintf(network->capabilities, sizeof(network->capabilities),
                 "WPA2-PSK");
        network->wpa2_attempt = 1;
    } else {
        snprintf(network->capabilities, sizeof(network->capabilities), "open");
        network->wpa2_attempt = 0;
    }
}
static int scan(struct le_backend*b,struct le_wifi_scan*o){size_t i;if(fail(M(b),"wifi-scan"))return LE_IO;*o=M(b)->scan;for(i=0;i<o->count;i++){mock_wifi_details(&o->networks[i],i);o->networks[i].signal+=(int)(rnd(M(b))%7)-3;if(o->networks[i].signal<0)o->networks[i].signal=0;if(o->networks[i].signal>100)o->networks[i].signal=100;}return LE_OK;}
static int connect_wifi(struct le_backend*b,const struct le_wifi_credentials*c){struct mock_state*m=M(b);if(!c->ssid[0])return LE_INVALID;if(fail(m,"wifi-connect")||!strcmp(c->ssid,"FailNet")){strcpy(m->net.state,"failed");strcpy(m->net.connectivity,"disconnected");m->net.gateway_reachable=-1;m->recover_at=time(0)+4;return LE_IO;}strcpy(m->net.state,"connecting");strcpy(m->net.connectivity,"unknown");m->net.gateway_reachable=-1;memcpy(m->pending_ssid,c->ssid,sizeof(m->pending_ssid));m->pending_ssid[sizeof(m->pending_ssid)-1]=0;m->connect_at=time(0)+2;m->net.internet=0;return LE_OK;}static int disconnect_wifi(struct le_backend*b){struct mock_state*m=M(b);strcpy(m->net.state,"disconnected");strcpy(m->net.connectivity,"disconnected");m->net.gateway_reachable=-1;m->net.ssid[0]=m->net.ip[0]=0;m->net.signal=m->net.internet=0;return save(m);}static int hostname(struct le_backend*b,const char*s){size_t i,n=strlen(s);if(n<1||n>63)return LE_INVALID;for(i=0;i<n;i++)if(!((s[i]>='a'&&s[i]<='z')||(s[i]>='0'&&s[i]<='9')||s[i]=='-'))return LE_INVALID;strcpy(M(b)->net.hostname,s);return save(M(b));}
static int wake(struct le_backend*b,struct le_wake_word_state*o){if(!M(b)->wake_available)return LE_NOT_SUPPORTED;*o=M(b)->wake;if(!o->wake_engine[0])snprintf(o->wake_engine,sizeof(o->wake_engine),"executorch");o->capture_active=o->processed_frames&&le_wake_recent(o->capture_age_ms,LE_WAKE_CAPTURE_STALE_MS);o->inference_active=o->model_loaded&&le_wake_recent(o->inference_age_ms,LE_WAKE_INFERENCE_STALE_MS);return LE_OK;}static int wake_set(struct le_backend*b,const char*s){if(!M(b)->wake_available)return LE_NOT_SUPPORTED;if(!s[0]||strlen(s)>=LE_TEXT)return LE_INVALID;strcpy(M(b)->wake.wake_word,s);return save(M(b));}static int sensitivity(struct le_backend*b,int v){if(!M(b)->wake_available)return LE_NOT_SUPPORTED;if(v<0||v>100)return LE_INVALID;M(b)->wake.sensitivity=v;return save(M(b));}static int wake_test(struct le_backend*b){if(!M(b)->wake_available)return LE_NOT_SUPPORTED;if(!M(b)->wake.enabled)return LE_BUSY;M(b)->wake.detected_count++;return LE_OK;}
static int bluetooth(struct le_backend*b,struct le_bluetooth_state*o){*o=M(b)->bluetooth;return LE_OK;}static int bluetooth_set(struct le_backend*b,int enabled){if(enabled!=0&&enabled!=1)return LE_INVALID;M(b)->bluetooth.activation_attempted=1;M(b)->bluetooth.enabled=enabled;strcpy(M(b)->bluetooth.state,enabled?"up":"off");strcpy(M(b)->bluetooth.hci,enabled?"hci0":"none");if(!enabled){M(b)->bluetooth.scanning=0;M(b)->bt_scan_ends=0;M(b)->bluetooth.discovered_count=0;}return LE_OK;}
static struct le_bluetooth_device*mock_bt_find(struct mock_state*m,const char*a,int type){size_t i;for(i=0;i<m->bluetooth.discovered_count;i++)if(!strcmp(m->bluetooth.discovered[i].address,a)&&m->bluetooth.discovered[i].type==type)return&m->bluetooth.discovered[i];for(i=0;i<m->bluetooth.known_count;i++)if(!strcmp(m->bluetooth.known[i].address,a)&&m->bluetooth.known[i].type==type)return&m->bluetooth.known[i];return NULL;}
/* Discovery is modelled the way the controller behaves: starting a scan clears
 * the nearby list, the scan runs for a while, and the results appear when it
 * ends. A mock that lists devices before any scan cannot show whether the UI
 * refreshes itself once a scan finishes. */
static void mock_bt_discovered(struct mock_state*m){m->bluetooth.discovered_count=2;strcpy(m->bluetooth.discovered[0].address,"10:20:30:40:50:60");strcpy(m->bluetooth.discovered[0].name,"Mock Speaker");m->bluetooth.discovered[0].type=0;m->bluetooth.discovered[0].rssi=-42;m->bluetooth.discovered[0].rssi_valid=1;strcpy(m->bluetooth.discovered[1].address,"20:30:40:50:60:70");strcpy(m->bluetooth.discovered[1].name,"Mock Headphones");m->bluetooth.discovered[1].type=0;m->bluetooth.discovered[1].rssi=-58;m->bluetooth.discovered[1].rssi_valid=1;}
static int bluetooth_scan_mock(struct le_backend*b,int start){struct mock_state*m=M(b);if(!m->bluetooth.enabled)return LE_BUSY;m->bluetooth.scanning=!!start;if(start){m->bluetooth.discovered_count=0;m->bt_scan_ends=time(0)+MOCK_BT_SCAN_SECONDS;}else m->bt_scan_ends=0;return LE_OK;}
static int bluetooth_pair_mock(struct le_backend*b,const char*a,int type,int io){struct mock_state*m=M(b);struct le_bluetooth_device*d;size_t i;if(io<0||io>4)return LE_INVALID;d=mock_bt_find(m,a,type);if(!d)return LE_INVALID;for(i=0;i<m->bluetooth.known_count;i++)if(!strcmp(m->bluetooth.known[i].address,a)&&m->bluetooth.known[i].type==type)break;if(i<m->bluetooth.known_count){m->bluetooth.known[i].paired=1;m->bluetooth.known[i].connected=1;}else if(m->bluetooth.known_count<LE_MAX_BLUETOOTH_DEVICES){m->bluetooth.known[m->bluetooth.known_count]=*d;m->bluetooth.known[m->bluetooth.known_count].paired=1;m->bluetooth.known[m->bluetooth.known_count].connected=1;m->bluetooth.known_count++;}m->bluetooth.pairing=0;return LE_OK;}
static int bluetooth_unpair_mock(struct le_backend*b,const char*a,int type){struct mock_state*m=M(b);size_t i;for(i=0;i<m->bluetooth.known_count;i++)if(!strcmp(m->bluetooth.known[i].address,a)&&m->bluetooth.known[i].type==type){memmove(&m->bluetooth.known[i],&m->bluetooth.known[i+1],(m->bluetooth.known_count-i-1)*sizeof(m->bluetooth.known[0]));m->bluetooth.known_count--;return LE_OK;}return LE_INVALID;}
static int bluetooth_disconnect_mock(struct le_backend*b,const char*a,int type){struct le_bluetooth_device*d=mock_bt_find(M(b),a,type);if(!d)return LE_INVALID;d->connected=0;return LE_OK;}
static int bluetooth_pairing_response_mock(struct le_backend*b,const char*a,int type,const char*m,unsigned int v,const char*p){(void)a;(void)type;(void)m;(void)v;(void)p;M(b)->bluetooth.pairing=0;return LE_OK;}
static int bluetooth_discoverable_mock(struct le_backend*b,int enabled){if(enabled!=0&&enabled!=1)return LE_INVALID;M(b)->bluetooth.discoverable=enabled;return LE_OK;}
static int bluetooth_connectable_mock(struct le_backend*b,int enabled){if(enabled!=0&&enabled!=1)return LE_INVALID;M(b)->bluetooth.connectable=enabled;return LE_OK;}
static int bluetooth_clock_resync_mock(struct le_backend*b){return M(b)->bluetooth.wall_clock_enabled?LE_OK:LE_IO;}
static int bluetooth_wall_clock_mock(struct le_backend*b,int enabled){if(enabled!=0&&enabled!=1)return LE_INVALID;M(b)->bluetooth.wall_clock_enabled=enabled;M(b)->bluetooth.profile_rfcomm=enabled&&M(b)->bluetooth.enabled;if(!enabled)M(b)->bluetooth.wall_clock_connected=0;return LE_OK;}
static int bluetooth_pairing_mode_mock(struct le_backend*b,int enabled){if(enabled!=0&&enabled!=1)return LE_INVALID;M(b)->bluetooth.pairing_mode=enabled;M(b)->bluetooth.connectable=enabled;M(b)->bluetooth.discoverable=enabled;M(b)->bluetooth.bondable=enabled;return LE_OK;}
/* Sendspin: installed, follows its own toggle, and reports a connected,
   synchronized player while enabled. The token is a fixed fake. */
static int sendspin_mock(struct le_backend*b,struct le_sendspin_state*o){memset(o,0,sizeof(*o));o->installed=1;o->enabled=M(b)->sendspin_enabled;o->unpaired_access=M(b)->sendspin_unpaired_access;o->running=o->enabled;if(o->running){o->listening=o->discoverable=1;o->volume=M(b)->audio.volume;if(!M(b)->sendspin_unpaired){o->connected=o->paired=o->time_synced=1;strcpy(o->server,"Music Assistant (mock)");}}return LE_OK;}
static int sendspin_set_mock(struct le_backend*b,int enabled){if(enabled!=0&&enabled!=1)return LE_INVALID;if(fail(M(b),"sendspin"))return LE_IO;M(b)->sendspin_enabled=enabled;return LE_OK;}
static int sendspin_reset_pairing_mock(struct le_backend*b){if(fail(M(b),"sendspin"))return LE_IO;M(b)->sendspin_unpaired=1;return LE_OK;}
static int sendspin_set_unpaired_mock(struct le_backend*b,int enabled){if(enabled!=0&&enabled!=1)return LE_INVALID;if(fail(M(b),"sendspin"))return LE_IO;M(b)->sendspin_unpaired_access=enabled;return LE_OK;}
static int sendspin_pairing_token_mock(struct le_backend*b,char*out,size_t size){if(!M(b)->sendspin_enabled)return LE_IO;snprintf(out,size,"%s","SP:MOCKPAIRINGTOKEN0000000000000000");return LE_OK;}
static int airplay(struct le_backend*b,struct le_airplay_state*o){*o=M(b)->airplay;o->available=1;return LE_OK;}static int airplay_set(struct le_backend*b,int enabled){if(enabled!=0&&enabled!=1)return LE_INVALID;if(fail(M(b),"airplay"))return LE_IO;M(b)->airplay.enabled=enabled;M(b)->airplay.nqptp_running=enabled;M(b)->airplay.shairport_running=enabled;return LE_OK;}
static int playback(struct le_backend*b,struct le_playback_state*o){*o=M(b)->playback;return LE_OK;}
static int reboot(struct le_backend*b){struct mock_state*m=M(b);strcpy(m->power,"rebooting");m->recover_at=time(0)+3;return LE_OK;}static int reboot_bootloader(struct le_backend*b){struct mock_state*m=M(b);strcpy(m->power,"rebooting_bootloader");m->recover_at=time(0)+3;return LE_OK;}static int shutdown(struct le_backend*b){strcpy(M(b)->power,"shutting_down");return LE_OK;}static int reset(struct le_backend*b){char p[384];unsigned seed=M(b)->rng;if(fail(M(b),"factory-reset"))return LE_IO;strcpy(p,M(b)->config_path);defaults(M(b),seed);strcpy(M(b)->config_path,p);return save(M(b));}
static int tick(struct le_backend*b){struct mock_state*m=M(b);time_t now=time(0);mock_timers_tick(m);if(m->bt_scan_ends&&now>=m->bt_scan_ends){m->bt_scan_ends=0;m->bluetooth.scanning=0;mock_bt_discovered(m);}if(m->connect_at&&now>=m->connect_at){m->connect_at=0;strcpy(m->net.state,"connected");strcpy(m->net.connectivity,"healthy");m->net.gateway_reachable=1;strcpy(m->net.ssid,m->pending_ssid);strcpy(m->net.ip,"198.51.100.42");m->net.signal=76;m->net.internet=1;save(m);}if(m->recover_at&&now>=m->recover_at){m->recover_at=0;if(!strcmp(m->power,"rebooting")||!strcmp(m->power,"rebooting_bootloader")){strcpy(m->power,"online");m->started=now;}if(!strcmp(m->net.state,"failed")){strcpy(m->net.state,"disconnected");strcpy(m->net.connectivity,"disconnected");m->net.gateway_reachable=-1;}}return LE_OK;}
/* Dev-controlled capability flag: the shipped mock has no Opus decoder, so it
   defaults to false; tests that exercise the Opus gate turn it on explicitly. */
static int mock_radio_opus_flag;
static int control(struct le_backend*b,const char*a,const char*v){struct mock_state*m=M(b);if(!strcmp(a,"set-temperature")){int n=atoi(v);if(n<0||n>120)return LE_INVALID;m->temp_base=n;}else if(!strcmp(a,"set-wifi")){if(strcmp(v,"connected")&&strcmp(v,"disconnected")&&strcmp(v,"failed"))return LE_INVALID;strcpy(m->net.state,v);strcpy(m->net.connectivity,!strcmp(v,"connected")?"healthy":"disconnected");m->net.gateway_reachable=!strcmp(v,"connected")?1:-1;m->net.internet=!strcmp(v,"connected");}else if(!strcmp(a,"set-wake-available")){if(strcmp(v,"true")&&strcmp(v,"false"))return LE_INVALID;m->wake_available=!strcmp(v,"true");}else if(!strcmp(a,"set-opus")){if(strcmp(v,"true")&&strcmp(v,"false"))return LE_INVALID;mock_radio_opus_flag=!strcmp(v,"true");}else if(!strcmp(a,"fail-next")){if(strlen(v)>=sizeof(m->fail_next))return LE_INVALID;strcpy(m->fail_next,v);}else if(!strcmp(a,"set-spotify-device-name")){if(!v||!v[0]||strlen(v)>=sizeof(m->spotify_device_name))return LE_INVALID;strcpy(m->spotify_device_name,v);}else if(!strcmp(a,"trigger")&&!strcmp(v,"wake-word")){m->wake.detected_count++;}else if(!strcmp(a,"set-update-progress")){int n=atoi(v);if(n<0||n>100)return LE_INVALID;m->update_progress=n;}else if(!strcmp(a,"reset"))return reset(b);else return LE_INVALID;return save(m);}
static int night_mock(struct le_backend *b, int enabled, int start, int end)
{
    struct mock_state *m = b->data;

    if (start < 0 || start > 1439 || end < 0 || end > 1439)
        return LE_INVALID;
    m->led.night_enabled = enabled ? 1 : 0;
    m->led.night_start_minute = start;
    m->led.night_end_minute = end;
    return LE_OK;
}

static int noise_start_mock(struct le_backend*b,const char*colour,int level,int minutes){
 if(!colour||(strcmp(colour,"white")&&strcmp(colour,"pink")&&strcmp(colour,"brown")))return LE_INVALID;
 if(level<1||level>100||minutes<0||minutes>600)return LE_INVALID;
 M(b)->audio.noise_active=1;M(b)->audio.noise_level=level;
 strcpy(M(b)->audio.noise_colour,colour);
 M(b)->audio.noise_remaining_seconds=minutes?(long)minutes*60:-1;
 return LE_OK;}
static int noise_stop_mock(struct le_backend*b){
 M(b)->audio.noise_active=0;M(b)->audio.noise_level=0;
 M(b)->audio.noise_remaining_seconds=-1;strcpy(M(b)->audio.noise_colour,"white");
 return LE_OK;}
static int simulate_audio_mock(struct le_backend*b,const char*text){
 (void)b; if(!text||!text[0])return LE_INVALID; return LE_OK;}
static char mock_radio_url[512]; static int mock_radio_playing_flag;
/* The simulated stream reports ICY fields because a real one does; a station
   that sends nothing is simulated by the empty strings this leaves behind
   when the mock stream is stopped. */
static int radio_play_mock(struct le_backend*b,const char*url){
 if(!url||!url[0])return LE_INVALID;
 snprintf(mock_radio_url,sizeof(mock_radio_url),"%s",url);mock_radio_playing_flag=1;
 strcpy(M(b)->playback.state,"playing");strcpy(M(b)->playback.source,"radio");
 M(b)->playback.media_active=1;M(b)->playback.metadata_available=1;
 strcpy(M(b)->playback.title,"Simulated Artist - Simulated Track");
 M(b)->playback.artist[0]='\0';M(b)->playback.album[0]='\0';
 return LE_OK;}
static int radio_stop_mock(struct le_backend*b){
 mock_radio_playing_flag=0;mock_radio_url[0]='\0';
 strcpy(M(b)->playback.state,"idle");M(b)->playback.source[0]='\0';
 M(b)->playback.media_active=0;M(b)->playback.metadata_available=0;
 M(b)->playback.title[0]='\0';M(b)->playback.artist[0]='\0';M(b)->playback.album[0]='\0';
 return LE_OK;}
static int radio_playing_mock(struct le_backend*b,struct le_radio_status*o){(void)b;
 o->playing=mock_radio_playing_flag;snprintf(o->url,sizeof(o->url),"%s",mock_radio_url);
 if(mock_radio_playing_flag){snprintf(o->title,sizeof(o->title),"Simulated Artist - Simulated Track");
  snprintf(o->station,sizeof(o->station),"Simulated ICY station name");}
 /* Capability is a dev-controlled flag: the shipped mock advertises no Opus
    decoder, so a missing capability must read as false. */
 o->opus=mock_radio_opus_flag;
 return LE_OK;}
static int noise_start_ex_mock(struct le_backend*b,const struct le_noise_request*r){
 struct mock_state*m=M(b);
 if(!r)return LE_INVALID;
 if(r->source[0]&&strcmp(r->source,"white")&&strcmp(r->source,"pink")&&
    strcmp(r->source,"brown")&&strcmp(r->source,"heartbeat"))return LE_INVALID;
 if(r->bed[0]&&strcmp(r->bed,"none")&&strcmp(r->bed,"pink")&&
    strcmp(r->bed,"brown"))return LE_INVALID;
 if(r->level>=0&&(r->level<1||r->level>100))return LE_INVALID;
 if(r->minutes>600)return LE_INVALID;
 if(r->tempo>=0&&(r->tempo<40||r->tempo>100))return LE_INVALID;
 if(r->fade_seconds>600)return LE_INVALID;
 if(r->source[0])strcpy(m->audio.noise_source,r->source);
 if(r->bed[0])strcpy(m->audio.noise_bed,r->bed);
 if(r->tempo>=0)m->audio.noise_tempo=r->tempo;
 if(r->fade_seconds>=0)m->audio.noise_fade_seconds=r->fade_seconds;
 if(r->level>=0)m->audio.noise_level=r->level;
 m->audio.noise_active=1;
 /* noise_colour is only the legacy white/pink/brown alias; the additive
    generator selection is carried by noise_source. A source such as
    "heartbeat" is ten bytes and cannot be copied into the eight-byte alias
    (that overflowed it and aborted the daemon), so map it onto the colour it
    has always reported as: pink/brown keep their own alias, everything else
    reads as white. The literals are copied, never the source, so the alias
    can never be overrun. */
 if(!strcmp(m->audio.noise_source,"pink"))strcpy(m->audio.noise_colour,"pink");
 else if(!strcmp(m->audio.noise_source,"brown"))strcpy(m->audio.noise_colour,"brown");
 else strcpy(m->audio.noise_colour,"white");
 if(r->minutes>=0)
  m->audio.noise_remaining_seconds=r->minutes?(long)r->minutes*60:-1;
 return LE_OK;}
static int led_idle_mode_mock(struct le_backend*b,const char*mode,int auto_off){
 struct mock_state*m=M(b);
 if(!mode||(strcmp(mode,"off")&&strcmp(mode,"indicator")&&strcmp(mode,"always")&&strcmp(mode,"aurora")))
  return LE_INVALID;
 if(auto_off!=-1&&auto_off!=0&&auto_off!=5&&auto_off!=10&&auto_off!=30&&auto_off!=60)
  return LE_INVALID;
 m->led.idle_mode=!strcmp(mode,"indicator")?1:!strcmp(mode,"always")?2:!strcmp(mode,"aurora")?3:0;
 if(auto_off>=0)m->led.idle_auto_off_minutes=auto_off;
 return LE_OK;}
static int led_sleep_mock(struct le_backend*b,const struct le_led_sleep_request*r){
 struct mock_state*m=M(b);
 if(!r||!r->mode[0])return LE_INVALID;
 if(strcmp(r->mode,"off")&&strcmp(r->mode,"solid")&&strcmp(r->mode,"pulse"))
  return LE_INVALID;
 if(r->brightness>=0&&r->brightness>20)return LE_INVALID;
 if(r->period_ms>=0&&(r->period_ms<3000||r->period_ms>15000))return LE_INVALID;
 if(r->timer_minutes>=0&&r->timer_minutes>720)return LE_INVALID;
 strcpy(m->led.sleep_light.mode,r->mode);
 m->led.sleep_light.active=strcmp(r->mode,"off")!=0;
 if(r->brightness>=0)m->led.sleep_light.brightness=r->brightness;
 if(r->period_ms>=0)m->led.sleep_light.period_ms=r->period_ms;
 if(r->timer_minutes>=0){
  m->led.sleep_light.timer_minutes=r->timer_minutes;
  m->led.sleep_light.remaining_ms=r->timer_minutes?(r->timer_minutes*60000):0;}
 if(r->restore_on_boot>=0)m->led.sleep_light.restore_on_boot=r->restore_on_boot?1:0;
 if(!m->led.sleep_light.active)m->led.sleep_light.remaining_ms=0;
 return LE_OK;}
static int recovery_configure_mock(struct le_backend*b,int enabled,int auto_enabled,int timeout_ms){
 struct mock_state*m=M(b);
 if(timeout_ms<30000||timeout_ms>600000)return LE_INVALID;
 m->net.recovery.enabled=enabled?1:0;
 m->net.recovery.auto_enabled=auto_enabled?1:0;
 m->net.recovery.auto_timeout_ms=timeout_ms;
 strcpy(m->net.recovery.mode,enabled?(auto_enabled?"armed":"client"):"off");
 return LE_OK;}
/* The reveal is refused whenever the mock models the captive AP as serving,
   matching the core's client-connected-only rule. */
static int recovery_prepare_mock(struct le_backend*b,char*out,size_t size){
 struct mock_state*m=M(b);
 if(!m->net.recovery.enabled)return LE_INVALID;
 if(!strcmp(m->net.recovery.mode,"active"))return LE_INVALID;
 m->net.recovery.secret_available=1;
 if(out&&size)
  snprintf(out,size,"{\"ssid\":\"%s\",\"psk\":\"%s\"}",m->net.recovery.ssid,
           "MOCK-PSK-0000-0000-0000-0000-0000");
 return LE_OK;}
static int recovery_stop_mock(struct le_backend*b){
 struct mock_state*m=M(b);
 strcpy(m->net.recovery.mode,"off");
 m->net.recovery.auto_pending=0;m->net.recovery.auto_countdown_ms=0;
 return LE_OK;}
static int spotify_mock(struct le_backend*b,struct le_spotify_state*o){struct mock_state*m=M(b);memset(o,0,sizeof(*o));o->installed=1;o->enabled=(m->integrations_spotify!=0);strcpy(o->device_name,m->spotify_device_name);strcpy(o->status,o->enabled?"ready":"stopped");return LE_OK;}
static int spotify_set_mock(struct le_backend*b,int e){struct mock_state*m=M(b);if(e!=0&&e!=1)return LE_INVALID;m->integrations_spotify=e;return LE_OK;}
static void mock_timer_remove(struct mock_state*m,int i){memmove(&m->timers[i],&m->timers[i+1],(size_t)(m->timer_count-i-1)*sizeof(m->timers[0]));memmove(&m->timer_due[i],&m->timer_due[i+1],(size_t)(m->timer_count-i-1)*sizeof(m->timer_due[0]));--m->timer_count;}
static void mock_timers_tick(struct mock_state*m){long long now=mock_timer_now_ms();int i=0;while(i<m->timer_count){long long remaining;if(!strcmp(m->timers[i].state,"ringing")){if(now>=m->timer_due[i]){mock_timer_remove(m,i);continue;}++i;continue;}if(strcmp(m->timers[i].state,"pending")){++i;continue;}if(now>=m->timer_due[i]){if(now-m->timer_due[i]>LE_TIMER_MISS_GRACE_SECONDS*1000LL){mock_timer_remove(m,i);++m->timer_missed;continue;}strcpy(m->timers[i].state,"ringing");m->timers[i].seconds_remaining=0;m->timer_due[i]=now+LE_TIMER_RING_SECONDS*1000LL;}else{remaining=m->timer_due[i]-now;m->timers[i].seconds_remaining=(long)((remaining+(strcmp(m->timers[i].kind,"alarm")?0:999))/1000LL);}++i;}}
static int timers_mock(struct le_backend*b,struct le_timer_list*o){size_t i;mock_timers_tick(M(b));memset(o,0,sizeof(*o));o->available=1;o->missed=(int)M(b)->timer_missed;for(i=0;i<(size_t)M(b)->timer_count&&i<sizeof(o->items)/sizeof(o->items[0]);i++){o->items[o->count++]=M(b)->timers[i];if(!strcmp(M(b)->timers[i].state,"ringing"))o->ringing++;}return LE_OK;}
static int timer_add_mock(struct le_backend*b,int seconds,const char*label,unsigned*id){struct mock_state*m=M(b);struct le_timer_entry*e;if(seconds<1||seconds>604800)return LE_INVALID;if(m->timer_count>=(int)(sizeof(m->timers)/sizeof(m->timers[0])))return LE_BUSY;e=&m->timers[m->timer_count++];memset(e,0,sizeof(*e));e->id=m->next_timer_id++;strcpy(e->kind,"countdown");strcpy(e->state,"pending");e->seconds_remaining=seconds;m->timer_due[m->timer_count-1]=mock_timer_now_ms()+seconds*1000LL;if(label)snprintf(e->label,sizeof(e->label),"%s",label);if(id)*id=e->id;return LE_OK;}
/* The mock counts an alarm down to the wall-clock instant, like timerd does once the clock is set. */
static int timer_add_alarm_mock(struct le_backend*b,long long epoch,const char*label,unsigned*id){struct mock_state*m=M(b);struct le_timer_entry*e;long long remaining=epoch-(long long)time(0);if(remaining<1||remaining>604800)return LE_INVALID;if(m->timer_count>=(int)(sizeof(m->timers)/sizeof(m->timers[0])))return LE_BUSY;e=&m->timers[m->timer_count++];memset(e,0,sizeof(*e));e->id=m->next_timer_id++;strcpy(e->kind,"alarm");strcpy(e->state,"pending");e->seconds_remaining=(long)remaining;m->timer_due[m->timer_count-1]=mock_timer_now_ms()+remaining*1000LL;if(label)snprintf(e->label,sizeof(e->label),"%s",label);if(id)*id=e->id;return LE_OK;}
/* A weekly alarm on the mock: the same next-occurrence rule the daemon uses. */
static int timer_add_repeat_mock(struct le_backend*b,int hour,int minute,unsigned days,const char*label,unsigned*id){struct mock_state*m=M(b);struct le_timer_entry*e;long long due;long long remaining;if(hour<0||hour>23||minute<0||minute>59||!(days&0x7fU)||(days&~0x7fU))return LE_INVALID;if(le_timer_next_repeat_epoch((long long)time(0),hour,minute,days,&due)!=LE_TIMER_OK)return LE_INVALID;if(m->timer_count>=(int)(sizeof(m->timers)/sizeof(m->timers[0])))return LE_BUSY;remaining=due-(long long)time(0);e=&m->timers[m->timer_count++];memset(e,0,sizeof(*e));e->id=m->next_timer_id++;strcpy(e->kind,"alarm");strcpy(e->state,"pending");e->seconds_remaining=(long)remaining;e->repeat_days=days;e->hour=hour;e->minute=minute;m->timer_due[m->timer_count-1]=mock_timer_now_ms()+remaining*1000LL;if(label)snprintf(e->label,sizeof(e->label),"%s",label);if(id)*id=e->id;return LE_OK;}
/* Snooze every ringing alarm for the fixed snooze period, as timerd does. */
static int timer_snooze_mock(struct le_backend*b,int*snoozed){struct mock_state*m=M(b);int i,n=0;mock_timers_tick(m);for(i=0;i<m->timer_count;i++){if(strcmp(m->timers[i].state,"ringing")||strcmp(m->timers[i].kind,"alarm"))continue;strcpy(m->timers[i].state,"pending");m->timers[i].seconds_remaining=LE_TIMER_SNOOZE_SECONDS;m->timer_due[i]=mock_timer_now_ms()+LE_TIMER_SNOOZE_SECONDS*1000LL;++n;}if(snoozed)*snoozed=n;return LE_OK;}
/* The mock counts a reminder down like an alarm; it has no speaker, so the
   ring-state transition here stands in for timerd's announcement. */
static int timer_add_reminder_mock(struct le_backend*b,int hour,int minute,unsigned days,const char*label,unsigned*id){struct mock_state*m=M(b);struct le_timer_entry*e;long long due;long long remaining;if(hour<0||hour>23||minute<0||minute>59||(days&~0x7fU))return LE_INVALID;if(days?le_timer_next_repeat_epoch((long long)time(0),hour,minute,days,&due)!=LE_TIMER_OK:le_timer_next_alarm_epoch((long long)time(0),hour,minute,&due)!=LE_TIMER_OK)return LE_INVALID;if(m->timer_count>=(int)(sizeof(m->timers)/sizeof(m->timers[0])))return LE_BUSY;remaining=due-(long long)time(0);e=&m->timers[m->timer_count++];memset(e,0,sizeof(*e));e->id=m->next_timer_id++;strcpy(e->kind,"reminder");strcpy(e->state,"pending");e->seconds_remaining=(long)remaining;e->repeat_days=days;e->hour=hour;e->minute=minute;m->timer_due[m->timer_count-1]=mock_timer_now_ms()+remaining*1000LL;if(label)snprintf(e->label,sizeof(e->label),"%s",label);if(id)*id=e->id;return LE_OK;}
/* Sunrise lead time on the mock: kept per process, as the mock has no disk. */
static int mock_sunrise_minutes;
static int timer_sunrise_get_mock(struct le_backend*b,int*minutes){(void)b;if(minutes)*minutes=mock_sunrise_minutes;return LE_OK;}
static int timer_sunrise_set_mock(struct le_backend*b,int minutes){(void)b;if(minutes!=0&&(minutes<5||minutes>30))return LE_INVALID;mock_sunrise_minutes=minutes;return LE_OK;}
static int timer_cancel_mock(struct le_backend*b,unsigned id){struct mock_state*m=M(b);int i;mock_timers_tick(m);for(i=0;i<m->timer_count;i++){if(m->timers[i].id!=id)continue;if(strcmp(m->timers[i].state,"pending"))return LE_INVALID;memmove(&m->timers[i],&m->timers[i+1],(size_t)(m->timer_count-i-1)*sizeof(m->timers[0]));memmove(&m->timer_due[i],&m->timer_due[i+1],(size_t)(m->timer_count-i-1)*sizeof(m->timer_due[0]));--m->timer_count;return LE_OK;}return LE_INVALID;}
static int timer_dismiss_mock(struct le_backend*b,int*stopped){struct mock_state*m=M(b);int i=0,n=0;while(i<m->timer_count){if(!strcmp(m->timers[i].state,"ringing")){memmove(&m->timers[i],&m->timers[i+1],(size_t)(m->timer_count-i-1)*sizeof(m->timers[0]));memmove(&m->timer_due[i],&m->timer_due[i+1],(size_t)(m->timer_count-i-1)*sizeof(m->timer_due[0]));--m->timer_count;++n;continue;}++i;}if(stopped)*stopped=n;return LE_OK;}
static int owner_eq_mock(struct le_backend*b,const char*preset,const int*h){if(fail(M(b),"owner-eq"))return LE_IO;memcpy(M(b)->audio.eq_halves,h,sizeof(M(b)->audio.eq_halves));snprintf(M(b)->audio.eq_preset,sizeof(M(b)->audio.eq_preset),"%s",preset);return save(M(b));}
static int led_listening_direction_mock(struct le_backend*b,int v){if(v!=0&&v!=1)return LE_INVALID;if(fail(M(b),"led-listening-direction"))return LE_IO;M(b)->led.listening_direction=v;return save(M(b));}
static int speaker_boost_mock(struct le_backend*b,int db){if(fail(M(b),"speaker-boost"))return LE_IO;M(b)->audio.boost_db=db;return save(M(b));}
static int wake_engine_set_mock(struct le_backend*b,const char*s){snprintf(M(b)->wake.wake_engine,sizeof(M(b)->wake.wake_engine),"%s",s);return LE_OK;}
static int do_not_disturb_mock(struct le_backend*b,int enabled){(void)b;(void)enabled;return LE_OK;}
static const struct le_backend_ops ops={destroy,status,device,audio,volume,gain,mute,tone,tts_voice,0,0,noise_start_mock,noise_stop_mock,simulate_audio_mock,radio_play_mock,radio_stop_mock,radio_playing_mock,led,colour,brightness,visualizer_enabled,boot_led,led_profile,night_mock,led_test,network,scan,connect_wifi,disconnect_wifi,hostname,wake,wake_set,sensitivity,wake_test,bluetooth,bluetooth_set,bluetooth_scan_mock,bluetooth_pair_mock,bluetooth_unpair_mock,bluetooth_disconnect_mock,bluetooth_pairing_response_mock,bluetooth_discoverable_mock,bluetooth_connectable_mock,bluetooth_pairing_mode_mock,bluetooth_clock_resync_mock,bluetooth_wall_clock_mock,airplay,airplay_set,playback,reboot,shutdown,reset,tick,control,
 spotify_mock, spotify_set_mock,
 /* light: the mock has no sensor; the dispatcher reports unsupported. */
 0,
 /* sound_sample: the mock has no speaker; preview reports unsupported. */
 0,
 timers_mock, timer_add_mock, timer_cancel_mock, timer_dismiss_mock, timer_add_alarm_mock,
 noise_start_ex_mock, led_idle_mode_mock, led_sleep_mock,
 recovery_configure_mock, recovery_prepare_mock, recovery_stop_mock,
 /* network_portal: the mock never stalls; the dispatcher falls back to the
 normal network op. */
 0,
 reboot_bootloader,
 volume_leveling_mock,
 sendspin_mock, sendspin_set_mock, sendspin_pairing_token_mock, sendspin_reset_pairing_mock,
 reply_volume_mock,
 microphone_mix_mock, microphone_lane_mock,
 timer_add_repeat_mock, timer_snooze_mock, timer_add_reminder_mock,
 timer_sunrise_get_mock,
 timer_sunrise_set_mock,
 sendspin_set_unpaired_mock,
 do_not_disturb_mock,
 owner_eq_mock, speaker_boost_mock,
 led_listening_direction_mock,
 duck_percent_mock, wake_engine_set_mock};
int le_mock_create(struct le_backend*b,const char*mock,const char*cfg,unsigned seed){struct mock_state*m=calloc(1,sizeof(*m));if(!m)return LE_IO;defaults(m,seed);load_profile(m,mock,seed);if(cfg){strncpy(m->config_path,cfg,sizeof(m->config_path)-1);load(m,cfg);}b->data=m;b->ops=&ops;return LE_OK;}
