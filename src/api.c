#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "version.h"
#include "api.h"
#include "news.h"
#include "tls.h"
#include "adapter/adapter.h"
#include "adapter/audio_profile.h"
#include "adapter/timer_schedule.h"
#include "adapter/voice_clip_store.h"
#include "adapter/wyoming_client.h"
#ifdef LE_RADIO_API
#include "api_target.h"
#else
/* Images without the radio API call the radio hooks as no-ops, so api_init
 * stays one statement list without preprocessor lines in it. */
#define le_api_target_radio_defaults(c) ((void)(c))
#define le_api_target_radio_load(c, saved) ((void)(c), (void)(saved))
#endif
#include "config_store.h"
#include "feature_provenance.h"
#include "authority_provenance.h"
#include "boot_control.h"
#include "json.h"
#include "wake_diagnostic.h"
#include "wake_model.h"
#include "wake_model_store.h"
#include "logd.h"
#include "log.h"
#include "service_env.h"
#include "update_identity.h"
#include "timezone.h"
#include "sound_store.h"
#include "peers.h"
#include "peer_link.h"
#include "peer_group.h"
#include "peer_settings.h"
#include "peer_announce.h"
#include "owner_eq.h"
#include "adapter/mdns_client.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include <sys/mount.h>
#include <sys/klog.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#ifndef LE_TLS_AVAILABLE
#define LE_TLS_AVAILABLE 0
#endif
static int button_action_valid(const char *action);
static int button_action_long_valid(const char *action);
static int button_sound_list_valid(const char *list);
static void out(struct api_response*r,int status,const char*fmt,...){va_list ap;r->status=status;strcpy(r->type,"application/json; charset=utf-8");va_start(ap,fmt);r->length=(size_t)vsnprintf(r->body,sizeof(r->body),fmt,ap);va_end(ap);if(r->length>=sizeof(r->body))r->length=sizeof(r->body)-1;}
static void ok(struct api_response*r,const char*data){out(r,200,"{\"ok\":true,\"data\":%s,\"error\":null}",data?data:"{}");}static void err(struct api_response*r,int status,int rc,const char*msg){char e[256];json_escape(e,sizeof(e),msg);out(r,status,"{\"ok\":false,\"data\":null,\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}",le_result_code(rc),e);}static void method_not_allowed(struct api_response*r){err(r,405,LE_INVALID,"HTTP method is not allowed for this endpoint");}
static int api_bootstrap_required_internal(const struct api_context*c){return c&&c->users_path[0]&&!c->auth.enabled&&!c->auth_token[0];}
int api_bootstrap_required(const struct api_context*c){return api_bootstrap_required_internal(c);}
void api_set_https_active(struct api_context*c,int active){if(!c)return;c->https_active=active?1:0;if(c->https_active&&c->sessions_path[0])le_auth_load_sessions(&c->auth,c->sessions_path);else if(!c->https_active&&c->sessions_path[0])unlink(c->sessions_path);}
static int persist_auth_sessions(const struct api_context*c){return c&&c->https_active&&c->sessions_path[0];}
static int mac_override_valid(const char *in, char *out, size_t out_size);
static int changing(const char*m){return strcmp(m,"GET")&&strcmp(m,"HEAD");}static int constant_equal(const char*a,const char*b){size_t al=strlen(a),bl=strlen(b),i,n=al>bl?al:bl;unsigned diff=(unsigned)(al^bl);for(i=0;i<n;i++){unsigned ac=i<al?(unsigned char)a[i]:0,bc=i<bl?(unsigned char)b[i]:0;diff|=ac^bc;}return diff==0;}/*
 * The origin must name the same host this request arrived on. Both schemes are
 * accepted: once the daemon can serve HTTPS, the browser sends
 * "https://host:8443" for the device's own UI, and matching only "http://"
 * rejected the device's own pages -- login over HTTPS failed with "Origin is
 * not allowed". The host comparison is what actually constrains this, and it
 * is unchanged; the scheme was never the part doing the work.
 */
static int origin_matches_host(const char*origin,const char*host){const char*rest=0;if(!host[0])return 0;if(!strncmp(origin,"http://",7))rest=origin+7;else if(!strncmp(origin,"https://",8))rest=origin+8;return rest&&constant_equal(rest,host);}
static int loopback_origin(const char*o){const char*host;if(!strncmp(o,"http://",7))host=o+7;else if(!strncmp(o,"https://",8))host=o+8;else return 0;if(!strncmp(host,"127.0.0.1",9))host+=9;else if(!strncmp(host,"localhost",9))host+=9;else return 0;return !*host||*host==':';}
/* Paired-device proof (#450): another device asks without a session; the
   answer is only a signature over its own nonce, and is given only to GET. */
static int peer_proof_path(const struct api_request*q){return !strcmp(q->method,"GET")&&!strncmp(q->path,"/api/v1/peer/proof",18)&&(q->path[18]==0||q->path[18]=='?');}
/* Device-to-device POSTs carry a sealed packet as the whole body (#448 group commands, #449 settings copies); the packet is their credential. */
static int peer_command_path(const struct api_request*q){return !strcmp(q->method,"POST")&&(!strcmp(q->path,"/api/v1/peer/command")||!strcmp(q->path,"/api/v1/peer/settings")||!strcmp(q->path,"/api/v1/peer/announce"));}
static int allowed_origin(const struct api_context*c,const struct api_request*q){const char*origin=q->origin;if(!origin[0]||c->allow_insecure_lan)return 1;if(c->allowed_origin[0])return constant_equal(origin,c->allowed_origin);if(origin_matches_host(origin,q->host))return 1;return loopback_origin(origin);}static int security(const struct api_context*c,const struct api_request*q,struct api_response*r){int authorized=0,bootstrap_path=!strcmp(q->path,"/api/v1/auth/bootstrap")&&!strcmp(q->method,"POST"),login_path=!strcmp(q->path,"/api/v1/auth/login")&&!strcmp(q->method,"POST");if(!strcmp(q->path,"/api/v1/config")||bootstrap_path||login_path||peer_proof_path(q)||peer_command_path(q))authorized=1;if(!authorized&&c->auth_token[0]){char expected[256];snprintf(expected,sizeof(expected),"Bearer %s",c->auth_token);authorized=constant_equal(q->authorization,expected);}if(!authorized&&c->auth.enabled&&!strncmp(q->authorization,"Bearer ",7))authorized=le_auth_session((struct le_auth_db*)&c->auth,q->authorization+7,0,0);if(api_bootstrap_required_internal(c)&&!authorized){err(r,401,LE_AUTH,"Initial account setup is required");return 0;}if((c->auth_token[0]||c->auth.enabled)&&!authorized){err(r,401,LE_AUTH,"Authentication is required");return 0;}/* The signed group packet (#448) is the credential here, as the proof GET is; it carries no CSRF token. */
if(!changing(q->method)||peer_command_path(q))return 1;if(!constant_equal(q->csrf,c->csrf_token)){err(r,403,LE_AUTH,"Missing or invalid CSRF token");return 0;}if(!allowed_origin(c,q)){err(r,403,LE_AUTH,"Origin is not allowed");return 0;}return 1;}
static int body_ok(const struct api_request*q,struct api_response*r){if(!json_valid_object(q->body,q->body_len)){err(r,400,LE_INVALID,"Request body must be a valid JSON object");return 0;}return 1;}
static int valid_utf8(const char*s,size_t n){const unsigned char*p=(const unsigned char*)s;size_t i=0;while(i<n){unsigned char c=p[i];if(c<=0x7f){i++;continue;}if(c>=0xc2&&c<=0xdf){if(i+1>=n||(p[i+1]&0xc0)!=0x80)return 0;i+=2;continue;}if(c==0xe0){if(i+2>=n||p[i+1]<0xa0||p[i+1]>0xbf||(p[i+2]&0xc0)!=0x80)return 0;i+=3;continue;}if((c>=0xe1&&c<=0xec)||(c>=0xee&&c<=0xef)){if(i+2>=n||(p[i+1]&0xc0)!=0x80||(p[i+2]&0xc0)!=0x80)return 0;i+=3;continue;}if(c==0xed){if(i+2>=n||p[i+1]<0x80||p[i+1]>0x9f||(p[i+2]&0xc0)!=0x80)return 0;i+=3;continue;}if(c==0xf0){if(i+3>=n||p[i+1]<0x90||p[i+1]>0xbf||(p[i+2]&0xc0)!=0x80||(p[i+3]&0xc0)!=0x80)return 0;i+=4;continue;}if(c>=0xf1&&c<=0xf3){if(i+3>=n||(p[i+1]&0xc0)!=0x80||(p[i+2]&0xc0)!=0x80||(p[i+3]&0xc0)!=0x80)return 0;i+=4;continue;}if(c==0xf4){if(i+3>=n||p[i+1]<0x80||p[i+1]>0x8f||(p[i+2]&0xc0)!=0x80||(p[i+3]&0xc0)!=0x80)return 0;i+=4;continue;}return 0;}return 1;}
static const char *update_path(void){const char *p=getenv("LIBREECHO_UPDATE");return p&&*p?p:"/usr/local/sbin/libreecho-update";}
static const char *update_fetch_path(void){const char *p=getenv("LIBREECHO_UPDATE_FETCH");return p&&*p?p:"/usr/local/sbin/libreecho-update-fetch";}
static int update_fetch_supported(const struct api_context*c){return !strcmp(le_backend_mode(c->backend),"linux")&&!access(update_path(),X_OK)&&!access(update_fetch_path(),X_OK);}

static int key_from_file(const char*,const char*,char*,size_t);
/*
 * How large an uploaded OTA package may be.
 *
 * The ceiling is fixed and is the real limit: LE_UPDATE_MAX_BYTES is what
 * http_server.c refuses above, and a bounded ceiling on a client-fed stream is
 * the design rather than an accident. What the device adds underneath it is
 * where the package actually goes -- it is streamed to a file under
 * LE_UPDATE_STAGE_DIR before the installer is handed it, so a device with less
 * free space there than the ceiling cannot take a package of that size no
 * matter what the ceiling says.
 *
 * Advertising the ceiling on such a device is how you get a 30 MiB upload that
 * transfers for a minute and then dies with a write error. Reporting the
 * smaller of the two lets a client say no before sending anything. A margin is
 * held back because the installer needs room of its own beside the package.
 *
 * statvfs failing is not treated as zero: an image without the staging
 * directory yet, or a filesystem that cannot answer, falls back to the ceiling
 * rather than declaring uploads impossible.
 *
 * LIBREECHO_UPDATE_STAGE overrides the directory, the same way
 * LIBREECHO_UPDATE overrides the installer path, so a test can point this at
 * a filesystem it knows the size of.
 */
size_t le_update_max_upload_bytes(void)
{
    struct statvfs fs;
    unsigned long long free_bytes, margin = LE_UPDATE_STAGE_MARGIN_BYTES;
    const char *dir = getenv("LIBREECHO_UPDATE_STAGE");

    if (!dir || !*dir)
        dir = LE_UPDATE_STAGE_DIR;
    if (statvfs(dir, &fs) && statvfs(LE_UPDATE_STAGE_PARENT, &fs))
        return LE_UPDATE_MAX_BYTES;
    free_bytes = (unsigned long long)fs.f_bavail * (unsigned long long)fs.f_frsize;
    if (free_bytes <= margin)
        return 0;
    free_bytes -= margin;
    return free_bytes < LE_UPDATE_MAX_BYTES ? (size_t)free_bytes
                                            : (size_t)LE_UPDATE_MAX_BYTES;
}
int api_update_upload_authorize(struct api_context*c,const struct api_request*q,struct api_response*r){if(strcmp(q->path,"/api/v1/system/update/upload")||strcmp(q->method,"POST")){method_not_allowed(r);return 0;}if(!security(c,q,r))return 0;if(strcmp(le_backend_mode(c->backend),"linux")||access("/usr/local/sbin/libreecho-update",X_OK)){err(r,501,LE_NOT_SUPPORTED,"Signed OTA updates are unavailable on this image");return 0;}return 1;}
/* Owner event sounds (#410). "/api/v1/sounds/<event>" plus an optional
   "/select" or "/preview" action; any other shape is not a sound route. */
static int sound_route(const char*path,int*index,const char**action){char id[16];size_t n;const char*rest;if(strncmp(path,"/api/v1/sounds/",15))return 0;path+=15;n=strcspn(path,"/");if(!n||n>=sizeof(id))return 0;memcpy(id,path,n);id[n]=0;rest=path+n;if(!*rest)*action="";else if(!strcmp(rest,"/select"))*action="select";else if(!strcmp(rest,"/preview"))*action="preview";else return 0;*index=le_event_sound_index(id);return *index>=0;}
int api_sound_upload_authorize(struct api_context*c,const struct api_request*q,struct api_response*r,int*index){const char*action="";if(!sound_route(q->path,index,&action)||action[0]){err(r,404,LE_INVALID,"Sound event was not found; use wake, end or timer");return 0;}if(strcmp(q->method,"PUT")){method_not_allowed(r);return 0;}return security(c,q,r);}
static void sounds_list(struct api_response*r){char list[1536];if(le_sound_store_json(le_event_sound_dir(),list,sizeof(list))){err(r,503,LE_IO,"Sounds could not be listed");return;}ok(r,list);}
static int sound_preview(struct api_context*c,int index){struct le_adapter*a;char args[64],data[256];int rc;if(!strcmp(le_backend_mode(c->backend),"mock"))return LE_OK;a=le_adapter_connect(LE_ADAPTER_AUDIO_SOCK,1000);if(!a)return LE_NOT_SUPPORTED;le_adapter_set_io_timeout(a,1000);snprintf(args,sizeof(args),"{\"event\":\"%s\",\"preview\":true}",le_event_sound_slots[index].id);data[0]=0;rc=le_adapter_call(a,"event_sound",args,data,sizeof(data));le_adapter_close(a);if(rc!=LE_ADAPTER_OK)return LE_IO;{int playing=0,busy=0;(void)json_get_top_level_bool(data,strlen(data),"playing",&playing);(void)json_get_top_level_bool(data,strlen(data),"busy",&busy);return playing?LE_OK:busy?LE_BUSY:LE_INVALID;}}
static int sounds_handle(struct api_context*c,const struct api_request*q,struct api_response*r){int index=-1;const char*action="";const char*dir=le_event_sound_dir();if(!strcmp(q->path,"/api/v1/sounds")){if(!strcmp(q->method,"GET")){sounds_list(r);return 1;}method_not_allowed(r);return 1;}if(strncmp(q->path,"/api/v1/sounds/",15))return 0;if(!sound_route(q->path,&index,&action)){err(r,404,LE_INVALID,"Sound event was not found; use wake, end or timer");return 1;}
 if(!strcmp(action,"select")){char selected[16];int got,rc;if(strcmp(q->method,"POST")){method_not_allowed(r);return 1;}if(json_duplicate_key(q->body,q->body_len,"selected")||(got=json_get_string_top_level(q->body,"selected",selected,sizeof(selected)))!=1||(strcmp(selected,"custom")&&strcmp(selected,"default"))){err(r,400,LE_INVALID,"selected must be custom or default");return 1;}rc=le_sound_store_select(dir,index,!strcmp(selected,"custom"));if(rc==1){err(r,409,LE_INVALID,"No sound has been uploaded for this event");return 1;}if(rc){err(r,503,LE_IO,"Sound choice could not be saved");return 1;}api_log(c,"info",!strcmp(selected,"custom")?"Owner sound selected":"Built-in sound selected");sounds_list(r);return 1;}
 if(!strcmp(action,"preview")){int rc;if(strcmp(q->method,"POST")){method_not_allowed(r);return 1;}if(!le_sound_store_uploaded(dir,index)){err(r,409,LE_INVALID,"No sound has been uploaded for this event");return 1;}rc=sound_preview(c,index);if(rc==LE_INVALID){err(r,409,LE_INVALID,"No sound has been uploaded for this event");return 1;}if(rc==LE_BUSY){err(r,409,LE_BUSY,"Another sound is playing; try again when it finishes");return 1;}if(rc){err(r,503,rc,"Sound could not be played");return 1;}ok(r,"{\"playing\":true}");return 1;}
 if(!strcmp(q->method,"DELETE")){if(le_sound_store_delete(dir,index)){err(r,503,LE_IO,"Sound could not be removed");return 1;}api_log(c,"info","Owner sound removed");sounds_list(r);return 1;}
 method_not_allowed(r);return 1;}
int api_update_fetch_authorize(struct api_context*c,const struct api_request*q,struct api_response*r){int apply=!strcmp(q->path,"/api/v1/system/update/apply"),path_ok=!strcmp(q->path,"/api/v1/system/update/check")||apply;char status[64]="";if(!path_ok||strcmp(q->method,"POST")){method_not_allowed(r);return 0;}if(!security(c,q,r))return 0;if(!update_fetch_supported(c)){err(r,501,LE_NOT_SUPPORTED,"GitHub OTA updates are unavailable on this image");return 0;}if(apply&&(!key_from_file("/data/libreecho/update/check-status","status",status,sizeof(status))||strcmp(status,"update-available"))){err(r,409,LE_BUSY,"No checked update is currently available");return 0;}return 1;}
int api_update_channel_authorize(struct api_context*c,const struct api_request*q,struct api_response*r,char*channel,size_t channel_size){if(strcmp(q->method,"PUT")){method_not_allowed(r);return 0;}if(!security(c,q,r))return 0;if(!body_ok(q,r))return 0;if(!update_fetch_supported(c)){err(r,501,LE_NOT_SUPPORTED,"GitHub OTA updates are unavailable on this image");return 0;}if(!channel||json_get_string(q->body,"channel",channel,channel_size)!=1||(strcmp(channel,"stable")&&strcmp(channel,"dev"))||json_duplicate_key(q->body,q->body_len,"channel")){err(r,400,LE_INVALID,"Channel must be stable or dev");return 0;}return 1;}
static int key_from_stream(FILE*f,const char*key,char*out,size_t size){char line[256];size_t n=strlen(key);while(fgets(line,sizeof(line),f))if(!strncmp(line,key,n)&&line[n]=='='){size_t len=strcspn(line+n+1,"\r\n");if(len>=size)len=size-1;memcpy(out,line+n+1,len);out[len]=0;return 1;}return 0;}
static int key_from_file(const char*path,const char*key,char*out,size_t size){FILE*f=fopen(path,"r");int found;if(!f)return 0;found=key_from_stream(f,key,out,size);fclose(f);return found;}
static void update_status_json(struct api_context*c,struct api_response*r)
{
    FILE*f;
    char selected[4]="-",current[4]="-",inactive[4]="-",pending_slot[4]="-";
    char state[64]="idle",progress_text[16]="0",version[96]="";
    char installed_version[96]="",rollback_version[96]="",latest_version[96]="";
    char check_status[64]="not-checked",check_error[96]="";
    char resolved_tag[LE_UPDATE_TAG_SIZE]="",ota_sha[LE_UPDATE_SHA_SIZE]="";
    char source[64]="github-releases",channel[32]="stable",reachable[16]="unknown";
    char automatic_text[16]="0";
    char last_check_text[24]="0",last_success_text[24]="0";
    char escaped_state[128],escaped_version[192],escaped_installed[192];
    char escaped_rollback[192],escaped_latest[192],escaped_check_status[128];
    char escaped_check_error[192],escaped_source[128],escaped_channel[64];
    char escaped_reachable[32];
    char escaped_resolved_tag[192],escaped_ota_sha[160];
    char components[LE_FEATURE_COMPONENTS_JSON_MAX],authority[LE_AUTHORITY_PROVENANCE_JSON_MAX];
    char escaped_transaction_state[80],escaped_last_result[80];
    le_feature_transaction_state transaction;
    int supported=!strcmp(le_backend_mode(c->backend),"linux")&&
        !access("/usr/local/sbin/libreecho-bootctl",X_OK)&&
        !access("/usr/local/sbin/libreecho-update",X_OK)&&
        !access("/usr/local/sbin/libreecho-update-fetch",X_OK);
    int progress=0,pending=0,automatic=0,allow_unsigned=0;
    long last_check=0,last_success=0;

    if(supported){
        key_from_file("/data/libreecho/update/state","state",state,sizeof(state));
        key_from_file("/data/libreecho/update/state","progress",progress_text,
                      sizeof(progress_text));
        key_from_file("/data/libreecho/update/pending","version",version,
                      sizeof(version));
        key_from_file("/data/libreecho/update/pending","slot",pending_slot,
                      sizeof(pending_slot));
        key_from_file("/data/libreecho/update/installed","version",
                      installed_version,sizeof(installed_version));
        key_from_file("/data/libreecho/update/rolled-back","version",
                      rollback_version,sizeof(rollback_version));
        /* Every field of the check record is read in one pass over one opened
           snapshot. The check writer commits a new record with an atomic rename
           while GETs stay serviceable, so separate reads could describe two
           checks at once -- an old status or version beside the next check's
           identity. */
        {
            struct le_update_field check_fields[]={
                {"status",check_status,sizeof(check_status)},
                {"error",check_error,sizeof(check_error)},
                {"source",source,sizeof(source)},
                {"channel",channel,sizeof(channel)},
                {"source_reachable",reachable,sizeof(reachable)},
                {"latest_version",latest_version,sizeof(latest_version)},
                {LE_UPDATE_TAG_KEY,resolved_tag,sizeof(resolved_tag)},
                {LE_UPDATE_SHA_KEY,ota_sha,sizeof(ota_sha)},
                {"last_check_epoch",last_check_text,sizeof(last_check_text)},
                {"last_success_epoch",last_success_text,sizeof(last_success_text)}
            };
            update_record_read("/data/libreecho/update/check-status",check_fields,
                               sizeof(check_fields)/sizeof(check_fields[0]));
        }
        key_from_file("/data/libreecho/update/automatic-updates","enabled",
                      automatic_text,sizeof(automatic_text));
        automatic=!strcmp(automatic_text,"1");
        progress=atoi(progress_text);
        if(progress<0||progress>100)progress=0;
        last_check=atol(last_check_text);
        last_success=atol(last_success_text);
        if(last_check<0)last_check=0;
        if(last_success<0)last_success=0;
    }
    if(supported&&(f=popen("/usr/local/sbin/libreecho-bootctl status","r"))){
        key_from_stream(f,"selected_slot",selected,sizeof(selected));
        pclose(f);
        if(selected[0]=='a'&&!selected[1]){
            strcpy(current,"a");
            strcpy(inactive,"b");
        }else if(selected[0]=='b'&&!selected[1]){
            strcpy(current,"b");
            strcpy(inactive,"a");
        }
    }
    /* A v3 pending record carries no version=; the slot alone marks it. */
    pending=supported&&update_pending_resolve(pending_slot,version,check_status,
        latest_version,state,selected,version,sizeof(version),current,inactive);
    json_escape(escaped_state,sizeof(escaped_state),state);
    json_escape(escaped_version,sizeof(escaped_version),version);
    if(!installed_version[0])snprintf(installed_version,sizeof(installed_version),"%s",LE_OS_VERSION_STRING);
    json_escape(escaped_installed,sizeof(escaped_installed),installed_version);
    json_escape(escaped_rollback,sizeof(escaped_rollback),rollback_version);
    /* Advertise unsigned manual upload only when the installed update tool
       actually supports --allow-unsigned; an older tool prints usage on the
       unknown 'capabilities' subcommand and exits non-zero, so the flag stays
       off and the UI hides the checkbox. Avoids a broken side-load path when
       this UI ships ahead of the matching platform change. */
    if(supported&&(f=popen("/usr/local/sbin/libreecho-update capabilities 2>/dev/null","r"))){
        char cap[64];
        while(fgets(cap,sizeof(cap),f)){cap[strcspn(cap,"\r\n")]=0;if(!strcmp(cap,"allow-unsigned"))allow_unsigned=1;}
        pclose(f);
    }
    le_feature_transaction_state_read(&transaction);
    le_feature_components_json(components,sizeof(components),&transaction);
    le_authority_provenance_json(authority,sizeof(authority));
    json_escape(escaped_transaction_state,sizeof(escaped_transaction_state),transaction.state);
    json_escape(escaped_last_result,sizeof(escaped_last_result),transaction.last_result);
    json_escape(escaped_latest,sizeof(escaped_latest),latest_version);
    json_escape(escaped_resolved_tag,sizeof(escaped_resolved_tag),resolved_tag);
    json_escape(escaped_ota_sha,sizeof(escaped_ota_sha),ota_sha);
    json_escape(escaped_check_status,sizeof(escaped_check_status),check_status);
    json_escape(escaped_check_error,sizeof(escaped_check_error),check_error);
    json_escape(escaped_source,sizeof(escaped_source),source);
    json_escape(escaped_channel,sizeof(escaped_channel),channel);
    json_escape(escaped_reachable,sizeof(escaped_reachable),reachable);
    out(r,200,"{\"ok\":true,\"data\":{\"supported\":%s,\"current_slot\":\"%s\","
        "\"inactive_slot\":\"%s\",\"state\":\"%s\",\"progress\":%d,"
        "\"pending_reboot\":%s,\"pending_version\":\"%s\","
        "\"installed_version\":\"%s\",\"latest_version\":\"%s\","
        "\"resolved_release_tag\":\"%s\",\"ota_sha256\":\"%s\","
        "\"channel\":\"%s\",\"source\":\"%s\",\"source_reachable\":\"%s\","
        "\"check_status\":\"%s\",\"check_error\":\"%s\","
        "\"last_check_epoch\":%ld,\"last_success_epoch\":%ld,"
        "\"automatic_updates\":%s,"
        "\"rollback_available\":%s,\"rollback_version\":\"%s\","
        "\"allow_unsigned\":%s,\"max_upload_bytes\":%zu,"
        "\"max_upload_ceiling_bytes\":%zu,"
        "\"components\":%s,\"transaction_state\":\"%s\",\"last_transaction_result\":\"%s\",\"authority_provenance\":%s},"
        "\"error\":null}",supported?"true":"false",current,inactive,escaped_state,
        progress,pending?"true":"false",escaped_version,escaped_installed,
        escaped_latest,escaped_resolved_tag,escaped_ota_sha,
        escaped_channel,escaped_source,escaped_reachable,
        escaped_check_status,escaped_check_error,last_check,last_success,
        automatic?"true":"false",supported?"true":"false",escaped_rollback,
        allow_unsigned?"true":"false",le_update_max_upload_bytes(),
        (size_t)LE_UPDATE_MAX_BYTES,components,escaped_transaction_state,
        escaped_last_result,authority);
}
static const char*agent_socket_path(void){const char*p=getenv("LIBREECHO_AGENT_SOCKET");return p&&*p?p:LE_ADAPTER_AGENT_SOCK;}
static int agent_command(const char*command,const char*args,char*output,size_t size){struct le_adapter*agent=le_adapter_connect(agent_socket_path(),15000);int rc;if(!agent)return LE_NOT_SUPPORTED;if(!strcmp(command,"respond"))le_adapter_set_io_timeout(agent,120000);rc=le_adapter_call(agent,command,args,output,size);le_adapter_close(agent);return rc==LE_ADAPTER_OK?LE_OK:rc==LE_ADAPTER_ERR_REJECTED?LE_INVALID:LE_IO;}
static void agent_result(struct api_response*r,const char*command,const char*args){char data[LE_ADAPTER_MSG_MAX];int rc=agent_command(command,args,data,sizeof(data));if(rc)err(r,rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?503:502,rc,rc==LE_NOT_SUPPORTED?"Voice assistant service is unavailable":rc==LE_INVALID?data:"Voice assistant service request failed");else ok(r,data);}
static int live_command(const char*command,const char*args,char*output,size_t size){struct le_adapter*live=le_adapter_connect(LE_ADAPTER_LIVE_SOCK,1000);int rc;if(!live)return LE_NOT_SUPPORTED;rc=le_adapter_call(live,command,args,output,size);le_adapter_close(live);return rc==LE_ADAPTER_OK?LE_OK:rc==LE_ADAPTER_ERR_REJECTED?LE_INVALID:LE_IO;}
static void live_result(struct api_response*r,const char*command,const char*args){char data[LE_ADAPTER_MSG_MAX];int rc=live_command(command,args,data,sizeof(data));if(rc)err(r,rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?503:502,rc,rc==LE_NOT_SUPPORTED?"GPT-Live service is unavailable":rc==LE_INVALID?data:"GPT-Live service request failed");else ok(r,data);}
static int wifi_scan_json(struct api_response*r,const struct le_wifi_scan*s){size_t i,n=0;char ssid[LE_TEXT*2],security[64],capabilities[256],band[64];int written;if(!r||!s)return -1;written=snprintf(r->body+n,sizeof(r->body)-n,"{\"ok\":true,\"data\":{\"networks\":[");if(written<0||(size_t)written>=sizeof(r->body)-n)return -1;n+=(size_t)written;for(i=0;i<s->count&&i<LE_MAX_WIFI;i++){json_escape(ssid,sizeof(ssid),s->networks[i].ssid);json_escape(security,sizeof(security),s->networks[i].security);json_escape(capabilities,sizeof(capabilities),s->networks[i].capabilities[0]?s->networks[i].capabilities:"unknown");json_escape(band,sizeof(band),s->networks[i].band[0]?s->networks[i].band:"unknown");written=snprintf(r->body+n,sizeof(r->body)-n,"%s{\"ssid\":\"%s\",\"security\":\"%s\",\"capabilities\":\"%s\",\"signal\":%d,\"rssi_dbm\":%d,\"frequency_mhz\":%d,\"channel\":%d,\"band\":\"%s\",\"wpa2_attempt\":%s}",i?",":"",ssid,security,capabilities,s->networks[i].signal,s->networks[i].rssi_dbm,s->networks[i].frequency_mhz,s->networks[i].channel,band,s->networks[i].wpa2_attempt?"true":"false");if(written<0||(size_t)written>=sizeof(r->body)-n)return -1;n+=(size_t)written;}written=snprintf(r->body+n,sizeof(r->body)-n,"]},\"error\":null}");if(written<0||(size_t)written>=sizeof(r->body)-n)return -1;r->status=200;strcpy(r->type,"application/json; charset=utf-8");r->length=n+(size_t)written;return 0;}
static int persist_configuration(struct api_context*);
static void radio_load(struct api_context*);
/*
 * Service control crosses a boundary: the caller's own ARGS/DAEMON/PIDFILE/
 * LOGFILE must not reach another service's init script, which resolves its
 * settings with `${VAR:-default}` and would otherwise run this daemon's
 * command line. See src/service_env.c.
 */
static int run_init_command(const char *path, const char *arg)
{
    const char *argv[3];

    argv[0] = path;
    argv[1] = arg;
    argv[2] = NULL;
    return le_service_command(path, argv) ? LE_IO : LE_OK;
}
/* One init script under the voice restart's overall deadline. There is no
 * per-command bound: agentd's `start` waits for its dependency sockets, and a
 * fixed cap would kill a start that is merely slow. The script's own group is
 * stopped by le_service_command_timeout when the deadline passes, before this
 * tracked child can exit and let a rollback race it. */
/* In the restart worker: the write end of the pipe on which it reports the
   process group of the init script it is running (0 once that is reaped), so
   the web daemon can stop the script too if it has to kill the worker. */
static int voice_pipeline_report_fd = -1;
/* In the restart worker: set once a step ran into the job's deadline, so the
   worker can report the timeout itself through its exit status. */
static int voice_pipeline_deadline_hit;
static void voice_pipeline_report_script(pid_t pgid, void *arg)
{
    ssize_t n;

    (void)arg;
    if (voice_pipeline_report_fd < 0)
        return;
    do
        n = write(voice_pipeline_report_fd, &pgid, sizeof(pgid));
    while (n < 0 && errno == EINTR);
}
static int run_init_command_within(const char *path, const char *arg,
                                   long long deadline, int *timed_out)
{
    const char *argv[3];
    long long remaining = deadline - le_service_monotonic_ms();
    int rc;

    if (remaining <= 0) {
        *timed_out = 1;
        return LE_IO;
    }
    argv[0] = path;
    argv[1] = arg;
    argv[2] = NULL;
    rc = le_service_command_watch(path, argv, (unsigned int)remaining,
                                  voice_pipeline_report_script, NULL);
    if (rc == LE_SERVICE_TIMED_OUT)
        *timed_out = 1;
    return rc ? LE_IO : LE_OK;
}
static int run_init_command_until(const char *path, const char *arg,
                                  long long deadline)
{
    return run_init_command_within(path, arg, deadline,
                                   &voice_pipeline_deadline_hit);
}
static int setup_startup_ready_valid(const char *path)
{
    FILE *f;
    char line[32];

    if (!path || !path[0] || !(f = fopen(path, "r")))
        return 0;
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    return !strcmp(line, "schema=1\n") || !strcmp(line, "schema=1\r\n");
}
static int setup_wakeword_expected(void)
{
    const char *path = getenv("LIBREECHO_FEATURE_POLICY_FILE");
    FILE *f;
    char policy[64];

    if (!path || !path[0])
        path = "/etc/libreecho/feature-policy";
    if (!(f = fopen(path, "r")))
        return 0;
    if (!fgets(policy, sizeof(policy), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    policy[strcspn(policy, "\r\n")] = 0;
    return !strcmp(policy, "preserve") ||
           !strcmp(policy, "community-noncommercial");
}
static int setup_activate_installed_features(struct api_context *c)
{
    struct le_airplay_state airplay;
    const char *activator = getenv("LIBREECHO_SETUP_FEATURE_ACTIVATOR");
    const char *ready = getenv("LIBREECHO_SETUP_STARTUP_READY");
    const char *timeout_text = getenv("LIBREECHO_SETUP_READY_TIMEOUT_TICKS");
    char *timeout_end;
    long parsed_timeout;
    int tick, timeout = 300, rc;

    if (!c || (!activator && strcmp(le_backend_mode(c->backend), "linux")))
        return LE_OK;
    if (!activator || !activator[0])
        activator = "/usr/local/sbin/libreecho-reconcile-features";
    if (access(activator, X_OK) < 0 || run_init_command(activator, NULL))
        return LE_IO;
    rc = le_set_wake_engine(c->backend,c->wake_config.wake_engine);
    if(rc&&rc!=LE_NOT_SUPPORTED)return rc;
    rc = le_set_wake_word(c->backend, c->configured_wake_word);
    if (rc && (rc != LE_NOT_SUPPORTED || setup_wakeword_expected()))
        return rc;
    rc = le_set_wake_word_sensitivity(c->backend, c->configured_wake_sensitivity);
    if (rc && (rc != LE_NOT_SUPPORTED || setup_wakeword_expected()))
        return rc;
    rc = le_set_airplay_enabled(c->backend, (c->integrations & 16u) != 0);
    if (rc)
        return rc;
    rc = le_get_airplay_state(c->backend, &airplay);
    if (rc || !airplay.available)
        return rc ? rc : LE_IO;
    if (c->integrations & 16u) {
        if (!airplay.enabled || !airplay.nqptp_running ||
            !airplay.shairport_running)
            return LE_IO;
    } else if (airplay.enabled) {
        return LE_IO;
    }
    if (!ready || !ready[0])
        ready = "/run/libreecho/startup-ready";
    if (timeout_text && timeout_text[0]) {
        errno = 0;
        parsed_timeout = strtol(timeout_text, &timeout_end, 10);
        if (!errno && timeout_end[0] == 0 && parsed_timeout > 0 &&
            parsed_timeout <= 300)
            timeout = (int)parsed_timeout;
    }
    for (tick = 0; tick < timeout; ++tick) {
        if (setup_startup_ready_valid(ready))
            return LE_OK;
        { struct timespec delay = { 0, 100000000L }; nanosleep(&delay, NULL); }
    }
    return LE_IO;
}
#ifndef LE_INIT_AGENTD
#define LE_INIT_AGENTD    "/etc/init.d/libreecho-agentd.init"
#endif
#ifndef LE_INIT_STTD
#define LE_INIT_STTD      "/etc/init.d/libreecho-sttd.init"
#endif
#ifndef LE_INIT_TTSD
#define LE_INIT_TTSD      "/etc/init.d/libreecho-ttsd.init"
#endif
#ifndef LE_INIT_ESPHOMED
#define LE_INIT_ESPHOMED  "/etc/init.d/libreecho-esphomed.init"
#endif
#ifndef LE_INIT_MDNSD
#define LE_INIT_MDNSD     "/etc/init.d/libreecho-mdnsd.init"
#endif
/* Discovery is owned by the shared libreecho-mdnsd supervisor, not by the
 * AirPlay controller. A Home Assistant discovery change therefore restarts the
 * responder service; restarting AirPlay would drop an active audio session
 * every time the pipeline mode changed. The supervisor renders its records from
 * the persisted pipeline mode and integration bit, so one restart is the whole
 * refresh. The refresh stays best-effort: its failure must never fail or roll
 * back the caller's configuration transition. It runs inside the restart job,
 * so it is bounded by what is left of the job's deadline, and running out of
 * time here does not make the transition a timeout. */
static int refresh_home_assistant_discovery(long long deadline)
{
    int ignored = 0;

    if (access(LE_INIT_MDNSD, X_OK) < 0)
        return LE_IO;
    /* Probe before acting. The supervisor is the only responder on the image,
     * so a healthy one already advertises the new state and a restart would
     * only drop every record while it comes back. */
    if (run_init_command_within(LE_INIT_MDNSD, "status", deadline,
                                &ignored) == LE_OK)
        return LE_OK;
    return run_init_command_within(LE_INIT_MDNSD, "start", deadline, &ignored);
}
static int valid_pipeline_token(const char *value)
{
    const unsigned char *p = (const unsigned char *)value;

    if (!value || !value[0])
        return 0;
    while (*p) {
        if (!isalnum(*p) && *p != '-' && *p != '_' && *p != '.')
            return 0;
        ++p;
    }
    return 1;
}
/* Home Assistant mode is served by libreecho-esphomed; its pidfile is one
   readiness signal for the ESPHome satellite. The wake socket, the waked
   daemon behind it, and the listening ESPHome port are the rest. */
#ifndef LE_ESPHOMED_PIDFILE
#define LE_ESPHOMED_PIDFILE "/var/run/libreecho-esphomed.pid"
#endif
#ifndef LE_WAKED_PIDFILE
#define LE_WAKED_PIDFILE "/var/run/libreecho-waked.pid"
#endif
#ifndef LE_WAKEWORD_SOCK
#define LE_WAKEWORD_SOCK "/run/libreecho/wakeword.sock"
#endif
#ifndef LE_ESPHOME_PORT
#define LE_ESPHOME_PORT 6053
#endif

/* Only one pipeline restart may be outstanding. The child is deliberately
 * retained as a direct child so the parent can reap it and report failures;
 * detached workers cannot be bounded or observed by the API process. */
#ifndef LE_VOICE_PIPELINE_RESTART_TIMEOUT_MS
/* agentd's `start` may wait AGENT_DEPENDENCY_TIMEOUT_SECONDS (90 s) for its
   dependency sockets (init/libreecho-agentd.init), so the job deadline sits
   above it. */
#define LE_VOICE_PIPELINE_RESTART_TIMEOUT_MS 120000
#endif
/* How long the tracked child gets to stop its own script group after the
   deadline before the tick kills the child itself. le_service_command_timeout
   spends up to two seconds there (SIGTERM grace, then SIGKILL); the tick must
   not get there first or a rollback could start while a script is alive. */
#define LE_VOICE_PIPELINE_RESTART_ESCALATE_MS 3000
/* Grace between the tick's SIGTERM and its SIGKILL. The tick never waits for
   the group: it signals, returns, and checks again on a later tick, so the web
   daemon's event loop is not held while a wedged worker dies. */
#define LE_VOICE_PIPELINE_RESTART_KILL_GRACE_MS 1000
/* Worker exit status for a job that ran into its deadline. The worker decides
   this itself: the parent only reaps on a tick, up to a second late, so the
   reap time cannot tell a late success from a timeout. */
#define LE_VOICE_PIPELINE_EXIT_TIMED_OUT 3
/* The job's overall budget; a variable so a host test can shorten it. */
static long long voice_pipeline_restart_timeout_ms =
    LE_VOICE_PIPELINE_RESTART_TIMEOUT_MS;
static pid_t voice_pipeline_restart_pid = -1;
static int voice_pipeline_restart_result = LE_OK;
/* Snapshot only voice-owned state. Restoring a whole api_context would lose
 * unrelated API changes accepted while the tracked worker was running. */
struct voice_transition_snapshot {
    struct api_context *context;
    char mode[24],previous[24],stt_uri[320],stt_model[128],tts_uri[320],tts_voice[128];
    unsigned ha_bit;int previous_valid,local_only,max_utterance,end_silence,vad_floor,noise_suppression;
};
static struct voice_transition_snapshot voice_transition;
static int voice_pipeline_rolling_back;
static int voice_pipeline_rollback_needed;   /* forward failed; rollback not launched yet */
static int voice_pipeline_rollback_failed;
static int voice_pipeline_restart_timed_out;
static long long voice_pipeline_restart_deadline_ms;
static long long voice_pipeline_restart_escalate_ms;
/* 0 until the tick escalates, 1 once SIGTERM was sent, 2 once SIGKILL was. */
static int voice_pipeline_restart_kill_stage;
/* In the web daemon: the read end of the worker's report pipe, and the init
   script process group it last reported (0 when none is running). */
static int voice_pipeline_script_fd = -1;
static pid_t voice_pipeline_script_pgid;
static int voice_pipeline_restart(const char *mode, long long deadline);

static void voice_pipeline_script_poll(void)
{
    pid_t pgid;

    if (voice_pipeline_script_fd < 0)
        return;
    while (read(voice_pipeline_script_fd, &pgid, sizeof(pgid)) ==
           (ssize_t)sizeof(pgid))
        voice_pipeline_script_pgid = pgid;
}

/* The worker is gone. If it died while an init script it started was still
   running, that script leads its own process group, which killing the worker
   did not reach: kill it too, before a rollback can start another script. The
   group is not reused while it has a member, and this runs as soon as the
   worker is reaped. */
static void voice_pipeline_script_release(void)
{
    voice_pipeline_script_poll();
    if (voice_pipeline_script_pgid > 0)
        (void)kill(-voice_pipeline_script_pgid, SIGKILL);
    voice_pipeline_script_pgid = 0;
    if (voice_pipeline_script_fd >= 0)
        close(voice_pipeline_script_fd);
    voice_pipeline_script_fd = -1;
}

/*
 * Fork a restart worker (forward or rollback). The worker is forked from the
 * web daemon and would otherwise keep its handlers: main.c's SIGTERM/SIGINT
 * handler only clears a flag, so the tick's SIGTERM would do nothing, and the
 * server's SIGCHLD reaper must not run inside the worker. Both are reset to
 * the default straight after fork, before the worker does anything else.
 */
static pid_t voice_pipeline_worker_fork(void)
{
    int report[2] = { -1, -1 };
    pid_t child;

    if (pipe(report) == 0) {
        (void)fcntl(report[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(report[1], F_SETFD, FD_CLOEXEC);
        (void)fcntl(report[0], F_SETFL, O_NONBLOCK);
    } else {
        report[0] = report[1] = -1;
    }
    child = fork();
    if (child == 0) {
        sigset_t unblock;

        (void)signal(SIGTERM, SIG_DFL);
        (void)signal(SIGINT, SIG_DFL);
        (void)signal(SIGCHLD, SIG_DFL);
        sigemptyset(&unblock);
        sigaddset(&unblock, SIGTERM);
        sigaddset(&unblock, SIGINT);
        sigaddset(&unblock, SIGCHLD);
        (void)sigprocmask(SIG_UNBLOCK, &unblock, NULL);
        (void)setpgid(0, 0);
        if (report[0] >= 0)
            close(report[0]);
        if (voice_pipeline_script_fd >= 0)
            close(voice_pipeline_script_fd);
        voice_pipeline_script_fd = -1;
        voice_pipeline_report_fd = report[1];
        voice_pipeline_deadline_hit = 0;
        return 0;
    }
    if (report[1] >= 0)
        close(report[1]);
    if (child < 0) {
        if (report[0] >= 0)
            close(report[0]);
        return child;
    }
    voice_pipeline_script_release();
    voice_pipeline_script_fd = report[0];
    voice_pipeline_script_pgid = 0;
    return child;
}

/* Start tracking a worker forked for a job that ends at `deadline`. */
static void voice_pipeline_track(pid_t child, long long deadline)
{
    voice_pipeline_restart_pid = child;
    voice_pipeline_restart_deadline_ms = deadline;
    voice_pipeline_restart_escalate_ms = deadline +
        LE_VOICE_PIPELINE_RESTART_ESCALATE_MS;
    voice_pipeline_restart_kill_stage = 0;
}
static int esphome_satellite_ready(void);
static void voice_transition_capture(struct api_context *c)
{
    voice_transition.context=c;
#define CAPTURE(field,member) snprintf(voice_transition.field,sizeof(voice_transition.field),"%s",c->member)
    CAPTURE(mode,voice_pipeline_mode);CAPTURE(previous,voice_pipeline_previous_mode);
    CAPTURE(stt_uri,stt_wyoming_uri);CAPTURE(stt_model,stt_wyoming_model);
    CAPTURE(tts_uri,tts_wyoming_uri);CAPTURE(tts_voice,tts_wyoming_voice);
#undef CAPTURE
    voice_transition.ha_bit=c->integrations&1u;
    voice_transition.previous_valid=c->voice_pipeline_previous_valid;
    voice_transition.local_only=c->privacy_local_only;
    voice_transition.max_utterance=c->stt_max_utterance_ms;
    voice_transition.end_silence=c->stt_end_silence_ms;
    voice_transition.vad_floor=c->stt_vad_floor_rms;
    voice_transition.noise_suppression=c->voice_noise_suppression;
    voice_pipeline_rollback_failed=0;
}
static void voice_transition_restore(void)
{
    struct api_context *c=voice_transition.context;
    if(!c)return;
#define RESTORE(field,member) snprintf(c->member,sizeof(c->member),"%s",voice_transition.field)
    RESTORE(mode,voice_pipeline_mode);RESTORE(previous,voice_pipeline_previous_mode);
    RESTORE(stt_uri,stt_wyoming_uri);RESTORE(stt_model,stt_wyoming_model);
    RESTORE(tts_uri,tts_wyoming_uri);RESTORE(tts_voice,tts_wyoming_voice);
#undef RESTORE
    c->integrations=(c->integrations&~1u)|voice_transition.ha_bit;
    c->voice_pipeline_previous_valid=voice_transition.previous_valid;
    c->privacy_local_only=voice_transition.local_only;
    c->stt_max_utterance_ms=voice_transition.max_utterance;
    c->stt_end_silence_ms=voice_transition.end_silence;
    c->stt_vad_floor_rms=voice_transition.vad_floor;
    c->voice_noise_suppression=voice_transition.noise_suppression;
}


/*
 * Move the tracked restart job forward without blocking.
 *
 * Collecting a finished child is safe from any request. Starting the rollback
 * is not: it restores persisted intent and forks a second restart, so a request
 * path must never do it. `allow_rollback` is 1 only in the once-a-second server
 * tick, the single driver of a rollback.
 */
static int voice_pipeline_restart_advance(int allow_rollback)
{
    int status;
    pid_t result;
    long long now;

    if (voice_pipeline_restart_pid > 0) {
        int escalated = voice_pipeline_restart_kill_stage;

        result = waitpid(voice_pipeline_restart_pid, &status, WNOHANG);
        now = le_service_monotonic_ms();
        if (result == 0) {
            /* The child enforces the same deadline on its own script group,
               so it normally exits just after it. Escalating is the backstop
               for a child wedged outside a service command; give it the grace
               it needs to stop that script group first. One step per tick:
               SIGTERM, then SIGKILL a grace later if it is still there, each
               to the worker's group and to the init script group it reported.
               The waitpid above reaps it on a later tick or request. */
            if (allow_rollback && voice_pipeline_restart_escalate_ms &&
                now >= voice_pipeline_restart_escalate_ms) {
                int sig = voice_pipeline_restart_kill_stage ? SIGKILL : SIGTERM;

                voice_pipeline_script_poll();
                le_service_group_signal(voice_pipeline_restart_pid, sig);
                if (voice_pipeline_script_pgid > 0)
                    (void)kill(-voice_pipeline_script_pgid, sig);
                if (sig == SIGTERM) {
                    voice_pipeline_restart_kill_stage = 1;
                    voice_pipeline_restart_escalate_ms =
                        now + LE_VOICE_PIPELINE_RESTART_KILL_GRACE_MS;
                } else {
                    voice_pipeline_restart_kill_stage = 2;
                    voice_pipeline_restart_escalate_ms = 0;
                }
            }
            return LE_BUSY;
        }
        voice_pipeline_script_release();
        voice_pipeline_restart_pid = -1;
        voice_pipeline_restart_deadline_ms = 0;
        voice_pipeline_restart_escalate_ms = 0;
        voice_pipeline_restart_kill_stage = 0;
        if (voice_pipeline_rolling_back) {
            if (result < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
                voice_pipeline_rollback_failed = 1;
            voice_pipeline_rolling_back = 0;
            voice_transition.context = NULL;
            return voice_pipeline_restart_result;
        }
        /* The worker's own exit status says whether it timed out; a worker
           that the tick had to kill timed out too. When the tick reaps it is
           irrelevant: a success reaped a second late is still a success. */
        if (result < 0) {
            voice_pipeline_restart_result = LE_IO;
        } else if (!WIFEXITED(status)) {
            voice_pipeline_restart_result = LE_IO;
            if (escalated)
                voice_pipeline_restart_timed_out = 1;
        } else if (WEXITSTATUS(status) == 0) {
            voice_pipeline_restart_result = LE_OK;
        } else if (WEXITSTATUS(status) == 2) {
            voice_pipeline_restart_result = LE_NOT_SUPPORTED;
        } else {
            voice_pipeline_restart_result = LE_IO;
            if (WEXITSTATUS(status) == LE_VOICE_PIPELINE_EXIT_TIMED_OUT)
                voice_pipeline_restart_timed_out = 1;
        }
        if (voice_transition.context && voice_pipeline_restart_result != LE_OK)
            voice_pipeline_rollback_needed = 1;
        else
            voice_transition.context = NULL;
    }
    if (!voice_pipeline_rollback_needed || !allow_rollback)
        return voice_pipeline_restart_result;
    {
        pid_t child;
        long long deadline;

        /* Forward transition failed: restore the saved snapshot and run it
           again. The restore and persist happen here, never from a GET. */
        voice_pipeline_rollback_needed = 0;
        voice_transition_restore();
        if (persist_configuration(voice_transition.context) != LE_OK) {
            voice_pipeline_rollback_failed = 1;
            voice_transition.context = NULL;
            return voice_pipeline_restart_result;
        }
        deadline = le_service_monotonic_ms() + voice_pipeline_restart_timeout_ms;
        child = voice_pipeline_worker_fork();
        if (child == 0) {
            if (voice_transition.context->config_path[0] &&
                setenv("LE_CONFIG_PATH", voice_transition.context->config_path, 1))
                _exit(1);
            _exit(voice_pipeline_restart(voice_transition.mode, deadline) == LE_OK
                  ? 0 : 1);
        }
        if (child < 0) {
            voice_pipeline_rollback_failed = 1;
            voice_transition.context = NULL;
        } else {
            voice_pipeline_track(child, deadline);
            voice_pipeline_rolling_back = 1;
        }
    }
    return voice_pipeline_restart_result;
}

static int voice_pipeline_restart_pending(void)
{
    (void)voice_pipeline_restart_advance(0);
    return voice_pipeline_restart_pid > 0 || voice_pipeline_rollback_needed;
}

static const char *voice_pipeline_restart_state(void)
{
    /* A read must not fork or persist. The server tick (api_tick) and the
       request-path reap advance the job; this only reports what they left. */
    if (voice_pipeline_restart_pid > 0 || voice_pipeline_rollback_needed)
        return "pending";
    return voice_pipeline_restart_result == LE_OK ? "ready" : "failed";
}

static const char *voice_pipeline_restart_phase(void)
{
    if (voice_pipeline_rollback_needed || voice_pipeline_rolling_back)
        return "rolling-back";
    if (voice_pipeline_restart_pid > 0)
        return "starting";
    return "";
}

static const char *voice_pipeline_restart_error(void)
{
    if (voice_pipeline_restart_pid > 0 || voice_pipeline_rollback_needed ||
        voice_pipeline_restart_result == LE_OK)
        return "";
    if (voice_pipeline_rollback_failed)
        return "Voice pipeline transition failed; previous pipeline could not be restored";
    if (voice_pipeline_restart_timed_out)
        return "Voice pipeline transition timed out";
    return voice_pipeline_restart_result == LE_NOT_SUPPORTED
        ? "Home Assistant voice pipeline is not installed"
        : "Voice pipeline daemon restart failed";
}

/*
 * Stop the voice daemons and bring them back for `mode`.
 *
 * Every stop is attempted and the starts ALWAYS run, even when a stop
 * reported failure. That is the whole point: stop_service ends in
 * unmount_runtime, which returns non-zero whenever the payload mount is
 * busy, and the previous version treated that as fatal and returned before
 * starting anything. A single busy unmount therefore left agentd, sttd and
 * ttsd stopped with nothing to restart them, and the assistant stayed dead
 * until the device was rebooted. A failure to stop is a reason to report an
 * error, never a reason to skip the restart.
 */
static int voice_pipeline_restart(const char *mode, long long deadline)
{
    int failed = 0, satellite_stop_failed = 0;
    const int ha = !strcmp(mode, "home-assistant");

    if (access(LE_INIT_AGENTD,X_OK)==0 && run_init_command_until(LE_INIT_AGENTD, "stop", deadline))
        failed = 1;
    if (access(LE_INIT_STTD,X_OK)==0 && run_init_command_until(LE_INIT_STTD, "stop", deadline))
        failed = 1;
    /* Restarted in every mode: its engine follows the saved mode (a Custom
       Wyoming client versus the local model), and in Home Assistant mode it
       still speaks reminders and the announce action. In that mode a ttsd
       that will not stop or start never blocks the satellite. */
    if (access(LE_INIT_TTSD,X_OK)==0 && run_init_command_until(LE_INIT_TTSD, "stop", deadline) && !ha)
        failed = 1;
    if (access(LE_INIT_ESPHOMED, X_OK) == 0 &&
        run_init_command_until(LE_INIT_ESPHOMED, "stop", deadline))
        failed = satellite_stop_failed = 1;

    if (ha) {
        unsigned tick;
        if (access(LE_INIT_ESPHOMED, X_OK) < 0)
            return LE_NOT_SUPPORTED;
        if(failed)return LE_IO;
        if (run_init_command_until(LE_INIT_ESPHOMED, "start", deadline))
            return LE_IO;
        /* Best effort: the tts feature may be absent or disabled by policy. */
        if (access(LE_INIT_TTSD, X_OK) == 0)
            (void)run_init_command_until(LE_INIT_TTSD, "start", deadline);
        /* Up to five seconds for the satellite to report ready, never past
           the job's deadline. */
        for(tick=0;tick<50;tick++){
            long long left;
            if(esphome_satellite_ready()){
                (void)refresh_home_assistant_discovery(deadline);return LE_OK;
            }
            left=deadline-le_service_monotonic_ms();
            if(left<=0){voice_pipeline_deadline_hit=1;break;}
            {struct timespec delay={0,(long)(left<100?left:100)*1000000L};nanosleep(&delay,NULL);}
        }
        return LE_IO;
    }
    /* Never activate the local owner while HA may still own the audio path. */
    if(satellite_stop_failed)return LE_IO;
    if (run_init_command_until(LE_INIT_STTD, "start", deadline))
        failed = 1;
    if (run_init_command_until(LE_INIT_TTSD, "start", deadline))
        failed = 1;
    if (run_init_command_until(LE_INIT_AGENTD, "start", deadline))
        failed = 1;
    (void)refresh_home_assistant_discovery(deadline);
    return failed ? LE_IO : LE_OK;
}

/*
 * Start one bounded restart job without holding up the HTTP loop.
 *
 * The restart can take several seconds because the init scripts wait for
 * daemons to stop. Keep the child as a direct child so waitpid(WNOHANG) can
 * collect its result on a later request. A second request is rejected while
 * the first job is pending, and a completed failure is exposed by GET and by
 * the next failed request instead of being hidden behind a successful 200.
 */
static int apply_voice_pipeline_mode(const char *mode)
{
    int result;
    pid_t child;
    long long deadline;

    result = voice_pipeline_restart_advance(0);
    if (voice_pipeline_restart_pid > 0 || voice_pipeline_rollback_needed)
        return LE_BUSY;
    if (result != LE_OK) {
        voice_pipeline_restart_result = LE_OK;
        return result;
    }
    if (!strcmp(mode, "home-assistant") &&
        access(LE_INIT_ESPHOMED, X_OK) < 0)
        return LE_NOT_SUPPORTED;
    if (strcmp(mode,"home-assistant") &&
        (access(LE_INIT_STTD, X_OK) < 0 || access(LE_INIT_TTSD, X_OK) < 0 ||
         access(LE_INIT_AGENTD, X_OK) < 0))
        return LE_NOT_SUPPORTED;

    deadline = le_service_monotonic_ms() + voice_pipeline_restart_timeout_ms;
    child = voice_pipeline_worker_fork();
    if (child < 0)
        return LE_IO;
    if (child == 0) {
        if(voice_transition.context && voice_transition.context->config_path[0] &&
           setenv("LE_CONFIG_PATH",voice_transition.context->config_path,1))_exit(1);
        result = voice_pipeline_restart(mode, deadline);
        _exit(result == LE_OK ? 0 :
              voice_pipeline_deadline_hit ? LE_VOICE_PIPELINE_EXIT_TIMED_OUT :
              result == LE_NOT_SUPPORTED ? 2 : 1);
    }
    voice_pipeline_track(child, deadline);
    voice_pipeline_restart_result = LE_OK;
    voice_pipeline_restart_timed_out = 0;
    return LE_BUSY;
}
static int pipeline_endpoint_reachable(const struct api_context *c,
                                       const char *uri)
{
    int fd;

    if (!uri[0] || strcmp(le_backend_mode(c->backend), "linux"))
        return 0;
    fd = le_wyoming_connect(uri, 500);
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}
static void ensure_voice_pipeline_config(struct api_context *c)
{
    char saved[16384];
    char value[320];

    if (c->voice_pipeline_mode[0])
        return;
    snprintf(c->voice_pipeline_mode, sizeof(c->voice_pipeline_mode),
             "%s", "local");
    snprintf(c->stt_wyoming_model, sizeof(c->stt_wyoming_model),
             "%s", "whisper-small");
    snprintf(c->tts_wyoming_voice, sizeof(c->tts_wyoming_voice),
             "%s", "en_GB-alan-medium");
    if (!c->config_path[0] ||
        config_read(c->config_path, saved, sizeof(saved)) <= 0)
        return;
    if (json_get_string(saved, "voice_pipeline_mode",
                        value, sizeof(value)) == 1 &&
        (!strcmp(value, "local") || !strcmp(value, "custom") ||
         !strcmp(value, "home-assistant")))
        strcpy(c->voice_pipeline_mode, value);
    if (json_get_string(saved, "voice_pipeline_previous_mode",
                        value, sizeof(value)) == 1 &&
        (!strcmp(value, "local") || !strcmp(value, "custom")) &&
        strlen(value) < sizeof(c->voice_pipeline_previous_mode)) {
        strcpy(c->voice_pipeline_previous_mode, value);
        c->voice_pipeline_previous_valid = 1;
    }
    if (json_get_string(saved, "stt_wyoming_uri",
                        value, sizeof(value)) == 1 &&
        (!value[0] || le_wyoming_uri_valid(value)))
        snprintf(c->stt_wyoming_uri, sizeof(c->stt_wyoming_uri),
                 "%s", value);
    if (json_get_string(saved, "stt_wyoming_model",
                        value, sizeof(value)) == 1 &&
        valid_pipeline_token(value) &&
        strlen(value) < sizeof(c->stt_wyoming_model))
        strcpy(c->stt_wyoming_model, value);
    if (json_get_string(saved, "tts_wyoming_uri",
                        value, sizeof(value)) == 1 &&
        (!value[0] || le_wyoming_uri_valid(value)))
        snprintf(c->tts_wyoming_uri, sizeof(c->tts_wyoming_uri),
                 "%s", value);
    if (json_get_string(saved, "tts_wyoming_voice",
                        value, sizeof(value)) == 1 &&
        valid_pipeline_token(value) &&
        strlen(value) < sizeof(c->tts_wyoming_voice))
        strcpy(c->tts_wyoming_voice, value);
    {unsigned integrations=0;
     if((json_get_uint(saved,"integrations",&integrations)==1&&(integrations&1u))||
        !strcmp(c->voice_pipeline_mode,"home-assistant")){
        if(strcmp(c->voice_pipeline_mode,"home-assistant")&&!c->voice_pipeline_previous_valid){
            snprintf(c->voice_pipeline_previous_mode,sizeof(c->voice_pipeline_previous_mode),"%s",c->voice_pipeline_mode);
            c->voice_pipeline_previous_valid=1;
        }
        snprintf(c->voice_pipeline_mode,sizeof(c->voice_pipeline_mode),"home-assistant");
        c->integrations|=1u;c->privacy_local_only=0;
     }}
}
/*
 * Endpointing tunables for libreecho-sttd.  The ranges mirror the ones
 * stt_engine_wyoming.c enforces, so a value accepted here cannot be
 * silently rejected by the daemon and fall back to its own default.
 *
 * The defaults are deliberately not the daemon's: on this hardware the mic
 * path never goes truly quiet, so a low VAD floor means end-of-speech never
 * fires and every turn runs to the maximum length.  A higher floor and a
 * shorter cap keep a turn ending promptly after the speaker stops.
 *
 * End-of-speech is 1.5s rather than the daemon's 600ms because that is
 * about the length of an ordinary pause mid-sentence.  Cutting at 600ms
 * truncates anyone who pauses to think, which costs a whole retry; waiting
 * a natural beat is the cheaper error.
 */
#define LE_STT_MAX_UTTERANCE_DEFAULT 6000
#define LE_STT_END_SILENCE_DEFAULT 1000
#define LE_STT_VAD_FLOOR_DEFAULT 16
/*
 * The device has no zoneinfo database, so the timezone is a POSIX TZ string
 * such as "CST6CDT,M3.2.0,M11.1.0" rather than "America/Chicago".  It ends
 * up exported into every daemon's environment by the init script, so keep
 * it to characters that cannot do anything surprising there (timezone.h).
 */
static int timezone_valid(const char *tz){return le_timezone_valid(tz);}
/*
 * The IANA name the owner picked ("Europe/London"), kept only so the picker
 * can show it again: several names share one POSIX string. Empty is unset.
 */
static int timezone_name_valid(const char *name)
{
    size_t i;

    if (!name || strlen(name) > 63)
        return 0;
    for (i = 0; name[i]; ++i) {
        unsigned char ch = (unsigned char)name[i];

        if (!isalnum(ch) && ch != '_' && ch != '+' && ch != '-' && ch != '/')
            return 0;
    }
    return 1;
}
/* "manual": set here. "home_assistant": esphomed stores the zone Home Assistant reports (#371). */
static int timezone_source_valid(const char *source)
{
    return source && (!strcmp(source, "manual") || !strcmp(source, "home_assistant"));
}
/*
 * While the zone follows Home Assistant, esphomed writes it straight into
 * web-config.json, so the file is the authority: pick it up before the
 * value is shown or written back, never overwrite it with a stale copy.
 */
/* Set while a PUT that names a zone is being saved: that zone, not the file's, is the one to write. */
static int timezone_put_pinned;
static void timezone_sync_from_file(struct api_context *c)
{
    char saved[16384], tz[64], name[64];

    if (timezone_put_pinned || strcmp(c->timezone_source, "home_assistant") || !c->config_path[0] ||
        config_read(c->config_path, saved, sizeof(saved)) <= 0)
        return;
    if (json_get_string(saved, "timezone", tz, sizeof(tz)) == 1 && timezone_valid(tz))
        strcpy(c->timezone, tz);
    if (json_get_string(saved, "timezone_name", name, sizeof(name)) == 1 && timezone_name_valid(name))
        strcpy(c->timezone_name, name);
}
/*
 * PUT /api/v1/system/timezone: {"timezone", "name"?, "source"?}. A manual
 * zone needs "timezone"; Home Assistant mode keeps the current zone until HA
 * reports one, unless the caller supplies an interim value. "<+04>-4" style
 * names are accepted and stored as letters (timezone.h). Returns 0 with the
 * context updated, or 1 with an error response already written.
 */
static int timezone_put(struct api_context *c, const char *body, struct api_response *r)
{
    char raw[96], tz[64], name[64] = "", source[16] = "manual";
    int tz_field = json_get_string(body, "timezone", raw, sizeof(raw));
    int name_field = json_get_string(body, "name", name, sizeof(name));
    int source_field = json_get_string(body, "source", source, sizeof(source));

    if (source_field < 0 || (source_field > 0 && !timezone_source_valid(source))) {
        err(r, 400, LE_INVALID, "source must be manual or home_assistant");
        return 1;
    }
    if (name_field < 0 || (name_field > 0 && !timezone_name_valid(name))) {
        err(r, 400, LE_INVALID, "name must be an IANA time zone name such as Europe/London");
        return 1;
    }
    if (tz_field < 0 || (tz_field == 0 && strcmp(source, "home_assistant")) ||
        (tz_field > 0 && le_timezone_normalize(raw, tz, sizeof(tz)) != 0)) {
        err(r, 400, LE_INVALID, "timezone must be a POSIX TZ string such as CST6CDT,M3.2.0,M11.1.0");
        return 1;
    }
    if (tz_field > 0) {
        strcpy(c->timezone, tz);
        strcpy(c->timezone_name, name);
        timezone_put_pinned = 1; /* cleared by the caller once saved */
    } else if (name_field > 0) {
        strcpy(c->timezone_name, name);
    }
    strcpy(c->timezone_source, source);
    return 0;
}

static int stt_max_utterance_valid(int v){return v>=2000&&v<=20000;}
static int stt_end_silence_valid(int v){return v>=200&&v<=3000;}
static int stt_vad_floor_valid(int v){return v>=1&&v<=16384;}
#define LE_AUDIO_RETENTION_DEFAULT_HOURS 24
#define LE_AUDIO_RETENTION_DEFAULT_MAX_MB 64
static int audio_retention_hours_valid(int v){return v==24||v==168||v==720;}
static int audio_retention_max_mb_valid(int v){return v==16||v==64||v==256;}
static int audio_retention_mode_valid(const char *mode){return mode&&(!strcmp(mode,"none")||!strcmp(mode,"local")||!strcmp(mode,"remote"));}
static int audio_remote_url_valid(const char *url)
{
    size_t i;
    if (!url || strncmp(url,"https://",8) || !url[8] || strlen(url)>=256 ||
        strchr(url,'@') || strchr(url,'?') || strchr(url,'#'))
        return 0;
    for (i=0; url[i]; ++i)
        if (isspace((unsigned char)url[i]) || url[i]=='\\' || url[i]=='"')
            return 0;
    return 1;
}
/* The release has a configuration contract but no remote-retention worker.
 * Keep this false until an authenticated TLS upload service is shipped. */
static int remote_retention_transport_available(const struct api_context *c)
{
    (void)c;
    return 0;
}
static const char *audio_retention_state(const struct api_context *c,
                                         const char **effective,
                                         const char **error)
{
    if (!strcmp(c->privacy_audio_mode,"none")) {
        *effective="none"; *error=""; return "disabled";
    }
    if (!strcmp(c->privacy_audio_mode,"local")) {
        *effective="local"; *error=""; return "ready";
    }
    if (!c->privacy_audio_remote_url[0]) {
        *effective="none";
        *error="Remote destination is not configured";
        return "not-configured";
    }
    if (!remote_retention_transport_available(c)) {
        *effective="none";
        *error="Remote retention transport is unavailable on this release";
        return "unavailable";
    }
    *effective="remote"; *error=""; return "ready";
}

static int service_ready(const char *pidfile, const char *socket_path);
static int esphome_satellite_ready(void);
static int esphome_satellite_connected(void);

#define LE_HOME_ASSISTANT_URL_DEFAULT "http://homeassistant.local:8123"
static void volatile_zero(void *p,size_t n){volatile unsigned char *v=p;while(n--)*v++=0;}
/* Only a plain http(s) origin (optional port/path) is a usable link target;
 * anything else could inject markup or a javascript: URL into the web UI. */
static int home_assistant_url_valid(const char *u)
{
    size_t n,i;const char *host;
    if(!u)
        return 0;
    n=strlen(u);
    if(n<8||n>=200)
        return 0;
    if(!strncmp(u,"http://",7))host=u+7;else if(!strncmp(u,"https://",8))host=u+8;else return 0;
    if(!*host||*host=='/'||*host==':')return 0;
    for(i=0;i<n;i++){unsigned char ch=(unsigned char)u[i];
        if(ch<=32||ch>=127||strchr("\"'<>\\`{}|^",ch))return 0;}
    return 1;
}
static const char *home_assistant_url(const struct api_context *c)
{
    return c->home_assistant_url[0]?c->home_assistant_url:LE_HOME_ASSISTANT_URL_DEFAULT;
}
static void voice_pipeline_json(struct api_context *c,
                                struct api_response *r)
{
    char stt_uri[640], stt_model[256], tts_uri[640], tts_voice[256];
    int custom;
    int home_assistant;
    int stt_reachable;
    int tts_reachable;
    int satellite_ready;
    const char *restart_state;
    const char *restart_phase;

    restart_state = voice_pipeline_restart_state();
    restart_phase = voice_pipeline_restart_phase();
    ensure_voice_pipeline_config(c);
    custom = !strcmp(c->voice_pipeline_mode, "custom");
    home_assistant = !strcmp(c->voice_pipeline_mode, "home-assistant");
    /* The saved stt/tts endpoints belong to the custom pipeline. Probe them
       only in custom mode: in Home Assistant mode libreecho-esphomed is the
       active ESPHome server and the local daemons are stopped, so probing the
       dormant custom addresses reported unrelated custom-service health and
       added two connection waits without checking the service that actually
       serves the device. Surface the ESPHome satellite's own readiness
       instead. */
    stt_reachable = custom &&
        pipeline_endpoint_reachable(c, c->stt_wyoming_uri);
    tts_reachable = custom &&
        pipeline_endpoint_reachable(c, c->tts_wyoming_uri);
    satellite_ready = home_assistant && esphome_satellite_ready();

    json_escape(stt_uri, sizeof(stt_uri), c->stt_wyoming_uri);
    json_escape(stt_model, sizeof(stt_model), c->stt_wyoming_model);
    json_escape(tts_uri, sizeof(tts_uri), c->tts_wyoming_uri);
    json_escape(tts_voice, sizeof(tts_voice), c->tts_wyoming_voice);
    out(r, 200,
        "{\"ok\":true,\"data\":{\"mode\":\"%s\","
        "\"home_assistant\":{\"protocol\":\"esphome\",\"port\":6053,\"ready\":%s,\"connected\":%s},"
        "\"stt\":{\"engine\":\"%s\",\"wyoming_uri\":\"%s\","
        "\"model\":\"%s\",\"configured\":%s,\"reachable\":%s},"
        "\"tts\":{\"engine\":\"%s\",\"wyoming_uri\":\"%s\","
        "\"voice\":\"%s\",\"configured\":%s,\"reachable\":%s},"
        "\"wake_word\":{\"engine\":\"%s\","
        "\"processing\":\"on-device\"},"
        /* How long the device keeps listening after the wake word and how it
           decides the speaker has stopped.  Surfaced so an owner can see and
           tune them for a room with background conversation, where the VAD
           stays active and end-of-speech would otherwise never fire. */
        "\"listening\":{\"max_utterance_ms\":%d,"
        "\"end_silence_ms\":%d,\"vad_floor_rms\":%d,"
        "\"noise_suppression\":%s},"
        "\"restart\":{\"state\":\"%s\",\"phase\":\"%s\",\"error\":\"%s\"}},\"error\":null}",
        c->voice_pipeline_mode, satellite_ready ? "true" : "false",
        home_assistant && esphome_satellite_connected() ? "true" : "false",
        custom ? "wyoming" : "sherpa",
        stt_uri, stt_model, c->stt_wyoming_uri[0] ? "true" : "false",
        stt_reachable ? "true" : "false",
        custom ? "wyoming" : "sherpa", tts_uri, tts_voice,
        c->tts_wyoming_uri[0] ? "true" : "false",
        tts_reachable ? "true" : "false",
        c->wake_config.wake_engine,
        c->stt_max_utterance_ms, c->stt_end_silence_ms,
        c->stt_vad_floor_rms, c->voice_noise_suppression ? "true" : "false",
        restart_state, restart_phase, voice_pipeline_restart_error());
}
static int voice_pipeline_update(struct api_context *c, const char *json)
{
    char mode[sizeof(c->voice_pipeline_mode)];
    char stt_uri[sizeof(c->stt_wyoming_uri)];
    char stt_model[sizeof(c->stt_wyoming_model)];
    char tts_uri[sizeof(c->tts_wyoming_uri)];
    char tts_voice[sizeof(c->tts_wyoming_voice)];
    int max_utterance = c->stt_max_utterance_ms;
    int end_silence = c->stt_end_silence_ms;
    int vad_floor = c->stt_vad_floor_rms;
    int noise_suppression = c->voice_noise_suppression;

    ensure_voice_pipeline_config(c);
    snprintf(mode, sizeof(mode), "%s", c->voice_pipeline_mode);
    snprintf(stt_uri, sizeof(stt_uri), "%s", c->stt_wyoming_uri);
    snprintf(stt_model, sizeof(stt_model), "%s", c->stt_wyoming_model);
    snprintf(tts_uri, sizeof(tts_uri), "%s", c->tts_wyoming_uri);
    snprintf(tts_voice, sizeof(tts_voice), "%s", c->tts_wyoming_voice);
    if (json_get_string(json, "mode", mode, sizeof(mode)) < 0 ||
        json_get_string(json, "stt_wyoming_uri",
                        stt_uri, sizeof(stt_uri)) < 0 ||
        json_get_string(json, "stt_model",
                        stt_model, sizeof(stt_model)) < 0 ||
        json_get_string(json, "tts_wyoming_uri",
                        tts_uri, sizeof(tts_uri)) < 0 ||
        json_get_string(json, "tts_voice",
                        tts_voice, sizeof(tts_voice)) < 0)
        return LE_INVALID;
    /*
     * Endpointing was readable but not writable, so the only way to change
     * it was to rebuild the image -- and because persist_configuration()
     * rewrites the file from this model, any value hand-edited into
     * web-config.json was dropped on the next save.  Carry the three
     * settings in the model so a PUT sticks across a reboot.
     */
    {
        int value;
        int field;

        field = json_get_int(json, "max_utterance_ms", &value);
        if (field < 0)
            return LE_INVALID;
        if (field == 1) {
            if (!stt_max_utterance_valid(value))
                return LE_INVALID;
            max_utterance = value;
        }
        field = json_get_int(json, "end_silence_ms", &value);
        if (field < 0)
            return LE_INVALID;
        if (field == 1) {
            if (!stt_end_silence_valid(value))
                return LE_INVALID;
            end_silence = value;
        }
        field = json_get_int(json, "vad_floor_rms", &value);
        if (field < 0)
            return LE_INVALID;
        if (field == 1) {
            if (!stt_vad_floor_valid(value))
                return LE_INVALID;
            vad_floor = value;
        }
        /* Noise suppression on the assistant audio (#401). A boolean only:
         * a non-boolean or repeated key is rejected rather than read as
         * off. */
        field = json_get_top_level_bool(json, strlen(json),
                                        "noise_suppression", &value);
        if (field < 0)
            return LE_INVALID;
        if (field == 1)
            noise_suppression = value ? 1 : 0;
    }
    if (strcmp(mode, "local") && strcmp(mode, "custom") &&
        strcmp(mode, "home-assistant"))
        return LE_INVALID;
    if (!valid_pipeline_token(stt_model) ||
        !valid_pipeline_token(tts_voice))
        return LE_INVALID;
    if (!strcmp(mode, "custom") &&
        (!le_wyoming_uri_valid(stt_uri) ||
         !le_wyoming_uri_valid(tts_uri)))
        return LE_INVALID;
    c->stt_max_utterance_ms = max_utterance;
    c->stt_end_silence_ms = end_silence;
    c->stt_vad_floor_rms = vad_floor;
    c->voice_noise_suppression = noise_suppression;
    snprintf(c->voice_pipeline_mode, sizeof(c->voice_pipeline_mode),
             "%s", mode);
    /* The selected mode and the Home Assistant integration bit are two signals
     * for the same ESPHome daemon: this route starts or stops it, and the
     * shared mDNS supervisor advertises the mDNS service from the integration
     * bit. Keep them in step, so a pipeline switch that stops the daemon can
     * never leave a stale ESPHome advertisement pointing at a closed port. */
    if (!strcmp(mode, "home-assistant"))
        c->integrations |= 1u;
    else
        c->integrations &= ~1u;
    snprintf(c->stt_wyoming_uri, sizeof(c->stt_wyoming_uri),
             "%s", stt_uri);
    snprintf(c->stt_wyoming_model, sizeof(c->stt_wyoming_model),
             "%s", stt_model);
    snprintf(c->tts_wyoming_uri, sizeof(c->tts_wyoming_uri),
             "%s", tts_uri);
    snprintf(c->tts_wyoming_voice, sizeof(c->tts_wyoming_voice),
             "%s", tts_voice);
    if (!strcmp(mode, "custom"))
        c->privacy_local_only = 0;
    else if (!strcmp(mode, "home-assistant"))
        c->privacy_local_only = 0;
    return LE_OK;
}
int api_valid_hostname(const char*s){size_t i,n;if(!s)return 0;n=strlen(s);if(!n||n>63||s[0]=='-'||s[n-1]=='-')return 0;for(i=0;i<n;i++)if(!isalnum((unsigned char)s[i])&&s[i]!='-')return 0;return 1;}
/* Legacy contract text retained for older host checks: security must be open or wpa2. */
int api_valid_wifi_security(const char*s){return s&&(!strcmp(s,"open")||!strcmp(s,"wpa2"));}
static int hex_digit(unsigned char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;if(c>='A'&&c<='F')return c-'A'+10;return -1;}
static int query_component_decode(char*outbuf,size_t out_size,const char*value,size_t value_len){size_t i=0,o=0;if(!outbuf||!out_size||!value)return -1;while(i<value_len){unsigned char c=(unsigned char)value[i++];if(c=='%'){int hi,lo;if(i+1>=value_len||(hi=hex_digit((unsigned char)value[i]))<0||(lo=hex_digit((unsigned char)value[i+1]))<0)return -1;c=(unsigned char)((hi<<4)|lo);i+=2;if(!c)return -1;}else if(c=='+')c=' ';if(o+1>=out_size)return -1;outbuf[o++]=(char)c;}outbuf[o]='\0';return 0;}
static const char *vendor_status_path(void){const char*p=getenv("LIBREECHO_VENDOR_STATUS_PATH");return p&&*p?p:"/run/libreecho/vendor-import.status";}
static const char *vendor_force_marker_path(void){const char*p=getenv("LIBREECHO_VENDOR_FORCE_MARKER");return p&&*p?p:"/data/libreecho/config/vendor-import-force-next-boot";}
static const char *wlan0_path(void){const char*p=getenv("LIBREECHO_WLAN0_PATH");return p&&*p?p:"/sys/class/net/wlan0";}
static int safe_status_key(const char*path,const char*key,char*out,size_t size){int fd;FILE*f;struct stat st;int found=0;if(!path||!key||!out||size<2)return 0;out[0]=0;fd=open(path,O_RDONLY|O_CLOEXEC
#ifdef O_NOFOLLOW
|O_NOFOLLOW
#endif
);if(fd<0)return 0;if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<0||st.st_size>2048){close(fd);return 0;}f=fdopen(fd,"r");if(!f){close(fd);return 0;}found=key_from_stream(f,key,out,size);fclose(f);return found;}
static int force_marker_pending(void){struct stat st;return !lstat(vendor_force_marker_path(),&st)&&S_ISREG(st.st_mode)&&!S_ISLNK(st.st_mode);}
static int write_force_marker(void){static const char payload[]="force-unverified-owner-local-import-v1\n";const char*path=vendor_force_marker_path();char parent[512],tmp[512];const char*slash;struct stat st;int fd;ssize_t written;if(!path||strlen(path)>=450)return LE_INVALID;slash=strrchr(path,'/');if(!slash||slash==path)return LE_INVALID;memcpy(parent,path,(size_t)(slash-path));parent[slash-path]=0;if(lstat(parent,&st)||!S_ISDIR(st.st_mode)||S_ISLNK(st.st_mode))return LE_IO;if(!lstat(path,&st)&&(!S_ISREG(st.st_mode)||S_ISLNK(st.st_mode)))return LE_IO;snprintf(tmp,sizeof(tmp),"%s.tmp.%ld",path,(long)getpid());fd=open(tmp,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC
#ifdef O_NOFOLLOW
|O_NOFOLLOW
#endif
,0600);if(fd<0)return LE_IO;written=write(fd,payload,sizeof(payload)-1);if(written!=(ssize_t)(sizeof(payload)-1)||fsync(fd)){close(fd);unlink(tmp);return LE_IO;}if(close(fd)){unlink(tmp);return LE_IO;}if(chmod(tmp,0600)||rename(tmp,path)){unlink(tmp);return LE_IO;}return LE_OK;}
static int setup_marker_path(char*out,size_t size,const char*config_path){int n;if(!out||!size||!config_path||!config_path[0])return LE_IO;n=snprintf(out,size,"%s.setup-complete",config_path);return n<0||(size_t)n>=size?LE_IO:LE_OK;}
int api_write_setup_marker(const struct api_context*c,int present){char path[512];if(setup_marker_path(path,sizeof(path),c?c->config_path:NULL))return LE_IO;if(!present)return unlink(path)&&errno!=ENOENT?LE_IO:LE_OK;return config_write_atomic(path,"schema=1\n",sizeof("schema=1\n")-1)?LE_IO:LE_OK;}
static void wake_config_refresh(struct api_context*c){char saved[16384];struct le_wake_config next;config_wake_defaults(&next);if(c->config_path[0]&&config_read(c->config_path,saved,sizeof saved)>0&&!config_wake_parse(saved,"wake_sensitivity",&next)){c->wake_config=next;c->configured_wake_sensitivity=config_wake_sensitivity(&next);}else if(!c->wake_config.wake_engine[0])config_wake_defaults(&c->wake_config);}
static int wake_word_compatible(const char*j,const char*word,const struct le_wake_config*cfg)
{
    char engine[32];
    /* Legacy setup accepts an owner-staged phrase even with the adapter offline. */
    return !strcmp(word,"Alexa")||!strcmp(word,"alexa")||
        (!strcmp(cfg->wake_engine,"executorch")&&json_get_string_top_level(j,"wake_engine",engine,sizeof(engine))==0);
}
int api_apply_wake_configuration(struct api_context*c,const char*j,const char*active_key)
{
    struct le_wake_config next,old;wake_config_refresh(c);next=old=c->wake_config;
    char word[LE_TEXT];int rc,word_field;
    if(config_wake_parse(j,active_key,&next))return LE_INVALID;
    if(json_duplicate_key(j,strlen(j),"wake_word"))return LE_INVALID;
    word_field=json_get_string_top_level(j,"wake_word",word,sizeof(word));
    if(word_field<0||(word_field>0&&!wake_word_compatible(j,word,&next)))return LE_INVALID;
    if(strcmp(next.wake_engine,old.wake_engine)){
        rc=le_set_wake_engine(c->backend,next.wake_engine);
        if(rc)return rc;
    }
    if(word_field>0&&(rc=le_set_wake_word(c->backend,word)))goto rollback;
    rc=le_set_wake_word_sensitivity(c->backend,config_wake_sensitivity(&next));
    if(rc)goto rollback;
    c->wake_config=next;c->wake_config_dirty=1;
    snprintf(c->configured_wake_word,sizeof(c->configured_wake_word),"Alexa");
    c->configured_wake_sensitivity=config_wake_sensitivity(&next);c->configured_wake_valid=1;
    return LE_OK;
rollback:
    if(strcmp(next.wake_engine,old.wake_engine))(void)le_set_wake_engine(c->backend,old.wake_engine);
    (void)le_set_wake_word_sensitivity(c->backend,config_wake_sensitivity(&old));
    return rc;
}
static void setup_json(struct api_context*c,struct api_response*r){wake_config_refresh(c);struct le_audio_state a={0},next_audio;struct le_network_state n={0},next_network;struct le_wake_word_state w={0},next_wake;char host[128],wake[128],ssid[LE_TEXT*2],ip[96],state[48],vendor_state[48]="unavailable",verification[48]="none",layout[64]="none",vendor_error[96]="status-unavailable";char evendor_state[96],everification[96],elayout[128],evendor_error[192];int is_linux=!strcmp(le_backend_mode(c->backend),"linux"),wlan_registered=is_linux&&!access(wlan0_path(),F_OK);a.volume=35;w.enabled=1;w.sensitivity=50;snprintf(w.wake_word,sizeof(w.wake_word),"Alexa");snprintf(n.hostname,sizeof(n.hostname),"libreecho");snprintf(n.state,sizeof(n.state),"unavailable");if(!le_get_audio_state(c->backend,&next_audio))a=next_audio;if(!le_get_network_state(c->backend,&next_network))n=next_network;if(!le_get_wake_word_state(c->backend,&next_wake))w=next_wake;if(is_linux){if(!safe_status_key(vendor_status_path(),"state",vendor_state,sizeof(vendor_state)))snprintf(vendor_state,sizeof(vendor_state),"unavailable");if(!safe_status_key(vendor_status_path(),"verification",verification,sizeof(verification)))snprintf(verification,sizeof(verification),"none");if(!safe_status_key(vendor_status_path(),"source_layout",layout,sizeof(layout)))snprintf(layout,sizeof(layout),"none");if(!safe_status_key(vendor_status_path(),"error",vendor_error,sizeof(vendor_error)))snprintf(vendor_error,sizeof(vendor_error),"status-unavailable");}else{snprintf(vendor_state,sizeof(vendor_state),"not-applicable");snprintf(verification,sizeof(verification),"not-applicable");snprintf(vendor_error,sizeof(vendor_error),"none");wlan_registered=1;}json_escape(host,sizeof(host),n.hostname);json_escape(wake,sizeof(wake),w.wake_word);json_escape(ssid,sizeof(ssid),n.ssid);json_escape(ip,sizeof(ip),n.ip);json_escape(state,sizeof(state),n.state);json_escape(evendor_state,sizeof(evendor_state),vendor_state);json_escape(everification,sizeof(everification),verification);json_escape(elayout,sizeof(elayout),layout);json_escape(evendor_error,sizeof(evendor_error),vendor_error);out(r,200,"{\"ok\":true,\"data\":{\"completed\":%s,\"mode\":\"first-boot-ap\",\"backend\":\"%s\",\"hostname\":\"%s\",\"volume\":%d,\"wake_word\":\"%s\",\"wake_engine\":\"%s\",\"wake_sensitivity\":%d,\"local_only\":%s,\"diagnostic_telemetry\":%s,\"network_state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"password_stored\":false,\"vendor_firmware\":{\"state\":\"%s\",\"verification\":\"%s\",\"source_layout\":\"%s\",\"error\":\"%s\",\"force_next_boot\":%s},\"wlan0_registered\":%s},\"error\":null}",c->setup_completed?"true":"false",le_backend_mode(c->backend),host,a.volume,wake,c->wake_config.wake_engine,config_wake_sensitivity(&c->wake_config),c->privacy_local_only?"true":"false",c->privacy_telemetry?"true":"false",state,ssid,ip,evendor_state,everification,elayout,evendor_error,is_linux&&force_marker_pending()?"true":"false",wlan_registered?"true":"false");}
static void setup_force_next_boot(struct api_context*c,const struct api_request*q,struct api_response*r){char confirmation[64];int rc;if(strcmp(q->method,"POST")){method_not_allowed(r);return;}if(strcmp(le_backend_mode(c->backend),"linux")){err(r,501,LE_NOT_SUPPORTED,"Owner-local firmware retry is unavailable on this backend");return;}if(json_get_string(q->body,"confirm",confirmation,sizeof(confirmation))!=1||strcmp(confirmation,"force-unverified-owner-local-import")){err(r,400,LE_INVALID,"Explicit forced-import confirmation is required");return;}rc=write_force_marker();if(rc){err(r,503,rc,"The next-boot firmware retry could not be scheduled");return;}api_log(c,"warning","One-shot unverified owner-local firmware import scheduled for next boot");ok(r,"{\"force_next_boot\":true,\"reboot_required\":true,\"verification\":\"forced-unverified\"}");}
enum setup_failure_stage{SETUP_STAGE_NONE,SETUP_STAGE_HOSTNAME,SETUP_STAGE_AUDIO,SETUP_STAGE_WAKE,SETUP_STAGE_NETWORK,SETUP_STAGE_PERSIST,SETUP_STAGE_FEATURES};
/* setup failure responses use setup_failure_message(c) for the user-facing stage. */
static const char*setup_failure_message(const struct api_context*c){switch(c->setup_failure_stage){case SETUP_STAGE_HOSTNAME:return "The device hostname could not be applied";case SETUP_STAGE_AUDIO:return "The initial audio volume could not be applied";case SETUP_STAGE_WAKE:return "The wake-word setting could not be applied";case SETUP_STAGE_NETWORK:return "The Wi-Fi connection could not be completed; check the access point and try again";case SETUP_STAGE_PERSIST:return "Setup settings could not be saved";case SETUP_STAGE_FEATURES:return "Installed feature services are not ready";default:return "Initial setup could not be completed";}}
static int setup_apply(struct api_context*c,const char*j){struct le_wake_config next=c->wake_config;struct le_wifi_credentials wifi;char hostname[LE_TEXT],wake[LE_TEXT],tz_raw[96],tz[64]="",tz_name[64]="";int tz_field,tz_name_field,volume,sensitivity,local_only,telemetry,crash_reports=-1,rc;memset(&wifi,0,sizeof(wifi));c->setup_failure_stage=SETUP_STAGE_NONE;if(c->setup_completed)return LE_BUSY;if(config_wake_parse(j,"wake_sensitivity",&next))return LE_INVALID;if(json_get_string(j,"hostname",hostname,sizeof(hostname))<1||!api_valid_hostname(hostname)||json_get_string(j,"ssid",wifi.ssid,sizeof(wifi.ssid))<1||!wifi.ssid[0]||json_get_string(j,"security",wifi.security,sizeof(wifi.security))<1||json_get_string(j,"password",wifi.password,sizeof(wifi.password))<1||json_get_int(j,"volume",&volume)<1||volume<0||volume>100||json_get_string(j,"wake_word",wake,sizeof(wake))<1||!wake[0]||json_get_int(j,"wake_sensitivity",&sensitivity)<1||sensitivity<0||sensitivity>100||json_get_bool(j,"local_only",&local_only)<1||json_get_bool(j,"diagnostic_telemetry",&telemetry)<1){memset(wifi.password,0,sizeof(wifi.password));return LE_INVALID;}if(!wake_word_compatible(j,wake,&next)||json_duplicate_key(j,strlen(j),"wake_word")){memset(wifi.password,0,sizeof(wifi.password));return LE_INVALID;}/* crash_reports is optional for older setup clients; when present it must be a boolean. */if(json_get_bool(j,"crash_reports",&crash_reports)<0){memset(wifi.password,0,sizeof(wifi.password));return LE_INVALID;}/* timezone (POSIX) and timezone_name (IANA) are optional (#371): the wizard offers the browser's zone; older clients keep UTC. */tz_field=json_get_string(j,"timezone",tz_raw,sizeof(tz_raw));tz_name_field=json_get_string(j,"timezone_name",tz_name,sizeof(tz_name));if(tz_field<0||tz_name_field<0||(tz_field>0&&le_timezone_normalize(tz_raw,tz,sizeof(tz)))||(tz_name_field>0&&(!timezone_name_valid(tz_name)||tz_field<1))){memset(wifi.password,0,sizeof(wifi.password));return LE_INVALID;}if(strcmp(wifi.security,"open")&&strlen(wifi.password)<8){memset(wifi.password,0,sizeof(wifi.password));return LE_INVALID;}if(strcmp(wifi.security,"open")&&strcmp(wifi.security,"wpa2")){memset(wifi.password,0,sizeof(wifi.password));return LE_INVALID;}c->setup_failure_stage=SETUP_STAGE_HOSTNAME;if((rc=le_set_hostname(c->backend,hostname))){memset(wifi.password,0,sizeof(wifi.password));return rc;}c->setup_failure_stage=SETUP_STAGE_AUDIO;if((rc=le_set_volume(c->backend,volume))){memset(wifi.password,0,sizeof(wifi.password));return rc;}c->setup_failure_stage=SETUP_STAGE_WAKE;if((rc=api_apply_wake_configuration(c,j,"wake_sensitivity"))&&rc!=LE_NOT_SUPPORTED){memset(wifi.password,0,sizeof(wifi.password));return rc;}c->wake_config=next;c->wake_config_dirty=1;c->setup_failure_stage=SETUP_STAGE_NETWORK;if((rc=le_connect_wifi(c->backend,&wifi))){memset(wifi.password,0,sizeof(wifi.password));return rc;}strncpy(c->configured_wake_word,wake,sizeof(c->configured_wake_word)-1);c->configured_wake_word[sizeof(c->configured_wake_word)-1]=0;c->configured_wake_sensitivity=sensitivity;c->configured_wake_valid=1;memset(wifi.password,0,sizeof(wifi.password));c->privacy_local_only=local_only;c->privacy_telemetry=telemetry;if(crash_reports>=0)c->privacy_crash_reports=crash_reports;if(tz_field>0){strcpy(c->timezone,tz);strcpy(c->timezone_name,tz_name);strcpy(c->timezone_source,"manual");}c->integrations|=16u;c->setup_completed=1;c->setup_failure_stage=SETUP_STAGE_PERSIST;rc=persist_configuration(c);if(!rc){snprintf(c->configured_wake_word,sizeof(c->configured_wake_word),"%s",wake);c->configured_wake_sensitivity=sensitivity;c->configured_wake_valid=1;c->setup_failure_stage=SETUP_STAGE_FEATURES;rc=setup_activate_installed_features(c);}if(!rc)rc=api_write_setup_marker(c,1);if(rc)c->setup_completed=0;else c->setup_failure_stage=SETUP_STAGE_NONE;return rc;}
/*
 * Is this the real device?
 *
 * The guard below used to test /proc/idme/serial alone. This hardware exposes
 * idme through the device tree instead, at
 * /sys/firmware/devicetree/base/idme/serial/value, so that test never passed
 * and the whole persisted-settings restore was skipped on every boot -- with
 * no log line, because being skipped is a success. Nothing noticed for a long
 * time: audiod and ledd restore their own state, so volume, gain and the LED
 * ring came back anyway, and the wake sensitivity, which has no daemon-side
 * persistence, was the only visible casualty.
 *
 * Accept either location, and honour the same override backend_linux uses so
 * a test can point this at a fixture.
 */
static int device_idme_present(void)
{
    const char *override = getenv("LIBREECHO_IDME_SERIAL_PATH");

    if (override && override[0])
        return access(override, R_OK) == 0;
    return access("/proc/idme/serial", R_OK) == 0 ||
           access("/sys/firmware/devicetree/base/idme/serial/value",
                  R_OK) == 0;
}

/*
 * Re-apply the saved settings to the hardware daemons at startup.
 *
 * `unrestored`, when given, is filled with the names of the settings that did
 * not take, so the caller can say which ones rather than "one or more".
 */
int api_apply_persisted_configuration(struct api_context *c, char *unrestored,
                                      size_t unrestored_size)
{
    char saved[16384], text[LE_TEXT];
    int value, red, green, blue, brightness;
    int hostname_persisted = 0;
    int rc, failed = 0;
    size_t used = 0;

    if (unrestored && unrestored_size)
        unrestored[0] = '\0';

    if (!c || !c->backend || strcmp(le_backend_mode(c->backend), "linux") ||
        geteuid() != 0 || !device_idme_present() ||
        !c->config_path[0] ||
        config_read(c->config_path, saved, sizeof(saved)) <= 0)
        return LE_OK;

/*
 * LE_NOT_SUPPORTED used to count as success here, which quietly threw away
 * every setting whose daemon had not finished starting: adapter_command maps
 * a missing or refused socket onto LE_NOT_SUPPORTED, so at boot the wake word
 * and its sensitivity were dropped, the caller's retry loop saw success and
 * stopped after one pass, and nothing was logged. The saved value survived in
 * the file and was never applied, so every reboot came back on the daemon
 * default.
 *
 * This function only runs against the linux backend on real hardware, where
 * the image ships all of these daemons -- LE_NOT_SUPPORTED here means "not up
 * yet", not "this device cannot do that" -- so treat it as retryable. Record
 * the name either way, so a setting that never applies is diagnosable.
 */
#define APPLY_CONFIG(name, call) do { \
    rc = (call); \
    if (rc != LE_OK) { \
        failed = 1; \
        if (unrestored && unrestored_size && used + 2 < unrestored_size) { \
            int n = snprintf(unrestored + used, unrestored_size - used, \
                             "%s%s", used ? ", " : "", (name)); \
            if (n > 0 && (size_t)n < unrestored_size - used) \
                used += (size_t)n; \
        } \
    } \
} while (0)

    if (json_get_int(saved, "volume", &value) > 0 &&
        value >= 0 && value <= 100)
        APPLY_CONFIG("volume",
                 le_set_volume(c->backend, value));
    if (json_get_int(saved, "microphone_gain", &value) > 0 &&
        value >= 0 && value <= 100)
        APPLY_CONFIG("microphone gain",
                 le_set_microphone_gain(c->backend, value));
    {
        char mix[16];

        if (json_get_string(saved, "microphone_mix", mix, sizeof(mix)) > 0)
            APPLY_CONFIG("microphone mix",
                         le_set_microphone_mix(c->backend, mix));
    }
    if (json_get_int(saved, "microphone_lane", &value) > 0 &&
        value >= -1 && value <= 6)
        APPLY_CONFIG("microphone lane",
                 le_set_microphone_lane(c->backend, value));
    if (json_get_bool(saved, "microphone_muted", &value) > 0)
        APPLY_CONFIG("microphone mute",
                 le_set_microphone_muted(c->backend, value));
    if (json_get_int(saved, "led_r", &red) > 0 &&
        json_get_int(saved, "led_g", &green) > 0 &&
        json_get_int(saved, "led_b", &blue) > 0 &&
        red >= 0 && red <= 255 && green >= 0 && green <= 255 &&
        blue >= 0 && blue <= 255)
        APPLY_CONFIG("LED colour",
                 le_set_led_colour(c->backend, (uint8_t)red,
                                      (uint8_t)green, (uint8_t)blue));
    if (json_get_int(saved, "led_brightness", &brightness) > 0 &&
        brightness >= 0 && brightness <= 100)
        APPLY_CONFIG("LED brightness",
                 le_set_led_brightness(c->backend, brightness));
    if (json_get_bool(saved, "led_visualizer_enabled", &value) > 0)
        APPLY_CONFIG("LED visualizer",
                 le_set_led_visualizer_enabled(c->backend, value));
    APPLY_CONFIG("wake engine",le_set_wake_engine(c->backend,c->wake_config.wake_engine));
    if (json_get_string(saved, "wake_word", text, sizeof(text)) > 0 &&
        text[0])
        APPLY_CONFIG("wake word",
                 le_set_wake_word(c->backend, text));
    if (json_get_int(saved, "wake_sensitivity", &value) > 0 &&
        value >= 0 && value <= 100)
        APPLY_CONFIG("wake sensitivity",
                 le_set_wake_word_sensitivity(c->backend, config_wake_sensitivity(&c->wake_config)));
    if (json_get_bool(saved, "do_not_disturb", &value) > 0)
        APPLY_CONFIG("do not disturb",
                 le_set_do_not_disturb(c->backend, value));
    if (json_get_bool(saved, "hostname_persisted",
                      &hostname_persisted) > 0 &&
        hostname_persisted &&
        json_get_string(saved, "hostname", text, sizeof(text)) > 0 &&
        api_valid_hostname(text))
        APPLY_CONFIG("hostname",
                 le_set_hostname(c->backend, text));

#undef APPLY_CONFIG
    return failed ? LE_IO : LE_OK;
}
/* No full-cycle restart measurement exists. system_json reports the legacy
 * boot_estimate_seconds field as null, never daemon-start uptime or a guess. */
/* Appearance (#188): two small enums, so anything else is rejected rather than coerced. color_mode starts empty (not chosen on the device), so a browser keeps its own light/dark choice until the owner picks one here. PUT accepts an empty color_mode as "unset" (so a client can save back what GET returned), matching configuration import. */
static int ui_theme_valid(const char*v){return v&&(!strcmp(v,"classic")||!strcmp(v,"setup"));}
static int color_mode_valid(const char*v){return v&&(!strcmp(v,"dark")||!strcmp(v,"light"));}
static int member_is(const struct json_member*m,const char*name){return m->name_len==strlen(name)&&!memcmp(m->name,name,m->name_len);}
/* A room is owner-set free text that is spoken into the assistant prompt and sent to Home Assistant, so it stays small and
   single-line: at most 48 bytes, no control characters, quotes or backslashes. Over-length or unsafe input is rejected, never trimmed. */
static int room_valid(const char*room){size_t i;if(!room||strlen(room)>48)return 0;for(i=0;room[i];i++){unsigned char ch=(unsigned char)room[i];if(ch<0x20||ch==0x7f||ch=='"'||ch=='\\')return 0;}return 1;}
int api_init(struct api_context*c,struct le_backend*b,int dev,int insecure,const char*token,const char*origin,const char*csrf,const char*config_path,const char*users_path){char saved[16384];int v;memset(c,0,sizeof(*c));config_wake_defaults(&c->wake_config);strcpy(c->ui_theme,"classic");le_api_target_radio_defaults(c);c->buttond_status_path="/run/libreecho/buttond-status";c->backend=b;c->dev_controls=dev;c->allow_insecure_lan=insecure;c->privacy_local_only=1;c->privacy_audio_retention=0;c->privacy_audio_retention_hours=LE_AUDIO_RETENTION_DEFAULT_HOURS;c->privacy_audio_max_mb=LE_AUDIO_RETENTION_DEFAULT_MAX_MB;strcpy(c->privacy_audio_mode,"none");c->privacy_audio_remote_url[0]=0;c->privacy_log_hours=24;c->privacy_active_ping=1;c->integrations=4u;c->stt_max_utterance_ms=LE_STT_MAX_UTTERANCE_DEFAULT;c->stt_end_silence_ms=LE_STT_END_SILENCE_DEFAULT;c->stt_vad_floor_rms=LE_STT_VAD_FLOOR_DEFAULT;strcpy(c->timezone,"UTC");strcpy(c->timezone_source,"manual");c->net_ssh=1;c->discoverable=1;c->discovery_fd=-1;c->button_tones=1;strcpy(c->button_action,"sound");strcpy(c->button_action_long,"same");strcpy(c->button_action_sounds,"action-1,action-2,action-3");c->button_action_brightness=70;c->button_mute_brightness=60;strcpy(c->button_short,"Start listening");strcpy(c->button_long,"Open pairing mode");if(token)strncpy(c->auth_token,token,sizeof(c->auth_token)-1);if(origin)strncpy(c->allowed_origin,origin,sizeof(c->allowed_origin)-1);if(!csrf||strlen(csrf)!=64)return -1;strncpy(c->csrf_token,csrf,sizeof(c->csrf_token)-1);if(config_path)strncpy(c->config_path,config_path,sizeof(c->config_path)-1);if(users_path){if(strlen(users_path)+strlen(".sessions")>=sizeof(c->sessions_path))return -1;strncpy(c->users_path,users_path,sizeof(c->users_path)-1);snprintf(c->sessions_path,sizeof(c->sessions_path),"%s.sessions",c->users_path);}if(c->users_path[0]&&!access(c->users_path,F_OK)&&le_auth_load(&c->auth,c->users_path)!=0){fprintf(stderr,"Unable to load LibreEcho users file: %s\n",c->users_path);return -1;}if(c->config_path[0]&&config_read(c->config_path,saved,sizeof(saved))>0){if(config_wake_parse(saved,"wake_sensitivity",&c->wake_config))return -1;if(json_get_string(saved,"wake_word",c->configured_wake_word,sizeof(c->configured_wake_word))>0&&json_get_int(saved,"wake_sensitivity",&c->configured_wake_sensitivity)>0&&c->configured_wake_sensitivity>=0&&c->configured_wake_sensitivity<=100)c->configured_wake_valid=1;le_api_target_radio_load(c,saved);json_get_bool(saved,"privacy_local_only",&c->privacy_local_only);json_get_bool(saved,"privacy_audio_retention",&c->privacy_audio_retention);{char mode[16],url[256];int mode_rc=json_get_string(saved,"privacy_audio_mode",mode,sizeof(mode));if(mode_rc==1&&audio_retention_mode_valid(mode))strcpy(c->privacy_audio_mode,mode);else if(c->privacy_audio_retention)strcpy(c->privacy_audio_mode,"local");if(json_get_int(saved,"privacy_audio_retention_hours",&v)>0&&audio_retention_hours_valid(v))c->privacy_audio_retention_hours=v;if(json_get_int(saved,"privacy_audio_max_mb",&v)>0&&audio_retention_max_mb_valid(v))c->privacy_audio_max_mb=v;if(json_get_string(saved,"privacy_audio_remote_url",url,sizeof(url))==1&&audio_remote_url_valid(url))strcpy(c->privacy_audio_remote_url,url);{char ha_url[200];if(json_get_string(saved,"home_assistant_url",ha_url,sizeof(ha_url))==1&&home_assistant_url_valid(ha_url))strcpy(c->home_assistant_url,ha_url);}{char v[16];if(json_get_string(saved,"ui_theme",v,sizeof(v))==1&&ui_theme_valid(v))strcpy(c->ui_theme,v);if(json_get_string(saved,"color_mode",v,sizeof(v))==1&&color_mode_valid(v))strcpy(c->color_mode,v);}{char room[64];if(json_get_string(saved,"room",room,sizeof(room))==1&&room_valid(room))strcpy(c->room,room);}json_get_bool(saved,"news_enabled",&c->news_enabled);c->news_enabled=c->news_enabled?1:0;json_get_bool(saved,"do_not_disturb",&c->do_not_disturb);c->do_not_disturb=c->do_not_disturb?1:0;c->privacy_audio_retention=strcmp(c->privacy_audio_mode,"none")!=0;}json_get_bool(saved,"privacy_telemetry",&c->privacy_telemetry);json_get_bool(saved,"privacy_crash_reports",&c->privacy_crash_reports);json_get_bool(saved,"privacy_active_ping",&c->privacy_active_ping);if(json_get_int(saved,"privacy_log_hours",&v)>0)c->privacy_log_hours=v;if(json_get_int(saved,"stt_max_utterance_ms",&v)>0&&stt_max_utterance_valid(v))c->stt_max_utterance_ms=v;if(json_get_int(saved,"stt_end_silence_ms",&v)>0&&stt_end_silence_valid(v))c->stt_end_silence_ms=v;if(json_get_int(saved,"stt_vad_floor_rms",&v)>0&&stt_vad_floor_valid(v))c->stt_vad_floor_rms=v;if(json_get_bool(saved,"voice_noise_suppression",&v)>0)c->voice_noise_suppression=v?1:0;{char tzbuf[64];if(json_get_string(saved,"timezone",tzbuf,sizeof(tzbuf))>0&&timezone_valid(tzbuf))strcpy(c->timezone,tzbuf);if(json_get_string(saved,"timezone_name",tzbuf,sizeof(tzbuf))==1&&timezone_name_valid(tzbuf))strcpy(c->timezone_name,tzbuf);if(json_get_string(saved,"timezone_source",tzbuf,sizeof(tzbuf))==1&&timezone_source_valid(tzbuf))strcpy(c->timezone_source,tzbuf);}if(json_get_int(saved,"integrations",&v)>0)c->integrations=(unsigned)v;json_get_bool(saved,"feature_simulation",&c->feature_simulation);json_get_bool(saved,"feature_https",&c->feature_https);json_get_bool(saved,"feature_acoustic_events",&c->feature_acoustic_events);json_get_string(saved,"mac_wifi",c->mac_wifi,sizeof(c->mac_wifi));json_get_string(saved,"mac_bt",c->mac_bt,sizeof(c->mac_bt));json_get_bool(saved,"ssh",&c->net_ssh);json_get_bool(saved,"api_lan",&c->net_api_lan);json_get_bool(saved,"discoverable",&c->discoverable);c->discoverable=c->discoverable?1:0;json_get_bool(saved,"nearest_answers",&c->nearest_answers);c->nearest_answers=c->nearest_answers?1:0;json_get_string(saved,"button_short",c->button_short,sizeof(c->button_short));json_get_bool(saved,"button_tones",&c->button_tones);{char action[sizeof(c->button_action)],sounds[sizeof(c->button_action_sounds)];if(json_get_string(saved,"button_action",action,sizeof(action))==1&&button_action_valid(action))strcpy(c->button_action,action);if(json_get_string(saved,"button_action_long",action,sizeof(action))==1&&button_action_long_valid(action))strcpy(c->button_action_long,action);if(json_get_string(saved,"button_action_sounds",sounds,sizeof(sounds))==1&&button_sound_list_valid(sounds))strcpy(c->button_action_sounds,sounds);}{int v3;if(json_get_int(saved,"button_mute_brightness",&v3)>0&&v3>=0&&v3<=100)c->button_mute_brightness=v3;}{int v2;if(json_get_int(saved,"button_action_brightness",&v2)>0&&v2>=0&&v2<=100)c->button_action_brightness=v2;}json_get_string(saved,"button_long",c->button_long,sizeof(c->button_long));}/* Sessions are only kept across a restart when HTTPS is on. Persisting a
    bearer token extends the life of a credential, which is worth doing only
    when the transport carrying it is encrypted; over plain HTTP the token is
    * readable on the wire and a restart is the one thing that reliably clears
    * it. Sessions are loaded only after the HTTPS listener confirms it is active. */
 radio_load(c);event_bus_init(&c->events);api_log(c,"info","LibreEcho web daemon started");return 0;}
static enum le_log_level api_log_level(const char*level){if(level&&!strcmp(level,"error"))return LE_LOG_ERROR;if(level&&(!strcmp(level,"warning")||!strcmp(level,"warn")))return LE_LOG_WARNING;if(level&&!strcmp(level,"debug"))return LE_LOG_DEBUG;return LE_LOG_INFO;}
void api_log(struct api_context*c,const char*level,const char*message){char escaped[180],line[256];time_t t=time(0);struct timespec mono;long boot_seconds=0;if(clock_gettime(CLOCK_MONOTONIC,&mono)==0)boot_seconds=(long)mono.tv_sec;json_escape(escaped,sizeof(escaped),message);snprintf(line,sizeof(line),"{\"timestamp\":%ld,\"boot_seconds\":%ld,\"level\":\"%s\",\"message\":\"%s\"}",(long)t,boot_seconds,level,escaped);snprintf(c->logs[c->log_next%LE_MAX_LOGS],sizeof(c->logs[0]),"%s",line);c->log_next++;if(c->log_count<LE_MAX_LOGS)c->log_count++;event_bus_publish(&c->events,"log",line);le_log(api_log_level(level),"%s",message);}
static int cpu_json(const struct le_system_status*s,char*outbuf,size_t size){size_t i,used=0;int n;if(!size)return -1;n=snprintf(outbuf,size,"{\"count\":%zu,\"cores\":[",s->cpu_count);if(n<0||(size_t)n>=size)return -1;used=(size_t)n;for(i=0;i<s->cpu_count&&i<LE_MAX_CPUS;i++){n=snprintf(outbuf+used,size-used,"%s{\"id\":%zu,\"online\":%s,\"utilization_percent\":%d,\"frequency_khz\":%d}",i?",":"",i,s->cpus[i].online?"true":"false",s->cpus[i].utilization,s->cpus[i].frequency_khz);if(n<0||(size_t)n>=size-used)return -1;used+=(size_t)n;}n=snprintf(outbuf+used,size-used,"]}");return n<0||(size_t)n>=size-used?-1:(int)(used+(size_t)n);}
static void status_json(struct api_context*c,struct api_response*r){struct le_system_status s;char cpus[768],storage_percent[24],storage_used[24],storage_total[24];int rc=le_get_system_status(c->backend,&s);if(rc){err(r,503,rc,"System status is unavailable");return;}if(cpu_json(&s,cpus,sizeof(cpus))<0){err(r,503,LE_IO,"CPU status is unavailable");return;}snprintf(storage_percent,sizeof(storage_percent),s.storage_available?"%d":"null",s.storage);snprintf(storage_used,sizeof(storage_used),s.storage_available?"%d":"null",s.storage_used_mb);snprintf(storage_total,sizeof(storage_total),s.storage_total_mb>=0?"%d":"null",s.storage_total_mb);out(r,200,"{\"ok\":true,\"data\":{\"backend\":\"%s\",\"simulated\":%s,\"uptime_seconds\":%.0f,\"cpu_percent\":%d,\"cpus\":%s,\"memory_percent\":%d,\"memory_used_mb\":%d,\"memory_total_mb\":%d,\"storage_percent\":%s,\"storage_used_mb\":%s,\"storage_total_mb\":%s,\"storage_available\":%s,\"storage_state\":\"%s\",\"temperature_c\":%d,\"light_lux\":%d,\"device_state\":\"%s\"},\"error\":null}",le_backend_mode(c->backend),!strcmp(le_backend_mode(c->backend),"mock")?"true":"false",s.uptime,s.cpu,cpus,s.memory,s.memory_used_mb,s.memory_total_mb,storage_percent,storage_used,storage_total,s.storage_available?"true":"false",s.storage_state,s.temperature,s.light_lux,s.device_state);}
static void device_json(struct api_context*c,struct api_response*r){struct le_device_info d;char n[LE_TEXT*2],h[LE_TEXT*2],model[LE_TEXT*2],serial[LE_TEXT*2],os[64],kernel[128],revision[64],backend[32],fmac[48],msrc[64];int rc=le_get_device_info(c->backend,&d);if(rc){err(r,503,rc,"Device information is unavailable");return;}json_escape(n,sizeof(n),d.name);json_escape(h,sizeof(h),d.hostname);json_escape(model,sizeof(model),d.model);json_escape(serial,sizeof(serial),d.serial);json_escape(os,sizeof(os),d.os_version);json_escape(kernel,sizeof(kernel),d.kernel);json_escape(revision,sizeof(revision),d.hardware_revision);json_escape(backend,sizeof(backend),d.backend);json_escape(fmac,sizeof(fmac),d.factory_mac);json_escape(msrc,sizeof(msrc),d.mac_source);out(r,200,"{\"ok\":true,\"data\":{\"name\":\"%s\",\"hostname\":\"%s\",\"room\":\"%s\",\"model\":\"%s\",\"serial\":\"%s\",\"os_version\":\"%s\",\"kernel\":\"%s\",\"hardware_revision\":\"%s\",\"backend\":\"%s\",\"factory_mac\":\"%s\",\"mac_source\":\"%s\",\"audio\":{\"capture\":{\"rate_hz\":16000,\"raw_channels\":9,\"microphones\":7,\"transport_channels\":2,\"format\":\"pcm_s24_3le\",\"valid_bits\":16,\"beamforming\":\"12 fixed superdirective beams on mics 0, 1, 3 and 4 with SNR-based beam selection\",\"high_pass_hz\":80,\"digital_gain\":\"4.0x\",\"response\":\"flat within 0.5 dB, 200 Hz to 7 kHz\",\"noise_floor_dbfs\":-65.3,\"thd_n_percent_max\":0.2,\"clipping_from_input_amplitude\":16000},\"output\":{\"rate_hz\":48000,\"channels\":2,\"format\":\"pcm_s16_le\",\"mixer_volume_range\":\"0-175, unity at 127\",\"buses\":[\"media\",\"system\",\"announcement\",\"alarm\"]},\"streaming\":{\"decoders\":[],\"available\":[\"airplay2\",\"bluetooth-a2dp\"],\"note\":\"no compressed-audio decoder on this image; AirPlay 2 and Bluetooth A2DP provide streaming playback\"}}},\"error\":null}",n,h,c->room,model,serial,os,kernel,revision,backend,fmac,msrc);}
/*
 * Internet radio stations.
 *
 * Stored beside the other configuration as radio-stations.json. The data
 * contract tolerates unrecognised plain files under config/, so a new name
 * here does not fail the boot check, but it is also listed explicitly in
 * libreecho-data-cleanup so it is named rather than merely tolerated.
 *
 * The wire format for a write is flat and numbered rather than an array:
 * this daemon's JSON helpers read scalars by key and there is no array
 * parser, and AGENTS.md rules out adding a dependency to get one. Writing a
 * hand-rolled parser for client-supplied nested data is exactly the kind of
 * code that turns into a buffer bug, so the input stays in a shape the
 * existing length-checked helpers already handle. Reads return a proper
 * array, which is what the UI and any other client actually want.
 */
#define LE_RADIO_FILE "radio-stations.json"

static int radio_word_valid(const char *w)
{
    size_t i, n = strlen(w);

    if (!n || n >= sizeof(((struct le_radio_station *)0)->word))
        return 0;
    for (i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)w[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ' ||
              c == '-'))
            return 0;
    }
    return w[0] != ' ' && w[n - 1] != ' ';
}

static int radio_url_valid(const char *u)
{
    const char *rest, *slash, *colon;
    size_t n = strlen(u), host_len, port_len, path_len;

    if (n < 8 || n >= sizeof(((struct le_radio_station *)0)->url))
        return 0;
    if (!strncmp(u, "https://", 8)) {
        if (!LE_TLS_AVAILABLE)
            return 0;
        rest = u + 8;
    }
    else if (!strncmp(u, "http://", 7)) rest = u + 7;
    else return 0;
    slash = strchr(rest, '/');
    colon = memchr(rest, ':', slash ? (size_t)(slash - rest) : strlen(rest));
    host_len = colon ? (size_t)(colon - rest) :
               (slash ? (size_t)(slash - rest) : strlen(rest));
    port_len = colon ? (slash ? (size_t)(slash - colon - 1) : strlen(colon + 1)) : 0;
    path_len = slash ? strlen(slash) : 1;
    /* Match radiod's HOST_MAX, port buffer, and PATH_MAX_LEN limits. */
    if (!host_len || host_len >= 256 || (colon && (!port_len || port_len >= 16)) ||
        path_len >= 384)
        return 0;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)u[i] < 0x21 || (unsigned char)u[i] > 0x7e ||
            u[i] == '"' || u[i] == '\\')
            return 0;
    return 1;
}

static void radio_path(struct api_context *c, char *out, size_t size)
{
    const char *slash;

    out[0] = '\0';
    if (!c->config_path[0])
        return;
    slash = strrchr(c->config_path, '/');
    if (!slash) {
        snprintf(out, size, "%s", LE_RADIO_FILE);
        return;
    }
    if ((size_t)(slash - c->config_path) + 1 + strlen(LE_RADIO_FILE) >= size)
        return;
    snprintf(out, size, "%.*s/%s", (int)(slash - c->config_path),
             c->config_path, LE_RADIO_FILE);
}

static void radio_load(struct api_context *c)
{
    char path[512], saved[16384], key[48], text[512];
    int count = 0, value, enabled_result;
    size_t i;

    c->radio_count = 0;
    radio_path(c, path, sizeof(path));
    if (!path[0] || config_read(path, saved, sizeof(saved)) <= 0)
        return;
    if (json_get_int(saved, "station_count", &count) < 1 || count < 0)
        return;
    if (count > LE_MAX_RADIO_STATIONS)
        count = LE_MAX_RADIO_STATIONS;
    for (i = 0; i < (size_t)count; ++i) {
        struct le_radio_station *st = &c->radio[c->radio_count];

        snprintf(key, sizeof(key), "station_%zu_word", i);
        if (json_get_string(saved, key, text, sizeof(text)) < 1 ||
            !radio_word_valid(text))
            continue;
        snprintf(st->word, sizeof(st->word), "%s", text);
        snprintf(key, sizeof(key), "station_%zu_url", i);
        if (json_get_string(saved, key, text, sizeof(text)) < 1 ||
            !radio_url_valid(text))
            continue;
        snprintf(st->url, sizeof(st->url), "%s", text);
        snprintf(key, sizeof(key), "station_%zu_name", i);
        if (json_get_string(saved, key, text, sizeof(text)) < 1 || !text[0])
            snprintf(text, sizeof(text), "%s", st->word);
        snprintf(st->name, sizeof(st->name), "%s", text);
        snprintf(key, sizeof(key), "station_%zu_enabled", i);
        enabled_result = json_get_bool(saved, key, &value);
        if (enabled_result < 0)
            continue;
        st->enabled = enabled_result > 0 ? value : 1;
        ++c->radio_count;
    }
}

static int radio_save(struct api_context *c,
                      const struct le_radio_station *stations,
                      size_t station_count)
{
    char path[512], body[16384], word[80], name[160], url[1200];
    size_t i, used = 0;
    int n;

    radio_path(c, path, sizeof(path));
    if (!path[0])
        return LE_IO;
    n = snprintf(body, sizeof(body),
                 "{\n  \"schema_version\": 1,\n  \"station_count\": %zu",
                 station_count);
    if (n < 0 || (size_t)n >= sizeof(body))
        return LE_IO;
    used = (size_t)n;
    for (i = 0; i < station_count; ++i) {
        json_escape(word, sizeof(word), stations[i].word);
        json_escape(name, sizeof(name), stations[i].name);
        json_escape(url, sizeof(url), stations[i].url);
        n = snprintf(body + used, sizeof(body) - used,
                     ",\n  \"station_%zu_word\": \"%s\","
                     "\n  \"station_%zu_name\": \"%s\","
                     "\n  \"station_%zu_url\": \"%s\","
                     "\n  \"station_%zu_enabled\": %s",
                     i, word, i, name, i, url, i,
                     stations[i].enabled ? "true" : "false");
        if (n < 0 || (size_t)n >= sizeof(body) - used)
            return LE_IO;
        used += (size_t)n;
    }
    n = snprintf(body + used, sizeof(body) - used, "\n}\n");
    if (n < 0 || (size_t)n >= sizeof(body) - used)
        return LE_IO;
    used += (size_t)n;
    return config_write_atomic(path, body, used) < 0 ? LE_IO : LE_OK;
}

static void radio_json(struct api_context *c, struct api_response *r)
{
    char body[16384], word[80], name[160], url[1200];
    char playing_url[1200];
    struct le_radio_status radio;
    size_t i, used = 0;
    int n, playing, radio_available;

    /*
     * playback_supported is answered by asking the player, not by a constant.
     * radiod may be absent from an image, and a UI that promises playback the
     * device cannot do is worse than one that says so.
     */
    radio_available = le_radio_playing(c->backend, &radio) == LE_OK;
    playing = radio_available && radio.playing;
    json_escape(playing_url, sizeof(playing_url),
                radio_available ? radio.url : "");

    n = snprintf(body, sizeof(body),
                 "{\"ok\":true,\"data\":{\"max_stations\":%d,"
                 "\"playback_supported\":%s,\"playing\":%s,"
                 "\"playing_url\":\"%s\",\"stations\":[",
                 LE_MAX_RADIO_STATIONS,
                 radio_available ? "true" : "false",
                 playing ? "true" : "false", playing_url);
    if (n < 0)
        { err(r, 503, LE_IO, "Station list could not be rendered"); return; }
    used = (size_t)n;
    for (i = 0; i < c->radio_count; ++i) {
        json_escape(word, sizeof(word), c->radio[i].word);
        json_escape(name, sizeof(name), c->radio[i].name);
        json_escape(url, sizeof(url), c->radio[i].url);
        n = snprintf(body + used, sizeof(body) - used,
                     "%s{\"word\":\"%s\",\"name\":\"%s\",\"url\":\"%s\","
                     "\"enabled\":%s}", i ? "," : "", word, name, url,
                     c->radio[i].enabled ? "true" : "false");
        if (n < 0 || (size_t)n >= sizeof(body) - used)
            { err(r, 503, LE_IO, "Station list is too large"); return; }
        used += (size_t)n;
    }
    n = snprintf(body + used, sizeof(body) - used, "]},\"error\":null}");
    if (n < 0 || (size_t)n >= sizeof(body) - used)
        { err(r, 503, LE_IO, "Station list is too large"); return; }
    out(r, 200, "%s", body);
}

static int radio_apply(struct api_context *c, const char *j)
{
    struct le_radio_station staged[LE_MAX_RADIO_STATIONS];
    char key[48], text[512];
    size_t i, k, staged_count = 0;
    int count = 0, value, enabled_result, name_result;

    if (json_get_int(j, "station_count", &count) < 1 || count < 0 ||
        count > LE_MAX_RADIO_STATIONS)
        return LE_INVALID;
    memset(staged, 0, sizeof(staged));
    for (i = 0; i < (size_t)count; ++i) {
        struct le_radio_station *st = &staged[staged_count];

        snprintf(key, sizeof(key), "station_%zu_word", i);
        if (json_get_string(j, key, text, sizeof(text)) < 1 ||
            !radio_word_valid(text))
            return LE_INVALID;
        snprintf(st->word, sizeof(st->word), "%s", text);
        snprintf(key, sizeof(key), "station_%zu_url", i);
        if (json_get_string(j, key, text, sizeof(text)) < 1 ||
            !radio_url_valid(text))
            return LE_INVALID;
        snprintf(st->url, sizeof(st->url), "%s", text);
        snprintf(key, sizeof(key), "station_%zu_name", i);
        name_result = json_get_string(j, key, text, sizeof(text));
        if (name_result < 0)
            return LE_INVALID;
        if (name_result == 0 || !text[0])
            snprintf(text, sizeof(text), "%s", st->word);
        if (strlen(text) >= sizeof(st->name))
            return LE_INVALID;
        snprintf(st->name, sizeof(st->name), "%s", text);
        snprintf(key, sizeof(key), "station_%zu_enabled", i);
        enabled_result = json_get_bool(j, key, &value);
        if (enabled_result < 0)
            return LE_INVALID;
        st->enabled = enabled_result > 0 ? value : 1;
        /* The word is how a station is asked for, so it has to be unique. */
        for (k = 0; k < staged_count; ++k)
            if (!strcmp(staged[k].word, st->word))
                return LE_INVALID;
        ++staged_count;
    }
    if (radio_save(c, staged, staged_count) < 0)
        return LE_IO;
    memset(c->radio, 0, sizeof(c->radio));
    memcpy(c->radio, staged, staged_count * sizeof(staged[0]));
    c->radio_count = staged_count;
    return LE_OK;
}

/* The colour arrives from audiod. Map it onto the known set rather than
   interpolating the daemon's string straight into the response. */
static const char*noise_colour_name(const struct le_audio_state*a){if(!strcmp(a->noise_colour,"pink"))return "pink";if(!strcmp(a->noise_colour,"brown"))return "brown";return "white";}
/* Owner equaliser and speaker boost (owner_eq.h). One request shape for PUT
   /api/v1/audio ("eq" object, "boost_db"), configuration import and the
   settings copy (flat eq_preset/eq_bass/../boost_db keys). Every value is
   validated before anything is applied; bands left out keep their value. */
struct eq_request { int has_band[LE_EQ_BANDS], halves[LE_EQ_BANDS], has_preset, has_boost, boost_db; char preset[LE_EQ_PRESET_MAX]; };
static int eq_request_any(const struct eq_request*e){int i;for(i=0;i<LE_EQ_BANDS;i++)if(e->has_band[i])return 1;return e->has_preset||e->has_boost;}
/* One JSON number span as half-dB (-6..6 dB, 0.5 dB steps); 0 or -1. */
static int eq_number_span(const char*v,size_t vl,int*halves){return vl&&le_eq_parse_halves(v,vl,halves)==vl?0:-1;}
static int eq_preset_span(const char*v,size_t vl,struct eq_request*e){if(e->has_preset||json_string_span(v,vl,e->preset,sizeof(e->preset))<1||le_eq_preset_index(e->preset)<0)return -1;e->has_preset=1;return 0;}
/* boost_db: exactly the JSON integer 0, 3 or 6 (json_int_span would also take 3.5 as 3). */
static int eq_boost_span(const char*v,size_t vl,struct eq_request*e){if(e->has_boost||vl!=1||(v[0]!='0'&&v[0]!='3'&&v[0]!='6'))return -1;e->boost_db=v[0]-'0';e->has_boost=1;return 0;}
/* The "eq" object: bass, low_mid, high_mid, treble and preset, nothing else. */
static int eq_object_parse(const char*v,size_t vl,struct eq_request*e){struct json_member m[8];size_t count=0,i;int band;if(!vl||v[0]!='{'||json_object_members(v,vl,m,sizeof(m)/sizeof(m[0]),&count)<0)return -1;for(i=0;i<count;i++){if(m[i].name_len==6&&!memcmp(m[i].name,"preset",6)){if(eq_preset_span(m[i].value,m[i].value_len,e))return -1;continue;}for(band=0;band<LE_EQ_BANDS;band++){const char*name=le_eq_band_name(band);if(m[i].name_len==strlen(name)&&!memcmp(m[i].name,name,m[i].name_len))break;}if(band==LE_EQ_BANDS||e->has_band[band]||eq_number_span(m[i].value,m[i].value_len,&e->halves[band]))return -1;e->has_band[band]=1;}return 0;}
/* A flat key of the export/copy form; 1 when it was one (and valid), 0 when it is another key, -1 when invalid. */
static int eq_flat_member(const char*name,size_t name_len,const char*v,size_t vl,struct eq_request*e){static const char*const keys[LE_EQ_BANDS]={"eq_bass","eq_low_mid","eq_high_mid","eq_treble"};int band;if(name_len==9&&!memcmp(name,"eq_preset",9))return eq_preset_span(v,vl,e)?-1:1;if(name_len==8&&!memcmp(name,"boost_db",8))return eq_boost_span(v,vl,e)?-1:1;for(band=0;band<LE_EQ_BANDS;band++)if(name_len==strlen(keys[band])&&!memcmp(name,keys[band],name_len)){if(e->has_band[band]||eq_number_span(v,vl,&e->halves[band]))return -1;e->has_band[band]=1;return 1;}return 0;}
/* Apply a validated request: a named preset supplies its own values, explicit bands override them, and the name shown is canonicalised by the backend. */
static int eq_request_apply(struct api_context*c,const struct eq_request*e){int rc=LE_OK,i,halves[LE_EQ_BANDS],any_band=0;char requested[LE_EQ_PRESET_MAX];for(i=0;i<LE_EQ_BANDS;i++)any_band|=e->has_band[i];if(any_band||e->has_preset){struct le_audio_state a;int index;if((rc=le_get_audio_state(c->backend,&a)))return rc;memcpy(halves,a.eq_halves,sizeof(halves));snprintf(requested,sizeof(requested),"%s",e->has_preset?e->preset:any_band?"custom":(a.eq_preset[0]?a.eq_preset:"flat"));index=le_eq_preset_index(requested);if(e->has_preset&&index>=0&&index<LE_EQ_PRESET_COUNT)(void)le_eq_preset(index,halves);for(i=0;i<LE_EQ_BANDS;i++)if(e->has_band[i])halves[i]=e->halves[i];if((rc=le_set_owner_eq(c->backend,requested,halves)))return rc;}if(e->has_boost)rc=le_set_speaker_boost(c->backend,e->boost_db);return rc;}
/* The "eq" object of an audio state; an out-of-range state reads as flat. */
static int eq_state_json(const struct le_audio_state*a,char*out,size_t size){static const int flat[LE_EQ_BANDS]={0,0,0,0};const int*h=le_eq_valid_halves(a->eq_halves)?a->eq_halves:flat;const char*preset=le_eq_canonical_preset(a->eq_preset[0]?a->eq_preset:"flat",h);if(!preset)preset=le_eq_is_flat(h)?"flat":"custom";return le_eq_json(out,size,preset,h);}
/* Which engine speaks decides which voice setting is real: the local sherpa voice (Audio page), the Wyoming server's voice
   (Integrations page, tts_wyoming_voice) or Home Assistant's Assist pipeline. Reporting the local picker in the other two modes
   made saving it a silent no-op that still restarted ttsd (#63). */
static const char*audio_tts_engine(struct api_context*c){ensure_voice_pipeline_config(c);return !strcmp(c->voice_pipeline_mode,"custom")?"wyoming":!strcmp(c->voice_pipeline_mode,"home-assistant")?"home-assistant":"sherpa";}
static void audio_json(struct api_context*c,struct api_response*r){struct le_audio_state a;char nsrc[40],nbed[24],eq[160],wv[2*sizeof(c->tts_wyoming_voice)+8],voice[sizeof(wv)],voices[sizeof(wv)*2+96];const char*engine,*settings;int rc=le_get_audio_state(c->backend,&a);if(rc==LE_NOT_SUPPORTED){out(r,200,"{\"ok\":true,\"data\":{\"available\":false,\"unavailable\":true,\"message\":\"Audio hardware backend is not available\"},\"error\":null}");return;}if(rc){err(r,503,rc,"Audio hardware backend status is unavailable");return;}json_escape(nsrc,sizeof(nsrc),a.noise_source[0]?a.noise_source:noise_colour_name(&a));json_escape(nbed,sizeof(nbed),a.noise_bed[0]?a.noise_bed:"none");if(eq_state_json(&a,eq,sizeof(eq))<0){err(r,503,LE_IO,"Audio hardware backend status is unavailable");return;}engine=audio_tts_engine(c);if(!strcmp(engine,"wyoming")){json_escape(wv,sizeof(wv),c->tts_wyoming_voice);snprintf(voice,sizeof(voice),"%s",wv);snprintf(voices,sizeof(voices),"[{\"id\":\"%s\",\"name\":\"%s\"}]",wv,wv);settings="voice-pipeline";}else if(!strcmp(engine,"home-assistant")){voice[0]=0;snprintf(voices,sizeof(voices),"[]");settings="home-assistant";}else{snprintf(voice,sizeof(voice),"%s",a.tts_voice[0]?a.tts_voice:"southern-female");snprintf(voices,sizeof(voices),"[{\"id\":\"southern-female\",\"name\":\"Southern English — female\"},{\"id\":\"northern-male\",\"name\":\"Northern English — male\"}]");settings="audio";}out(r,200,"{\"ok\":true,\"data\":{\"volume\":%d,\"microphone_gain\":%d,\"notification_volume\":%d,\"microphone_muted\":%s,\"startup_sound\":%s,\"amplifier_on\":%s,\"output_available\":%s,\"noise\":{\"active\":%s,\"colour\":\"%s\",\"source\":\"%s\",\"bed\":\"%s\",\"level\":%d,\"tempo\":%d,\"fade_seconds\":%d,\"remaining_seconds\":%ld},\"volume_leveling\":%s,\"reply_volume\":%d,\"reply_volume_custom\":%s,\"duck_percent\":%d,\"duck_percent_custom\":%s,\"eq\":%s,\"boost_db\":%d,\"microphone_mix\":\"%s\",\"microphone_lane\":%d,\"tts_engine\":\"%s\",\"tts_voice_settings\":\"%s\",\"tts_voice\":\"%s\",\"tts_voices\":%s},\"error\":null}",a.volume,a.microphone_gain,a.notification_volume,a.muted?"true":"false",a.startup_sound?"true":"false",a.amplifier_on?"true":"false",a.output_available?"true":"false",a.noise_active?"true":"false",noise_colour_name(&a),nsrc,nbed,a.noise_level,a.noise_tempo,a.noise_fade_seconds,a.noise_remaining_seconds,a.volume_leveling?"true":"false",a.reply_volume_custom?a.reply_volume:a.volume,a.reply_volume_custom?"true":"false",a.duck_percent,a.duck_percent_custom?"true":"false",eq,le_boost_valid(a.boost_db)?a.boost_db:0,a.microphone_mix[0]?a.microphone_mix:"beamformer",a.microphone_lane,engine,settings,voice,voices);}
/*
 * Internet radio is folded into the playback answer here rather than in the
 * backend, because the station's display name comes from the configured list
 * and only this layer has it. radiod's own icy-name is the fallback; when the
 * stream sent neither a name nor a StreamTitle there is nothing to show and
 * nothing is invented.
 */
static int playback_radio(struct api_context*c,struct le_playback_state*p,char*station,size_t station_size){struct le_radio_status radio;size_t i;station[0]='\0';if(le_radio_playing(c->backend,&radio)!=LE_OK||!radio.playing)return 0;for(i=0;i<c->radio_count;i++)if(!strcmp(c->radio[i].url,radio.url)){snprintf(station,station_size,"%s",c->radio[i].name);snprintf(c->radio_last_word,sizeof(c->radio_last_word),"%s",c->radio[i].word);break;}if(!station[0])snprintf(station,station_size,"%s",radio.station);snprintf(p->source,sizeof(p->source),"radio");snprintf(p->title,sizeof(p->title),"%s",radio.title);p->artist[0]='\0';p->album[0]='\0';p->metadata_available=p->title[0]!='\0'||station[0]!='\0';
 /* radiod writes straight onto the media bus, so it playing is a fact even
    when the audio engine's status file is missing or stale. */
 if(!strcmp(p->state,"idle")){snprintf(p->state,sizeof(p->state),"playing");p->media_active=1;}
 return 1;}
/*
 * What the transport control can actually do, per source, so a client can
 * disable a button with a reason instead of offering one that fails.
 *
 * Radio is the only source this device drives: radiod can be told to stop, and
 * starting again is a fresh connection that rejoins the broadcast where it is
 * now -- there is no buffered position to resume from, so no pause is offered.
 * AirPlay and Bluetooth are the other way round. The phone is the controller
 * and this device is the speaker: airplayd exposes status and an enable switch
 * only, and the Bluetooth stack here is an AVRCP *target*, which answers
 * transport commands and cannot send them. Neither can be paused from here.
 */
/* audiod owns sleep-source liveness. Rebuild labels on every answer, never
   from the selected-but-stopped colour. Named integrations and real metadata
   win over noise if multiple producers share the media bus. */
static void playback_noise(struct api_context*c,struct le_playback_state*p){struct le_audio_state a;const char*source,*title;if((strcmp(p->state,"idle")&&strcmp(p->state,"playing"))||(p->source[0]&&strcmp(p->source,"media"))||p->metadata_available||p->title[0]||p->artist[0]||p->album[0])return;if(le_get_audio_state(c->backend,&a)!=LE_OK||!a.noise_active)return;source=a.noise_source[0]?a.noise_source:a.noise_colour;if(!strcmp(source,"white"))title="White Noise";else if(!strcmp(source,"pink"))title="Pink Noise";else if(!strcmp(source,"brown"))title="Brown Noise";else if(!strcmp(source,"heartbeat"))title="Heartbeat";else return;snprintf(p->state,sizeof(p->state),"playing");snprintf(p->source,sizeof(p->source),"noise");snprintf(p->title,sizeof(p->title),"%s",title);p->media_active=1;p->metadata_available=1;}
static int transport_station(struct api_context*c){size_t i;if(!c->radio_last_word[0])return -1;for(i=0;i<c->radio_count;i++)if(!strcmp(c->radio[i].word,c->radio_last_word))return c->radio[i].enabled?(int)i:-1;return -1;}
static void transport_json(struct api_context*c,const struct le_playback_state*p,int radio_playing,char*out_buf,size_t size){const char*reason;int can_play=0,can_stop=0;if(radio_playing){can_stop=1;reason="A live radio stream can be stopped but not paused; starting it again rejoins the broadcast where it is now.";}else if(!strcmp(p->source,"noise")){reason="Sleep audio is controlled from the Audio page; use its Stop control.";}else if(!strcmp(p->source,"airplay2")){reason="AirPlay playback is controlled from the device that started it; LibreEcho is the speaker.";}else if(!strcmp(p->source,"bluetooth")){reason="Bluetooth playback is controlled from the connected device; LibreEcho is an AVRCP target and cannot send transport commands.";}else if(transport_station(c)>=0){can_play=1;reason="Internet radio is the only source LibreEcho starts and stops; a live stream cannot be paused.";}else{reason="Nothing here can be started: internet radio is the only source LibreEcho controls, and no station has been started in this session.";}snprintf(out_buf,size,"{\"play\":%s,\"pause\":false,\"stop\":%s,\"reason\":\"%s\"}",can_play?"true":"false",can_stop?"true":"false",reason);}
static void playback_json(struct api_context*c,struct api_response*r){struct le_playback_state p;char state[48],source[80],title[LE_MEDIA_TEXT*2+2],artist[LE_MEDIA_TEXT*2+2],album[LE_MEDIA_TEXT*2+2],station[LE_MEDIA_TEXT*2+2],source_json[96],title_json[LE_MEDIA_TEXT*2+8],artist_json[LE_MEDIA_TEXT*2+8],album_json[LE_MEDIA_TEXT*2+8],station_json[LE_MEDIA_TEXT*2+8],transport[512];char station_raw[LE_MEDIA_TEXT+1];int rc=le_get_playback_state(c->backend,&p),radio_playing;if(rc){err(r,503,rc,"Playback status is unavailable");return;}radio_playing=playback_radio(c,&p,station_raw,sizeof(station_raw));if(!radio_playing)playback_noise(c,&p);transport_json(c,&p,radio_playing,transport,sizeof(transport));json_escape(state,sizeof(state),p.state);json_escape(source,sizeof(source),p.source);json_escape(title,sizeof(title),p.title);json_escape(artist,sizeof(artist),p.artist);json_escape(album,sizeof(album),p.album);json_escape(station,sizeof(station),station_raw);if(source[0])snprintf(source_json,sizeof(source_json),"\"%s\"",source);else strcpy(source_json,"null");if(title[0])snprintf(title_json,sizeof(title_json),"\"%s\"",title);else strcpy(title_json,"null");if(artist[0])snprintf(artist_json,sizeof(artist_json),"\"%s\"",artist);else strcpy(artist_json,"null");if(album[0])snprintf(album_json,sizeof(album_json),"\"%s\"",album);else strcpy(album_json,"null");if(station[0])snprintf(station_json,sizeof(station_json),"\"%s\"",station);else strcpy(station_json,"null");out(r,200,"{\"ok\":true,\"data\":{\"state\":\"%s\",\"source\":%s,\"buses\":{\"media\":%s,\"system\":%s,\"announcement\":%s,\"alarm\":%s},\"metadata\":{\"available\":%s,\"title\":%s,\"artist\":%s,\"album\":%s,\"station\":%s},\"transport\":%s},\"error\":null}",state,source_json,p.media_active?"true":"false",p.system_active?"true":"false",p.announcement_active?"true":"false",p.alarm_active?"true":"false",p.metadata_available?"true":"false",title_json,artist_json,album_json,station_json,transport);}
/*
 * POST /api/v1/playback/transport. "pause" is accepted and refused with the
 * reason rather than rejected as a bad action: a client that asks deserves to
 * be told why the device cannot do it.
 */
static void playback_transport(struct api_context*c,const struct api_request*q,struct api_response*r){struct le_playback_state p;struct le_radio_status radio;char action[16];int station,rc;if(json_get_string(q->body,"action",action,sizeof(action))<1){err(r,400,LE_INVALID,"Action must be \"play\", \"pause\" or \"stop\"");return;}if(!strcmp(action,"pause")){err(r,501,LE_NOT_SUPPORTED,"A live radio stream cannot be paused, and AirPlay and Bluetooth playback is controlled from the device that started it");return;}if(strcmp(action,"play")&&strcmp(action,"stop")){err(r,400,LE_INVALID,"Action must be \"play\", \"pause\" or \"stop\"");return;}if(le_radio_playing(c->backend,&radio)!=LE_OK){err(r,501,LE_NOT_SUPPORTED,"Stream playback is not available on this image");return;}if(!strcmp(action,"stop")){if(!radio.playing){if(le_get_playback_state(c->backend,&p)==LE_OK&&(!strcmp(p.source,"airplay2")||!strcmp(p.source,"bluetooth"))){err(r,409,LE_BUSY,"That source is controlled from the device that started it; LibreEcho cannot stop it");return;}err(r,409,LE_BUSY,"Nothing is playing that LibreEcho can stop");return;}rc=le_radio_stop(c->backend);if(rc){err(r,503,rc,"Playback could not be stopped");return;}api_log(c,"info","Playback stopped from the transport control");playback_json(c,r);return;}if(radio.playing){err(r,409,LE_BUSY,"A stream is already playing");return;}station=transport_station(c);if(station<0){err(r,409,LE_BUSY,"No station has been started in this session, so there is nothing to start again");return;}rc=le_radio_play(c->backend,c->radio[station].url);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,rc==LE_NOT_SUPPORTED?"Stream playback is not available on this image":"The station could not be played");return;}api_log(c,"info","Playback started from the transport control");playback_json(c,r);return;}
static int miccal_read(int values[7],int present[7]){int i,v,count=0;char path[64];FILE*f;for(i=0;i<7;i++){values[i]=16384;present[i]=0;snprintf(path,sizeof(path),"/proc/idme/miccal.%d",i);f=fopen(path,"r");if(f){if(fscanf(f,"%d",&v)==1&&v>=0&&v<=65535){values[i]=v;present[i]=1;count++;}fclose(f);}}if(!count){f=fopen("/proc/idme/miccal","r");if(f){for(i=0;i<7;i++)if(fscanf(f,"%d",&v)==1&&v>=0&&v<=65535){values[i]=v;present[i]=1;count++;}fclose(f);}}return count;}
/* The web daemon asks for this on every page load; the image profile cannot
 * change without a reboot, so read it once. */
static const struct le_audio_profile*baby_audio_profile(void){static struct le_audio_profile profile;static int loaded;if(!loaded){if(le_audio_profile_load(&profile)<0)le_audio_profile_defaults(&profile);loaded=1;}return &profile;}
static void baby_monitor_local_json(struct api_context*c,struct api_response*r){const struct le_audio_profile*profile=baby_audio_profile();FILE*f;char line[512],name[256],sources[30000],calibration[1024];int values[7],present[7],i,calibrated=miccal_read(values,present),available=0,simulated=!strcmp(le_backend_mode(c->backend),"mock");sources[0]='\0';calibration[0]='\0';for(i=0;i<7;i++)snprintf(calibration+strlen(calibration),sizeof(calibration)-strlen(calibration),"%s%d",i?",":"",values[i]);f=fopen("/proc/asound/pcm","r");if(f){while(fgets(line,sizeof(line),f)){unsigned card,device;if(sscanf(line,"%u-%u: %255[^\n]",&card,&device,name)!=3)continue;if(card!=(unsigned)profile->capture_card||device!=(unsigned)profile->capture_device||!strstr(name,"Capture"))continue;{char pcm[64],escaped[512];snprintf(pcm,sizeof(pcm),"/dev/snd/pcmC%uD%uc",card,device);if(!access(pcm,R_OK)){json_escape(escaped,sizeof(escaped),name);snprintf(sources,sizeof(sources),"{\"id\":\"%u:%u\",\"card\":%u,\"device\":%u,\"name\":\"%s\",\"rate\":16000,\"channels\":9,\"bits\":24,\"valid_bits\":16,\"encoding\":\"pcm_s24_3le\",\"hardware_channels\":%u,\"hardware_bits\":%d,\"hardware_encoding\":\"%s\",\"microphones\":[{\"channel\":0,\"name\":\"Array microphone 1\"},{\"channel\":1,\"name\":\"Array microphone 2\"},{\"channel\":2,\"name\":\"Array microphone 3\"},{\"channel\":3,\"name\":\"Array microphone 4\"},{\"channel\":4,\"name\":\"Array microphone 5\"},{\"channel\":5,\"name\":\"Array microphone 6\"},{\"channel\":6,\"name\":\"Array microphone 7\"}]}",card,device,card,device,escaped,profile->capture_channels,le_audio_profile_bits(profile->capture_format),le_audio_profile_format_name(profile->capture_format));available=1;}}}fclose(f);}if(!available&&simulated){strcpy(sources,"{\"id\":\"0:0\",\"card\":0,\"device\":0,\"name\":\"Mock microphone\",\"rate\":16000,\"channels\":1,\"bits\":16,\"valid_bits\":16,\"encoding\":\"pcm_s16le\",\"microphones\":[{\"channel\":0,\"name\":\"Microphone 1\"}]}");available=1;}out(r,200,"{\"ok\":true,\"data\":{\"available\":%s,\"simulated\":%s,\"sources\":[%s],\"raw_channels\":9,\"active_microphone_channels\":7,\"inactive_transport_channels\":[7,8],\"logical_channels\":7,\"calibration\":{\"q14\":[%s],\"fallback\":16384,\"source\":\"/proc/idme/miccal\",\"values_found\":%d,\"complete\":%s,\"selected_logical_mics\":[0,1,3,4],\"applied_to_raw_stream\":false,\"mapping\":\"measured; lane n is physical microphone n, no lane skew\"}},\"error\":null}",available?"true":"false",simulated?"true":"false",sources,calibration,calibrated,calibrated==7?"true":"false");}
/* Live beam powers from micd, for the direction-of-arrival preview.  The mock
   backend has no array, so it reports a simulated talker circling the device
   once every 20 s, marked simulated, so the page can be exercised. */
static void microphone_beams_mock(struct api_response*r){struct timespec t;char beams[1600];size_t used=0;int b;long doa10;double best=-1e9;clock_gettime(CLOCK_MONOTONIC,&t);/* tenths of a degree, 18 deg/s; no libm in this binary */doa10=(long)((t.tv_sec%20)*180+t.tv_nsec/5555556L)%3600;beams[0]=0;for(b=0;b<12;b++){long d=labs((b*300L-doa10+5400L)%3600L-1800L);double db=-30.0-9.0*(double)d/1800.0;int n;if(db>best)best=db;n=snprintf(beams+used,sizeof(beams)-used,"%s{\"deg\":%d,\"power_db\":%.1f,\"snr_db\":%.1f}",b?",":"",b*30,db,db+40.0);if(n<0||(size_t)n>=sizeof(beams)-used)break;used+=(size_t)n;}out(r,200,"{\"ok\":true,\"data\":{\"running\":true,\"simulated\":true,\"age_ms\":0,\"hops\":0,\"hop_ms\":8,\"switches\":0,\"reference\":\"0 deg front (volume down), clockwise viewed from above\",\"selected_deg\":%ld,\"locked\":false,\"doa_deg\":%.1f,\"peak_db\":%.1f,\"contrast_db\":4.5,\"beams\":[%s]},\"error\":null}",((doa10+150)/300)%12*30,(double)doa10/10.0,best,beams);}
static void microphone_beams_json(struct api_context*c,struct api_response*r){struct le_adapter*a;char data[4096];int rc;if(!strcmp(le_backend_mode(c->backend),"mock")){microphone_beams_mock(r);return;}a=le_adapter_connect(LE_ADAPTER_MIC_SOCK,500);if(!a){err(r,503,LE_NOT_SUPPORTED,"Microphone service is unavailable");return;}rc=le_adapter_call(a,"beams","{}",data,sizeof(data));le_adapter_close(a);if(rc!=LE_ADAPTER_OK){err(r,503,LE_IO,"Beam state is unavailable");return;}out(r,200,"{\"ok\":true,\"data\":%s,\"error\":null}",data);}
static void baby_monitor_json(struct api_context*c,struct api_response*r){struct le_adapter*a;char data[30000];int rc;if(!strcmp(le_backend_mode(c->backend),"mock")){baby_monitor_local_json(c,r);return;}a=le_adapter_connect(LE_ADAPTER_MIC_SOCK,1000);if(!a){err(r,503,LE_NOT_SUPPORTED,"Microphone service is unavailable");return;}rc=le_adapter_call(a,"status","{}",data,sizeof(data));le_adapter_close(a);if(rc!=LE_ADAPTER_OK){err(r,503,LE_IO,"Microphone service status is unavailable");return;}out(r,200,"{\"ok\":true,\"data\":%s,\"error\":null}",data);}
static void led_json(struct api_context*c,struct api_response*r){struct le_led_state l;char owner[64],mood[32],mg[32],me[32],sm[16];size_t n=0,i;int rc=le_get_led_state(c->backend,&l);if(rc==LE_NOT_SUPPORTED){out(r,200,"{\"ok\":true,\"data\":{\"available\":false,\"unavailable\":true,\"message\":\"LED hardware backend is not available\"},\"error\":null}");return;}if(rc){err(r,503,rc,"LED hardware backend status is unavailable");return;}json_escape(owner,sizeof(owner),l.visualizer_owner);json_escape(mood,sizeof(mood),l.visualizer_mood[0]?l.visualizer_mood:"idle");json_escape(sm,sizeof(sm),l.sleep_light.mode[0]?l.sleep_light.mode:"off");json_escape(mg,sizeof(mg),l.music.grammar[0]?l.music.grammar:"none");json_escape(me,sizeof(me),l.music.effect[0]?l.music.effect:"none");n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"{\"ok\":true,\"data\":{\"colour\":{\"r\":%u,\"g\":%u,\"b\":%u},\"brightness\":%d,\"animation_active\":%s,\"animation_profile\":\"%s\",\"pattern_active\":%s,\"pattern\":\"%s\",\"visualizer_enabled\":%s,\"listening_direction\":%s,\"visualizer_active\":%s,\"visualizer_owner\":\"%s\",\"visualizer_mood\":\"%s\",\"visualizer_levels\":[",l.current.r,l.current.g,l.current.b,l.current.brightness,l.animation_active?"true":"false",l.animation_profile==0?"listening":l.animation_profile==1?"thinking":l.animation_profile==2?"error":l.animation_profile==3?"dnd":"none",l.pattern_active?"true":"false",l.pattern[0]?l.pattern:"none",l.visualizer_enabled?"true":"false",l.listening_direction?"true":"false",l.visualizer_active?"true":"false",owner,mood);for(i=0;i<LE_LED_PIXELS&&n<sizeof(r->body);i++)n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"%s%u",i?",":"",l.visualizer_levels[i]);n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"],\"pixels\":[");for(i=0;i<LE_LED_PIXELS&&n<sizeof(r->body);i++)n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"%s{\"r\":%u,\"g\":%u,\"b\":%u}",i?",":"",l.pixels[i].r,l.pixels[i].g,l.pixels[i].b);n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"],\"boot_profile\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d},\"profiles\":{\"listening\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d},\"thinking\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d},\"error\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d},\"dnd\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d},\"night\":{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d}},\"night\":{\"enabled\":%s,\"active\":%s,\"start_minute\":%d,\"end_minute\":%d},\"idle_mode\":\"%s\",\"idle_auto_off_minutes\":%d,\"idle_asleep\":%s,\"sleep_light\":{\"mode\":\"%s\",\"active\":%s,\"brightness\":%d,\"period_ms\":%d,\"timer_minutes\":%d,\"remaining_ms\":%d,\"restore_on_boot\":%s},\"output\":{\"effective_brightness\":%d,\"frame_load\":%d,\"max_load\":%d,\"limited\":%s,\"slew_limited\":%s},\"music\":{\"active\":%s,\"grammar\":\"%s\",\"effect\":\"%s\",\"session\":%u}},\"error\":null}",l.boot.r,l.boot.g,l.boot.b,l.boot.brightness,l.listening.r,l.listening.g,l.listening.b,l.listening.brightness,l.thinking.r,l.thinking.g,l.thinking.b,l.thinking.brightness,l.error.r,l.error.g,l.error.b,l.error.brightness,l.dnd.r,l.dnd.g,l.dnd.b,l.dnd.brightness,l.night.r,l.night.g,l.night.b,l.night.brightness,l.night_enabled?"true":"false",l.night_active?"true":"false",l.night_start_minute,l.night_end_minute,l.idle_mode==3?"aurora":l.idle_mode==2?"always":l.idle_mode==1?"indicator":"off",l.idle_auto_off_minutes,l.idle_asleep?"true":"false",sm,l.sleep_light.active?"true":"false",l.sleep_light.brightness,l.sleep_light.period_ms,l.sleep_light.timer_minutes,l.sleep_light.remaining_ms,l.sleep_light.restore_on_boot?"true":"false",l.output.effective_brightness,l.output.frame_load,l.output.max_load,l.output.limited?"true":"false",l.output.slew_limited?"true":"false",l.music.active?"true":"false",mg,me,l.music.session);if(n>=sizeof(r->body)){err(r,503,LE_IO,"LED status response is too large");return;}r->status=200;strcpy(r->type,"application/json; charset=utf-8");r->length=n;}/*
 * SSH runtime state (#24), from the Platform supervisor's status file. The
 * switch in web-config only says what the owner asked for; this says whether the
 * image carries SSH at all and what the supervisor is actually doing. Only the
 * non-secret account_state enum is read, and only a short [a-z-] token is kept.
 */
static void ssh_runtime(int*available,char*state,size_t size){const char*status=getenv("LIBREECHO_SSH_STATUS"),*init=getenv("LIBREECHO_SSH_INIT");char text[1024],*line,*save=NULL;size_t i;if(!status||!*status)status="/run/libreecho/ssh.status";if(!init||!*init)init="/etc/init.d/libreecho-ssh.init";*available=!access(init,X_OK)||!access(status,R_OK);snprintf(state,size,"%s",*available?"stopped":"unavailable");if(config_read(status,text,sizeof(text))<=0)return;for(line=strtok_r(text,"\n",&save);line;line=strtok_r(NULL,"\n",&save)){if(strncmp(line,"account_state=",14))continue;line+=14;for(i=0;line[i];i++)if(!((line[i]>='a'&&line[i]<='z')||line[i]=='-'))return;if(i&&i<size)snprintf(state,size,"%s",line);return;}}
/*
 * Persistent local services (#170). The owner's services live under
 * /data/libreecho/local and are run by the Platform supervisor once the
 * "enabled" marker exists; that marker is the single switch for the web UI and
 * the command line alike. This reads the supervisor's status file (service
 * names and states only) and creates or removes the marker.
 */
static const char*local_root(void){const char*v=getenv("LIBREECHO_LOCAL_ROOT");return v&&*v?v:"/data/libreecho/local";}
static const char*local_status_path(void){const char*v=getenv("LIBREECHO_LOCAL_STATUS");return v&&*v?v:"/run/libreecho/local.status";}
static const char*local_supervisor(void){const char*v=getenv("LIBREECHO_LOCAL_SUPERVISOR");return v&&*v?v:"/usr/local/sbin/libreecho-local";}
static int local_token(const char*v,size_t max){size_t i;if(!v||!*v)return 0;for(i=0;v[i];i++){if(i>=max)return 0;if(!((v[i]>='a'&&v[i]<='z')||(v[i]>='0'&&v[i]<='9')||v[i]=='.'||v[i]=='_'||v[i]=='-'||v[i]==':'))return 0;}return 1;}
/* 1 = a plain directory or absent (usable), 0 = a symlink or another file type (refused). */
static int local_root_safe(void){struct stat st;if(lstat(local_root(),&st))return errno==ENOENT;return S_ISDIR(st.st_mode);}
static void local_services_json(struct api_response*r){char text[4096],*line,*save=NULL,state[48]="unknown",items[2048],marker[400];size_t used=0;int n=0,available=!access(local_supervisor(),X_OK)||!access(local_status_path(),R_OK),safe=local_root_safe(),enabled;snprintf(marker,sizeof(marker),"%s/enabled",local_root());enabled=safe&&!access(marker,F_OK);items[0]=0;if(config_read(local_status_path(),text,sizeof(text))>0){for(line=strtok_r(text,"\n",&save);line;line=strtok_r(NULL,"\n",&save)){char*eq=strchr(line,'=');if(!eq)continue;*eq=0;if(!strcmp(line,"state")){if(local_token(eq+1,40))snprintf(state,sizeof(state),"%s",eq+1);continue;}if(!strncmp(line,"service.",8)&&n<16&&local_token(line+8,32)&&local_token(eq+1,40)){int w=snprintf(items+used,sizeof(items)-used,"%s{\"name\":\"%s\",\"state\":\"%s\"}",n?",":"",line+8,eq+1);if(w<0||(size_t)w>=sizeof(items)-used)break;used+=(size_t)w;n++;}}}else snprintf(state,sizeof(state),"%s",available?"not-running":"unavailable");out(r,200,"{\"ok\":true,\"data\":{\"available\":%s,\"enabled\":%s,\"path_safe\":%s,\"state\":\"%s\",\"services\":[%s],\"path\":\"/data/libreecho/local\"},\"error\":null}",available?"true":"false",enabled?"true":"false",safe?"true":"false",state,items);}
static int local_services_set(int on){char marker[400],dir[400];int fd;if(!local_root_safe())return LE_BUSY;snprintf(marker,sizeof(marker),"%s/enabled",local_root());if(!on){if(unlink(marker)&&errno!=ENOENT)return LE_IO;return LE_OK;}if(mkdir(local_root(),0700)&&errno!=EEXIST)return LE_IO;if(!local_root_safe())return LE_BUSY;snprintf(dir,sizeof(dir),"%s/services",local_root());if(mkdir(dir,0700)&&errno!=EEXIST)return LE_IO;
 /* Switching on re-arms the boot-loop guard: the owner has dealt with whatever tripped it. */
 snprintf(dir,sizeof(dir),"%s/.boot-guard",local_root());(void)unlink(dir);fd=open(marker,O_WRONLY|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);if(fd<0)return LE_IO;close(fd);return LE_OK;}
/*
 * LibreEcho News (#121). A small curated public file (news-v1.json) is fetched
 * only when the dashboard asks for news, at most every 12 hours (1 hour after a
 * failure, 5 minutes for a manual refresh), from the release mirror first and
 * GitHub release assets second -- never the rate-limited GitHub API, and with no
 * cookies, query strings or device identifiers. The fetch runs in a detached
 * child so the HTTP loop never waits on the network. Only a document that passes
 * le_news_parse() replaces the last good copy; the cache and status are plain
 * files under /data/libreecho/update, which the userdata contract allows.
 */
#define LE_NEWS_INTERVAL 43200L
#define LE_NEWS_RETRY 3600L
#define LE_NEWS_MANUAL 300L
#define LE_NEWS_STALE_REFRESH 120L
static const char*news_env(const char*k,const char*d){const char*v=getenv(k);return v&&*v?v:d;}
static void news_path(char*out,size_t n,const char*name){snprintf(out,n,"%s/%s",news_env("LIBREECHO_NEWS_DIR","/data/libreecho/update"),name);}
/* Owner-added private CAs are appended to the system roots in trust-bundle.pem
   (see https_private_ca below). The bundle is used in addition to the system
   roots, never instead of them, and verification stays on either way. */
static char news_trust_dir[320]="/data/libreecho/config";
static const char*news_ca_path(char*buf,size_t size){const char*env=getenv("LIBREECHO_NEWS_CA");int n;if(env&&*env)return env;n=snprintf(buf,size,"%s/trust-bundle.pem",news_trust_dir);if(n>0&&(size_t)n<size&&!access(buf,R_OK))return buf;return "/etc/ssl/certs/ca-certificates.crt";}
static int news_supported(void){char ca[384];return !access(news_env("LIBREECHO_NEWS_CURL","/usr/bin/curl"),X_OK)&&!access(news_ca_path(ca,sizeof(ca)),R_OK);}
struct news_status{long long attempt,success,refreshing;char result[16];};
static void news_status_read(struct news_status*st){char path[512],text[512],*line,*save=NULL;memset(st,0,sizeof(*st));news_path(path,sizeof(path),"news-status");if(config_read(path,text,sizeof(text))<=0)return;for(line=strtok_r(text,"\n",&save);line;line=strtok_r(NULL,"\n",&save)){if(!strncmp(line,"last_attempt=",13))st->attempt=atoll(line+13);else if(!strncmp(line,"last_success=",13))st->success=atoll(line+13);else if(!strncmp(line,"refreshing_since=",17))st->refreshing=atoll(line+17);else if(!strncmp(line,"result=",7)){size_t i;snprintf(st->result,sizeof(st->result),"%s",line+7);for(i=0;st->result[i];i++)if(!(st->result[i]>='a'&&st->result[i]<='z')&&st->result[i]!='_'){st->result[0]=0;break;}}}}
static void news_status_write(const struct news_status*st){char path[512],text[256];int n;news_path(path,sizeof(path),"news-status");n=snprintf(text,sizeof(text),"schema=1\nlast_attempt=%lld\nlast_success=%lld\nrefreshing_since=%lld\nresult=%s\n",st->attempt,st->success,st->refreshing,st->result);if(n>0&&(size_t)n<sizeof(text))(void)config_write_atomic(path,text,(size_t)n);}
static int news_refreshing(const struct news_status*st,long long now){return st->refreshing>0&&now-st->refreshing<LE_NEWS_STALE_REFRESH;}
/* Runs in the detached grandchild: try each source until one validates. */
static void news_fetch(void){char ca[384],sources[1024],*src,*save=NULL,tmp[512],cache[512],doc[LE_NEWS_MAX_BYTES+2];struct news_status st;struct le_news_item items[LE_NEWS_MAX_ITEMS];size_t count;int ok=0;news_status_read(&st);st.refreshing=(long long)time(NULL);st.attempt=st.refreshing;news_status_write(&st);news_path(tmp,sizeof(tmp),"news-download.tmp");news_path(cache,sizeof(cache),"news-cache.json");snprintf(sources,sizeof(sources),"%s",news_env("LIBREECHO_NEWS_SOURCES","https://dl.libreecho.org/news/news-v1.json https://github.com/aslater3/LibreEcho/releases/download/news-feed/news-v1.json"));snprintf(st.result,sizeof(st.result),"offline");
 /* The first failure is the one reported: it is usually the primary source and the most telling. */
 for(src=strtok_r(sources," ",&save);src&&!ok;src=strtok_r(NULL," ",&save)){pid_t pid;int status,n;if(strncmp(src,"https://",8))continue;unlink(tmp);pid=le_news_download(news_env("LIBREECHO_NEWS_CURL","/usr/bin/curl"),news_ca_path(ca,sizeof(ca)),src,tmp);if(pid<0)break;
  if(waitpid(pid,&status,0)<0||!WIFEXITED(status)||WEXITSTATUS(status)){if(!strcmp(st.result,"offline"))snprintf(st.result,sizeof(st.result),"%s",WIFEXITED(status)&&WEXITSTATUS(status)==63?"too_large":"http");continue;}
  n=config_read(tmp,doc,sizeof(doc));if(n<=0){if(!strcmp(st.result,"offline"))snprintf(st.result,sizeof(st.result),"too_large");continue;}
  if(le_news_parse(doc,(size_t)n,items,LE_NEWS_MAX_ITEMS,&count)){if(!strcmp(st.result,"offline"))snprintf(st.result,sizeof(st.result),"invalid");continue;}
  if(config_write_atomic(cache,doc,(size_t)n)){if(!strcmp(st.result,"offline"))snprintf(st.result,sizeof(st.result),"io");continue;}ok=1;}
 unlink(tmp);if(ok){snprintf(st.result,sizeof(st.result),"ok");st.success=(long long)time(NULL);}st.refreshing=0;news_status_write(&st);}
static int news_start_refresh(void){pid_t child=fork();int status;if(child<0)return LE_IO;if(child==0){pid_t grandchild=fork();if(grandchild==0){int fd;setsid();for(fd=3;fd<1024;fd++)close(fd);news_fetch();_exit(0);}_exit(grandchild<0?1:0);}if(waitpid(child,&status,0)<0||!WIFEXITED(status)||WEXITSTATUS(status))return LE_IO;return LE_OK;}
static void news_json(struct api_context*c,struct api_response*r){char cache[512],doc[LE_NEWS_MAX_BYTES+2],items_json[24576]="[]";struct le_news_item items[LE_NEWS_MAX_ITEMS];struct news_status st;size_t count=0;long long now=(long long)time(NULL);int n,supported=news_supported(),have=0;const char*state;
 if(!c->news_enabled){out(r,200,"{\"ok\":true,\"data\":{\"enabled\":false,\"supported\":%s,\"state\":\"disabled\",\"last_success_epoch\":0,\"last_attempt_epoch\":0,\"last_error\":\"\",\"items\":[]},\"error\":null}",supported?"true":"false");return;}
 news_status_read(&st);news_path(cache,sizeof(cache),"news-cache.json");n=config_read(cache,doc,sizeof(doc));if(n>0&&!le_news_parse(doc,(size_t)n,items,LE_NEWS_MAX_ITEMS,&count)&&!le_news_items_json(items,count,items_json,sizeof(items_json)))have=1;
 if(!supported)state="unsupported";else if(news_refreshing(&st,now))state="refreshing";else if(now-st.attempt>=(strcmp(st.result,"ok")?LE_NEWS_RETRY:LE_NEWS_INTERVAL)||!st.attempt){state=news_start_refresh()==LE_OK?"refreshing":(have?"stale":"never");}else if(!have)state="never";else state=now-st.success<LE_NEWS_INTERVAL?"fresh":"stale";
 out(r,200,"{\"ok\":true,\"data\":{\"enabled\":true,\"supported\":%s,\"state\":\"%s\",\"last_success_epoch\":%lld,\"last_attempt_epoch\":%lld,\"last_error\":\"%s\",\"items\":%s},\"error\":null}",supported?"true":"false",state,st.success,st.attempt,strcmp(st.result,"ok")?st.result:"",have?items_json:"[]");}
static void news_clear(void){static const char*const names[]={"news-cache.json","news-cache.json.bak","news-cache.json.tmp","news-status","news-status.bak","news-status.tmp","news-download.tmp"};char path[512];size_t i;for(i=0;i<sizeof(names)/sizeof(names[0]);i++){news_path(path,sizeof(path),names[i]);unlink(path);}}
/* Device list (#413). */
static int peer_key_ready(struct api_context*c);
/* The api_lan switch is informational (nothing enforces it), so reachability is the listener bind itself. */
static int discovery_wanted(const struct api_context*c){return c->discoverable&&c->http_lan&&c->http_port>0&&c->http_port<=65535;}
void api_set_http_listener(struct api_context*c,int port,int lan){c->http_port=port;c->http_lan=lan?1:0;}
static const char*discovery_socket(void){const char*e=getenv("LIBREECHO_MDNS_SOCKET");return e&&e[0]?e:LE_MDNS_SOCKET;}
static void discovery_metadata(struct api_context*c,struct le_mdns_libreecho_metadata*m){struct le_device_info d;memset(m,0,sizeof(*m));memset(&d,0,sizeof(d));if(le_get_device_info(c->backend,&d)||!api_valid_hostname(d.hostname))snprintf(m->name,sizeof(m->name),"LibreEcho");else snprintf(m->name,sizeof(m->name),"%s",d.hostname);snprintf(m->version,sizeof(m->version),"%s",LE_OS_VERSION);snprintf(m->room,sizeof(m->room),"%s",c->room);}
static void discovery_close(struct api_context*c){if(c->discovery_fd>=0)close(c->discovery_fd);c->discovery_fd=-1;c->discovery_sent[0]=0;}
/* The lease lives as long as the connection to libreecho-mdnsd. A changed
   hostname or room is re-registered on a fresh connection, at most every five
   seconds; a refused or lost lease is retried after five seconds. */
void api_discovery_tick(struct api_context*c){long now=(long)time(NULL);struct le_mdns_libreecho_metadata m;char message[LE_MDNS_LIBREECHO_PACKET_MAX];int n;
 if(!discovery_wanted(c)){discovery_close(c);return;}
 if(c->discovery_fd>=0&&le_mdns_receive(c->discovery_fd)<0){discovery_close(c);c->discovery_retry=now+5;}
 if(c->discovery_fd>=0&&now-c->discovery_checked<5)return;
 if(c->discovery_fd<0&&now<c->discovery_retry)return;
 c->discovery_checked=now;discovery_metadata(c,&m);n=le_mdns_libreecho_encode(message,sizeof(message),(unsigned)c->http_port,&m);if(n<0){discovery_close(c);c->discovery_retry=now+5;return;}
 if(c->discovery_fd>=0&&!strcmp(message,c->discovery_sent))return;
 discovery_close(c);c->discovery_fd=le_mdns_register_libreecho(discovery_socket(),(unsigned)c->http_port,&m);if(c->discovery_fd<0){c->discovery_retry=now+5;return;}snprintf(c->discovery_sent,sizeof(c->discovery_sent),"%s",message);}
/* LIBREECHO_MDNS_QUERY_ADDR=a.b.c.d:port points the browse at a test
   responder instead of the mDNS group. */
static int peers_destination(struct sockaddr_in*d){const char*e=getenv("LIBREECHO_MDNS_QUERY_ADDR");char host[32];const char*colon;unsigned long port;char*end;if(!e||!e[0])return 0;colon=strrchr(e,':');if(!colon||(size_t)(colon-e)>=sizeof(host))return 0;memcpy(host,e,(size_t)(colon-e));host[colon-e]=0;errno=0;port=strtoul(colon+1,&end,10);if(errno||*end||!port||port>65535)return 0;memset(d,0,sizeof(*d));d->sin_family=AF_INET;d->sin_port=htons((uint16_t)port);return inet_pton(AF_INET,host,&d->sin_addr)==1;}
/* A record is this device when it points at one of this device's own IPv4
   addresses and the plain HTTP port. The instance label is not used: two
   devices left on the same hostname make Avahi rename one record ("name #2"),
   so a name match would hide the other device and list this one as a peer. */
static int peer_is_self(const struct api_context*c,const struct le_peer*p){struct ifaddrs*all=NULL,*it;struct in_addr a;int self=0;if(!c->http_port||p->port!=(unsigned)c->http_port||inet_pton(AF_INET,p->address,&a)!=1||getifaddrs(&all)<0)return 0;for(it=all;it&&!self;it=it->ifa_next)if(it->ifa_addr&&it->ifa_addr->sa_family==AF_INET&&((const struct sockaddr_in*)(const void*)it->ifa_addr)->sin_addr.s_addr==a.s_addr)self=1;freeifaddrs(all);return self;}
#define LE_PEERS_BROWSE_MS 1000
#define LE_PEERS_CACHE_S 3
/* The browse waits up to a second on the single event loop, like a Wi-Fi
   scan, so it only runs when someone opens the list and repeated requests
   inside LE_PEERS_CACHE_S reuse the last answer. */
static void peers_json(struct api_context*c,struct api_response*r){static struct le_peer list[LE_PEERS_MAX];static int count=-1,truncated;static long at;int self[LE_PEERS_MAX],trust[LE_PEERS_MAX];struct sockaddr_in dest;char devices[LE_PEERS_MAX*512+4],name[160],room[160],version[80];size_t used=0,i;long now=(long)time(NULL);
 if(count<0||now-at>=LE_PEERS_CACHE_S||now<at){int t=0,have_dest=peers_destination(&dest);count=le_peers_browse(have_dest?&dest:NULL,LE_PEERS_BROWSE_MS,list,LE_PEERS_MAX,&t);truncated=t;at=(long)time(NULL);if(count<0){count=-1;err(r,503,LE_IO,"The local network could not be searched");return;}}
 peer_key_ready(c);for(i=0;i<(size_t)count;i++)self[i]=peer_is_self(c,&list[i]);le_peer_verify_all(&c->peer_key,list,(size_t)count,self,LE_PEER_VERIFY_MS,trust);
 devices[used++]='[';devices[used]=0;
 for(i=0;i<(size_t)count;i++){int n;json_escape(name,sizeof(name),list[i].name);json_escape(room,sizeof(room),list[i].room);json_escape(version,sizeof(version),list[i].version);n=snprintf(devices+used,sizeof(devices)-used,"%s{\"name\":\"%s\",\"room\":\"%s\",\"version\":\"%s\",\"address\":\"%s\",\"port\":%u,\"url\":\"http://%s:%u/\",\"self\":%s,\"trust\":\"%s\"}",i?",":"",name,room,version,list[i].address,list[i].port,list[i].address,list[i].port,self[i]?"true":"false",le_peer_trust_name(trust[i]));if(n<0||(size_t)n>=sizeof(devices)-used-1){truncated=1;break;}used+=(size_t)n;}
 devices[used++]=']';devices[used]=0;
 out(r,200,"{\"ok\":true,\"data\":{\"discoverable\":%s,\"advertising\":%s,\"paired\":%s,\"key_id\":\"%s\",\"devices\":%s,\"truncated\":%s},\"error\":null}",c->discoverable?"true":"false",discovery_wanted(c)&&c->discovery_fd>=0?"true":"false",c->peer_key.set?"true":"false",c->peer_key.set?c->peer_key.id:"",devices,truncated?"true":"false");}
/* Device groups (#448). The owner's device keeps the groups and fans a
   command out to each member as a signed "group-command" packet; a member
   applies it only after the packet verifies with the house key (#450), and
   each packet is accepted once. Members are reached over the LAN, so each
   fan-out is bounded by a total budget: the device is single-threaded. */
#define LE_GROUP_FILE "peer-groups"
#define LE_GROUP_FANOUT_MS 2000
static long long group_now_ms(void){struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;return (long long)t.tv_sec*1000+t.tv_nsec/1000000;}
static int own_ipv4(const char*address){struct in_addr a;struct ifaddrs*all=NULL,*it;int own=0;if(inet_pton(AF_INET,address,&a)!=1||getifaddrs(&all)<0)return 0;for(it=all;it&&!own;it=it->ifa_next)if(it->ifa_addr&&it->ifa_addr->sa_family==AF_INET&&((const struct sockaddr_in*)(const void*)it->ifa_addr)->sin_addr.s_addr==a.s_addr)own=1;freeifaddrs(all);return own;}
static void group_ready(struct api_context*c){const char*slash;if(c->groups_loaded)return;c->groups_loaded=1;le_group_set_init(&c->groups);c->groups_path[0]=0;if(!c->config_path[0])return;slash=strrchr(c->config_path,'/');if(!slash)snprintf(c->groups_path,sizeof(c->groups_path),"%s",LE_GROUP_FILE);else if((size_t)(slash-c->config_path)+1+strlen(LE_GROUP_FILE)<sizeof(c->groups_path))snprintf(c->groups_path,sizeof(c->groups_path),"%.*s/%s",(int)(slash-c->config_path),c->config_path,LE_GROUP_FILE);else return;if(le_group_set_load(&c->groups,c->groups_path)<0){le_group_set_init(&c->groups);api_log(c,"warning","Device groups could not be read; no groups are defined");}}
/* 0 when applied; LE_NOT_SUPPORTED parts are skipped (a backend without radio). */
static int group_apply(struct api_context*c,enum le_group_action action){int rc=LE_OK;switch(action){case LE_GROUP_ACTION_MUTE:rc=le_set_microphone_muted(c->backend,1);break;case LE_GROUP_ACTION_UNMUTE:rc=le_set_microphone_muted(c->backend,0);break;case LE_GROUP_ACTION_STOP:{int speech=le_stop_speech(c->backend),radio=le_radio_stop(c->backend);rc=speech!=LE_OK&&speech!=LE_NOT_SUPPORTED?speech:radio!=LE_OK&&radio!=LE_NOT_SUPPORTED?radio:LE_OK;break;}default:return LE_INVALID;}return rc==LE_NOT_SUPPORTED?LE_OK:rc;}
/* Member side: a sealed "group-command" packet, verified and applied once. */
static void peer_command(struct api_context*c,const struct api_request*q,struct api_response*r){const char*body=NULL;size_t blen=0;char name[32];enum le_group_action action;int rc;peer_key_ready(c);if(!c->peer_key.set){out(r,409,"{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_paired\",\"message\":\"This device is not paired with other devices\"}}");return;}if(le_peer_open(&c->peer_key,&c->peer_replay,(long long)time(NULL),LE_GROUP_COMMAND_WINDOW_S,LE_GROUP_COMMAND_TYPE,q->body,q->body_len,&body,&blen)!=LE_PEER_OK){api_log(c,"warning","Refused a group command that did not verify");out(r,401,"{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_verified\",\"message\":\"The group command did not verify with this device's key\"}}");return;}if(blen<1||blen>=sizeof(name)){err(r,400,LE_INVALID,"Group command is not recognised");return;}memcpy(name,body,blen);name[blen]=0;action=le_group_action_from_name(name);if(action==LE_GROUP_ACTION_NONE){err(r,400,LE_INVALID,"Group command is not recognised");return;}rc=group_apply(c,action);if(rc){err(r,501,rc,"The group command could not be applied");return;}api_log(c,"info","Group command applied");{char data[128];snprintf(data,sizeof(data),"{\"action\":\"%s\",\"applied\":true}",le_group_action_name(action));ok(r,data);}}
static void groups_json(struct api_context*c,struct api_response*r){size_t i,j,used=0;int n;char name[LE_GROUP_NAME_MAX*2],mname[LE_GROUP_MEMBER_NAME_MAX*2];
 n=snprintf(r->body,LE_API_RESPONSE_BYTES,"{\"ok\":true,\"data\":{\"groups\":[");if(n<0)goto overflow;used=(size_t)n;
 for(i=0;i<c->groups.count;i++){const struct le_group*g=&c->groups.groups[i];json_escape(name,sizeof(name),g->name);n=snprintf(r->body+used,LE_API_RESPONSE_BYTES-used,"%s{\"id\":%d,\"name\":\"%s\",\"members\":[",i?",":"",g->id,name);if(n<0||(size_t)n>=LE_API_RESPONSE_BYTES-used)goto overflow;used+=(size_t)n;
  for(j=0;j<g->member_count;j++){const struct le_group_member*m=&g->members[j];json_escape(mname,sizeof(mname),m->name);n=snprintf(r->body+used,LE_API_RESPONSE_BYTES-used,"%s{\"address\":\"%s\",\"port\":%u,\"name\":\"%s\"}",j?",":"",m->address,m->port,mname);if(n<0||(size_t)n>=LE_API_RESPONSE_BYTES-used)goto overflow;used+=(size_t)n;}
  n=snprintf(r->body+used,LE_API_RESPONSE_BYTES-used,"]}");if(n<0||(size_t)n>=LE_API_RESPONSE_BYTES-used)goto overflow;used+=(size_t)n;}
 n=snprintf(r->body+used,LE_API_RESPONSE_BYTES-used,"]},\"error\":null}");if(n<0||(size_t)n>=LE_API_RESPONSE_BYTES-used)goto overflow;used+=(size_t)n;
 r->status=200;strcpy(r->type,"application/json; charset=utf-8");r->length=used;return;
overflow:err(r,503,LE_IO,"Groups are too large to list");}
static void group_command(struct api_context*c,struct api_response*r,const struct le_group*g,enum le_group_action action){size_t i,applied=0,used=0;long long deadline;char data[LE_API_RESPONSE_BYTES/16];int n;const char*action_name=le_group_action_name(action);
 peer_key_ready(c);if(!c->peer_key.set){err(r,409,LE_BUSY,"Pair this device with the others before sending group commands");return;}
 if(!g->member_count){err(r,409,LE_INVALID,"The group has no devices");return;}
 deadline=group_now_ms();if(deadline<0){err(r,503,LE_IO,"The group command could not be sent");return;}deadline+=LE_GROUP_FANOUT_MS;
 n=snprintf(data,sizeof(data),"{\"group\":%d,\"action\":\"%s\",\"members\":[",g->id,action_name);if(n<0||(size_t)n>=sizeof(data)){err(r,503,LE_IO,"The group command could not be reported");return;}used=(size_t)n;
 for(i=0;i<g->member_count;i++){const struct le_group_member*m=&g->members[i];char mname[LE_GROUP_MEMBER_NAME_MAX*2],packet[LE_PEER_HEADER_MAX+64],reply[1024],nonce[LE_PEER_NONCE_HEX+1];int status=0,applied_here=0,wire=0;long long left;const char*result="unreachable";
  if(own_ipv4(m->address)&&m->port==(unsigned)c->http_port){result=group_apply(c,action)?"failed":"applied";}
  else{left=deadline-group_now_ms();if(left>0&&!le_peer_nonce(nonce)&&(wire=le_peer_seal(&c->peer_key,LE_GROUP_COMMAND_TYPE,(long long)time(NULL),nonce,action_name,strlen(action_name),packet,sizeof(packet)))>0&&!le_peer_post(m->address,m->port,"/api/v1/peer/command",packet,(size_t)wire,(int)left,&status,reply,sizeof(reply))){if(status==200&&json_get_bool(reply,"applied",&applied_here)>0&&applied_here)result="applied";else if(status==401||status==404||status==409)result="unpaired";else result="failed";}}
  if(!strcmp(result,"applied"))applied++;
  json_escape(mname,sizeof(mname),m->name);
  n=snprintf(data+used,sizeof(data)-used,"%s{\"name\":\"%s\",\"address\":\"%s\",\"port\":%u,\"result\":\"%s\"}",i?",":"",mname,m->address,m->port,result);if(n<0||(size_t)n>=sizeof(data)-used){err(r,503,LE_IO,"The group command could not be reported");return;}used+=(size_t)n;}
 n=snprintf(data+used,sizeof(data)-used,"],\"applied\":%zu,\"total\":%zu}",applied,g->member_count);if(n<0||(size_t)n>=sizeof(data)-used){err(r,503,LE_IO,"The group command could not be reported");return;}
 api_log(c,"info","Group command sent");ok(r,data);}
static void groups_handle(struct api_context*c,const struct api_request*q,struct api_response*r){const char*rest=q->path+strlen("/api/v1/network/groups");char name[LE_GROUP_MEMBER_NAME_MAX+16],address[32];int v=0,id=0;struct le_group*g=NULL;group_ready(c);if(!*rest){if(!strcmp(q->method,"GET")){groups_json(c,r);return;}if(strcmp(q->method,"POST")){method_not_allowed(r);return;}if(json_get_string(q->body,"name",name,sizeof(name))<1){err(r,400,LE_INVALID,"Group name is required");return;}if(c->groups.count>=LE_GROUPS_MAX){err(r,409,LE_BUSY,"The device already has the most groups");return;}if(le_group_create(&c->groups,name)<0){err(r,400,LE_INVALID,"Group name is invalid");return;}if(le_group_set_save(&c->groups,c->groups_path)){err(r,503,LE_IO,"The group could not be saved");return;}api_log(c,"info","Device group created");groups_json(c,r);return;}if(*rest!='/'||rest[1]<'0'||rest[1]>'9'){out(r,404,"{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_found\",\"message\":\"No such group route\"}}");return;}id=atoi(rest+1);rest++;while(*rest&&*rest!='/')rest++;g=le_group_find(&c->groups,id);if(!g){out(r,404,"{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_found\",\"message\":\"No such group\"}}");return;}if(!*rest){if(strcmp(q->method,"DELETE")){method_not_allowed(r);return;}if(le_group_delete(&c->groups,id)||le_group_set_save(&c->groups,c->groups_path)){err(r,503,LE_IO,"The group could not be removed");return;}api_log(c,"info","Device group removed");groups_json(c,r);return;}if(!strcmp(rest,"/members")){if(strcmp(q->method,"POST")){method_not_allowed(r);return;}if(json_get_string(q->body,"address",address,sizeof(address))<1||json_get_int(q->body,"port",&v)<1||json_get_string(q->body,"name",name,sizeof(name))<1){err(r,400,LE_INVALID,"A device needs an address, a port and a name");return;}if(v<1||v>65535||le_group_add_member(&c->groups,id,address,(unsigned)v,name)){err(r,400,LE_INVALID,"The device could not be added to the group (check the address, port and whether it is already listed)");return;}if(le_group_set_save(&c->groups,c->groups_path)){err(r,503,LE_IO,"The group could not be saved");return;}api_log(c,"info","Device added to a group");groups_json(c,r);return;}if(!strcmp(rest,"/command")){enum le_group_action action;char word[16];if(strcmp(q->method,"POST")){method_not_allowed(r);return;}if(json_get_string(q->body,"action",word,sizeof(word))<1||(action=le_group_action_from_name(word))==LE_GROUP_ACTION_NONE){err(r,400,LE_INVALID,"Action must be \"mute\", \"unmute\" or \"stop\"");return;}group_command(c,r,g,action);return;}out(r,404,"{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_found\",\"message\":\"No such group route\"}}");}
/* Device pairing (#450). */
#define LE_PEER_KEY_FILE "peer.key"
static int peer_key_ready(struct api_context*c){const char*slash;int rc;if(c->peer_key_loaded)return c->peer_key_path[0]?0:-1;c->peer_key_loaded=1;c->peer_key_path[0]=0;if(!c->config_path[0])return -1;slash=strrchr(c->config_path,'/');if(!slash)snprintf(c->peer_key_path,sizeof(c->peer_key_path),"%s",LE_PEER_KEY_FILE);else if((size_t)(slash-c->config_path)+1+strlen(LE_PEER_KEY_FILE)<sizeof(c->peer_key_path))snprintf(c->peer_key_path,sizeof(c->peer_key_path),"%.*s/%s",(int)(slash-c->config_path),c->config_path,LE_PEER_KEY_FILE);else return -1;rc=le_peer_key_load(&c->peer_key,c->peer_key_path);if(rc<0)api_log(c,"warning","Device pairing key could not be read; this device is not paired");return 0;}
/* Host must be exactly one of this device's IPv4 addresses and its plain HTTP
   port: the signed host then tells the asking device which address answered,
   so a relay on another address is caught. */
static int peer_host_is_own(const struct api_context*c,const struct api_request*q){char addr[16];const char*colon=strrchr(q->host,':');unsigned long port;char*end;struct in_addr a;struct ifaddrs*all=NULL,*it;int own=0;if(q->https||!colon||colon==q->host||(size_t)(colon-q->host)>=sizeof(addr)||!c->http_port)return 0;memcpy(addr,q->host,(size_t)(colon-q->host));addr[colon-q->host]=0;errno=0;port=strtoul(colon+1,&end,10);if(errno||*end||colon[1]<'0'||colon[1]>'9'||port!=(unsigned long)c->http_port||inet_pton(AF_INET,addr,&a)!=1||getifaddrs(&all)<0)return 0;for(it=all;it&&!own;it=it->ifa_next)if(it->ifa_addr&&it->ifa_addr->sa_family==AF_INET&&((const struct sockaddr_in*)(const void*)it->ifa_addr)->sin_addr.s_addr==a.s_addr)own=1;freeifaddrs(all);return own;}
static void peer_proof(struct api_context*c,const struct api_request*q,struct api_response*r){const char*nonce=strstr(q->path,"?nonce=");struct le_peer_proof proof;struct le_device_info d;char data[1024];int n;
 if(strcmp(q->method,"GET")){method_not_allowed(r);return;}
 peer_key_ready(c);if(!c->peer_key.set){out(r,409,"{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_paired\",\"message\":\"This device is not paired with other devices\"}}");return;}
 if(!nonce||nonce!=q->path+18||!le_peer_nonce_valid(nonce+7)){err(r,400,LE_INVALID,"A 32-digit lowercase hex nonce is required");return;}
 if(!peer_host_is_own(c,q)){err(r,400,LE_INVALID,"Ask this device on its own address and HTTP port");return;}
 memset(&proof,0,sizeof(proof));memset(&d,0,sizeof(d));if(le_get_device_info(c->backend,&d)||!api_valid_hostname(d.hostname))snprintf(proof.name,sizeof(proof.name),"LibreEcho");else snprintf(proof.name,sizeof(proof.name),"%s",d.hostname);snprintf(proof.room,sizeof(proof.room),"%s",c->room);snprintf(proof.version,sizeof(proof.version),"%s",LE_OS_VERSION);snprintf(proof.host,sizeof(proof.host),"%s",q->host);
 n=le_peer_proof_json(&c->peer_key,&proof,nonce+7,(long long)time(NULL),data,sizeof(data));if(n<0){err(r,500,LE_IO,"The proof could not be signed");return;}ok(r,data);}
static void pairing_state(struct api_context*c,struct api_response*r,const char*code){char data[256];snprintf(data,sizeof(data),"{\"supported\":%s,\"paired\":%s,\"key_id\":\"%s\"%s%s%s}",c->peer_key_path[0]?"true":"false",c->peer_key.set?"true":"false",c->peer_key.set?c->peer_key.id:"",code?",\"code\":\"":"",code?code:"",code?"\"":"");ok(r,data);volatile_zero(data,sizeof(data));}
/* POST {"action":"create"} makes a new house key, {"action":"join","code":...}
   takes one from another device, {"action":"show"} returns the code again so
   another device can join. DELETE unpairs. A paired device must unpair
   before it creates or joins, so one click cannot cut it off from the rest. */
static void pairing_handle(struct api_context*c,const struct api_request*q,struct api_response*r){struct json_member m[4];size_t count=0,i;char action[16]="",code_in[160]="",code[LE_PEER_CODE_LEN+1];struct le_peer_key next;int have_code=0;
 if(peer_key_ready(c)){if(!strcmp(q->method,"GET")){pairing_state(c,r,NULL);return;}err(r,501,LE_NOT_SUPPORTED,"Pairing needs a saved configuration");return;}
 if(!strcmp(q->method,"GET")){pairing_state(c,r,NULL);return;}
 if(!strcmp(q->method,"DELETE")){if(le_peer_key_remove(c->peer_key_path)){err(r,503,LE_IO,"The pairing key could not be removed");return;}le_peer_key_clear(&c->peer_key);api_log(c,"info","Device pairing removed");pairing_state(c,r,NULL);return;}
 if(strcmp(q->method,"POST")){method_not_allowed(r);return;}
 if(json_object_members(q->body,q->body_len,m,sizeof(m)/sizeof(m[0]),&count)<0){err(r,400,LE_INVALID,"Request body must be a flat JSON object with action and optional code");return;}
 for(i=0;i<count;i++){if(member_is(&m[i],"action")){if(json_string_span(m[i].value,m[i].value_len,action,sizeof(action))<0){err(r,400,LE_INVALID,"action must be create, join or show");return;}}else if(member_is(&m[i],"code")){if(json_string_span(m[i].value,m[i].value_len,code_in,sizeof(code_in))<0){err(r,400,LE_INVALID,"The pairing code is not valid");return;}have_code=1;}else{err(r,400,LE_INVALID,"Unknown pairing field");return;}}
 if(!strcmp(action,"show")){if(!c->peer_key.set){err(r,409,LE_BUSY,"This device is not paired");return;}le_peer_key_code(&c->peer_key,code,sizeof(code));pairing_state(c,r,code);volatile_zero(code,sizeof(code));return;}
 if(strcmp(action,"create")&&strcmp(action,"join")){err(r,400,LE_INVALID,"action must be create, join or show");return;}
 if(!strcmp(action,"join")!=!!have_code){volatile_zero(code_in,sizeof(code_in));err(r,400,LE_INVALID,"join needs a code, create takes none");return;}
 if(c->peer_key.set){volatile_zero(code_in,sizeof(code_in));err(r,409,LE_BUSY,"This device is already paired; unpair it first");return;}
 if(!strcmp(action,"create")?le_peer_key_generate(&next):le_peer_key_from_code(&next,code_in)){volatile_zero(code_in,sizeof(code_in));if(!strcmp(action,"create")){err(r,503,LE_IO,"A pairing key could not be made");return;}err(r,400,LE_INVALID,"The pairing code must be 64 hex digits");return;}
 volatile_zero(code_in,sizeof(code_in));
 if(le_peer_key_save(&next,c->peer_key_path)){le_peer_key_clear(&next);err(r,503,LE_IO,"The pairing key could not be saved");return;}
 c->peer_key=next;le_peer_key_clear(&next);api_log(c,"info",!strcmp(action,"create")?"Device pairing key created":"Device joined a pairing");
 if(!strcmp(action,"create")){le_peer_key_code(&c->peer_key,code,sizeof(code));pairing_state(c,r,code);volatile_zero(code,sizeof(code));return;}
 pairing_state(c,r,NULL);}
static void net_json(struct api_context*c,struct api_response*r){
    struct le_network_state n;
    char ssh_state[40];
    int ssh_available;
    char state[48],connectivity[48],recovery_stage[48],ssid[LE_TEXT*2],nmode[24],rmode[24],rtrig[24],rssid[LE_TEXT*2],rreason[64],rerror[64],rled[32];
    char ip[96],gateway[96],dns[192],hostname[LE_TEXT*2],cfg_wifi[64],cfg_bt[64];
    const char *gateway_reachable;
    int rc=le_get_network_state(c->backend,&n);
    if(rc){err(r,501,rc,"Network adapter is not available");return;}
    n.ssh=c->net_ssh;
    n.api_lan=c->net_api_lan;
    json_escape(state,sizeof(state),n.state);
    json_escape(connectivity,sizeof(connectivity),n.connectivity);
    json_escape(recovery_stage,sizeof(recovery_stage),n.recovery_stage);
    json_escape(ssid,sizeof(ssid),n.ssid);
    json_escape(ip,sizeof(ip),n.ip);
    json_escape(gateway,sizeof(gateway),n.gateway);
    json_escape(dns,sizeof(dns),n.dns);
    json_escape(hostname,sizeof(hostname),n.hostname);
    json_escape(cfg_wifi,sizeof(cfg_wifi),c->mac_wifi);
    json_escape(cfg_bt,sizeof(cfg_bt),c->mac_bt);json_escape(nmode,sizeof(nmode),n.mode[0]?n.mode:"client");json_escape(rmode,sizeof(rmode),n.recovery.mode[0]?n.recovery.mode:"off");json_escape(rtrig,sizeof(rtrig),n.recovery.trigger);json_escape(rssid,sizeof(rssid),n.recovery.ssid);json_escape(rreason,sizeof(rreason),n.recovery.reason);json_escape(rerror,sizeof(rerror),n.recovery.error);json_escape(rled,sizeof(rled),n.recovery.led_owner);
    gateway_reachable=n.gateway_reachable<0?"null":n.gateway_reachable?"true":"false";
    ssh_runtime(&ssh_available,ssh_state,sizeof(ssh_state));out(r,200,"{\"ok\":true,\"data\":{\"state\":\"%s\",\"connectivity\":\"%s\",\"recovery_stage\":\"%s\",\"gateway_reachable\":%s,\"liveness_failures\":%d,\"ssid\":\"%s\",\"signal\":%d,\"rssi_dbm\":%d,\"ip\":\"%s\",\"gateway\":\"%s\",\"dns\":\"%s\",\"hostname\":\"%s\",\"wifi_mac\":\"%s\",\"wifi_mac_factory\":\"%s\",\"wifi_mac_configured\":\"%s\",\"bt_mac\":\"%s\",\"bt_mac_factory\":\"%s\",\"bt_mac_configured\":\"%s\",\"internet\":%s,\"dhcp\":%s,\"ssh\":%s,\"ssh_available\":%s,\"ssh_state\":\"%s\",\"api_lan\":%s,\"api_lan_effective\":%s,\"api_lan_forced\":%s,\"discoverable\":%s,\"nearest_answers\":%s,\"mode\":\"%s\",\"recovery\":{\"mode\":\"%s\",\"trigger\":\"%s\",\"available\":%s,\"ssid\":\"%s\",\"reason\":\"%s\",\"error\":\"%s\",\"secret_available\":%s,\"led_owner\":\"%s\",\"enabled\":%s,\"net_configured\":%s,\"auto_enabled\":%s,\"auto_timeout_ms\":%lld,\"auto_pending\":%s,\"auto_countdown_ms\":%lld,\"rate_count\":%d,\"children\":%d}},\"error\":null}",state,connectivity,recovery_stage,gateway_reachable,n.liveness_failures,ssid,n.signal,n.rssi_dbm,ip,gateway,dns,hostname,n.wifi_mac,n.wifi_mac_factory,cfg_wifi,n.bt_mac,n.bt_mac_factory,cfg_bt,n.internet?"true":"false",n.dhcp?"true":"false",n.ssh?"true":"false",ssh_available?"true":"false",ssh_state,n.api_lan?"true":"false",(c->allow_insecure_lan||n.api_lan)?"true":"false",c->allow_insecure_lan?"true":"false",c->discoverable?"true":"false",c->nearest_answers?"true":"false",nmode,rmode,rtrig,n.recovery.available?"true":"false",rssid,rreason,rerror,n.recovery.secret_available?"true":"false",rled,n.recovery.enabled?"true":"false",n.recovery.net_configured?"true":"false",n.recovery.auto_enabled?"true":"false",(long long)n.recovery.auto_timeout_ms,n.recovery.auto_pending?"true":"false",(long long)n.recovery.auto_countdown_ms,n.recovery.rate_count,n.recovery.children);
}
/*
 * Captive-portal state for the HTTP layer.  Returns 1 only while networkd
 * reports the recovery AP actually serving, and fills address with the portal
 * IPv4 to redirect to.
 *
 * Every GET/HEAD reaches this, so the probe must never block the single event
 * loop on a stalled networkd: it goes through le_network_portal(), whose Linux
 * backend bounds the adapter I/O (a stalled daemon that accepts but never
 * replies costs ~250 ms, not the 5 s default).  The result is cached for at
 * least a second after a confirmed answer, and for LE_RECOVERY_PORTAL_BACKOFF_S
 * after a failed one, so a burst of requests costs at most one bounded probe
 * per window.  The timestamp is recorded AFTER the probe returns: a probe that
 * itself spans a second boundary therefore stays fresh instead of retriggering
 * on the next request.  Fail-closed: any backend error or unexpected mode
 * returns 0 (normal serving).
 */
#define LE_RECOVERY_PORTAL_FRESH_S 1
#define LE_RECOVERY_PORTAL_BACKOFF_S 2
int api_recovery_portal(struct api_context*c,char*address,size_t address_size){
    struct le_network_state n;
    long now,window;
    int rc;
    if(address&&address_size)address[0]='\0';
    if(!c||!c->backend)return 0;
    now=(long)time(0);
    window=c->recovery_portal_ok?LE_RECOVERY_PORTAL_FRESH_S:LE_RECOVERY_PORTAL_BACKOFF_S;
    if(!c->recovery_portal_checked||now-c->recovery_portal_checked>=window){
        rc=le_network_portal(c->backend,&n);
        /* Record the probe time AFTER it returns, not before: the probe itself
           is bounded but may still cross a second boundary. */
        c->recovery_portal_checked=(long)time(0);
        if(!rc&&!strcmp(n.recovery.mode,"recovery-ap")&&n.recovery.ap_address[0]){
            c->recovery_portal_ok=1;
            c->recovery_portal_active=1;
            snprintf(c->recovery_portal_address,sizeof(c->recovery_portal_address),
                     "%s",n.recovery.ap_address);
        }else{
            c->recovery_portal_ok=0;
            c->recovery_portal_active=0;
            c->recovery_portal_address[0]='\0';
        }
    }
    if(!c->recovery_portal_active)return 0;
    if(address&&address_size)snprintf(address,address_size,"%s",
                                      c->recovery_portal_address);
    return 1;
}
static void wake_runtime_json(struct api_context*c,struct api_response*r){struct le_wake_word_state w;char wake[LE_TEXT*2],model[64];int rc=le_get_wake_word_state(c->backend,&w);if(rc==LE_NOT_SUPPORTED){out(r,200,"{\"ok\":true,\"data\":{\"available\":false,\"unavailable\":true,\"sensitivity\":%d,\"message\":\"Wake-word service is not available\"},\"error\":null}",config_wake_sensitivity(&c->wake_config));return;}if(rc){err(r,503,rc,"Wake-word service status is unavailable");return;}json_escape(wake,sizeof(wake),w.wake_word);json_escape(model,sizeof(model),w.model_status);out(r,200,"{\"ok\":true,\"data\":{\"active_wake_engine\":\"%s\",\"engine_fallback\":%s,\"enabled\":%s,\"wake_word\":\"%s\",\"sensitivity\":%d,\"cooldown_ms\":%d,\"model_status\":\"%s\",\"detected_count\":%d,\"cpu_cost_percent\":%d,\"memory_cost_mb\":%d,\"local_processing\":true,\"health_available\":%s,\"model_loaded\":%s,\"capture_active\":%s,\"processed_frames\":%llu,\"capture_age_ms\":%d,\"inference_active\":%s,\"inference_age_ms\":%d},\"error\":null}",!strcmp(w.wake_engine,"microwakeword")?"microwakeword":"executorch",w.engine_fallback?"true":"false",w.enabled?"true":"false",wake,w.sensitivity,w.cooldown_ms,model,w.detected_count,w.cpu_cost,w.memory_cost_mb,w.health_available?"true":"false",w.model_loaded?"true":"false",w.capture_active?"true":"false",w.processed_frames,w.capture_age_ms,w.inference_active?"true":"false",w.inference_age_ms);}
static void wake_json(struct api_context*c,struct api_response*r){char body[LE_API_RESPONSE_BYTES];char*data;int n;wake_config_refresh(c);wake_runtime_json(c,r);if(r->status!=200)return;data=strstr(r->body,"\"data\":{");if(!data)return;data+=8;n=snprintf(body,sizeof(body),"%.*s\"wake_engine\":\"%s\",\"executorch_sensitivity\":%d,\"microwakeword_sensitivity\":%d,",(int)(data-r->body),r->body,c->wake_config.wake_engine,c->wake_config.executorch_sensitivity,c->wake_config.microwakeword_sensitivity);if(n<0||(size_t)n+strlen(data)>=sizeof(body))return;snprintf(body+n,sizeof(body)-(size_t)n,"%s",data);snprintf(r->body,sizeof(r->body),"%s",body);r->length=strlen(r->body);}
static int configuration_item(char*out,size_t size,size_t*used,int*first,const char*fmt,...){va_list ap;int n;if(!out||!used||!first||!fmt||*used>=size)return -1;if(!*first){n=snprintf(out+*used,size-*used,",\n  ");if(n<0||(size_t)n>=size-*used)return -1;*used+=(size_t)n;}va_start(ap,fmt);n=vsnprintf(out+*used,size-*used,fmt,ap);va_end(ap);if(n<0||(size_t)n>=size-*used)return -1;*used+=(size_t)n;*first=0;return 0;}
#ifdef LE_RADIO_API
/* The target radio route calls these back into the shared API. */
void le_api_target_ok(struct api_response*r,const char*data){ok(r,data);}
void le_api_target_error(struct api_response*r,int status,int rc,const char*message){err(r,status,rc,message);}
void le_api_target_method_not_allowed(struct api_response*r){method_not_allowed(r);}
int le_api_target_configuration_string(char*out,size_t size,size_t*used,int*first,const char*key,const char*value){return configuration_item(out,size,used,first,"\"%s\": \"%s\"",key,value);}
#endif
/* Export/persist form of the owner equaliser: flat keys like the other audio settings. */
static int eq_configuration_items(const struct le_audio_state*a,char*out,size_t size,size_t*used,int*first){static const char*const keys[LE_EQ_BANDS]={"eq_bass","eq_low_mid","eq_high_mid","eq_treble"};static const int flat[LE_EQ_BANDS]={0,0,0,0};const int*h=le_eq_valid_halves(a->eq_halves)?a->eq_halves:flat;const char*preset=le_eq_canonical_preset(a->eq_preset[0]?a->eq_preset:"flat",h);char v[16];int i;if(!preset)preset=le_eq_is_flat(h)?"flat":"custom";if(configuration_item(out,size,used,first,"\"eq_preset\": \"%s\"",preset))return -1;for(i=0;i<LE_EQ_BANDS;i++)if(le_eq_format_db(v,sizeof(v),h[i],0)<0||configuration_item(out,size,used,first,"\"%s\": %s",keys[i],v))return -1;return configuration_item(out,size,used,first,"\"boost_db\": %d",le_boost_valid(a->boost_db)?a->boost_db:0);}
static int configuration_json(struct api_context*c,char*out,size_t size){struct le_audio_state a;struct le_led_state l;struct le_wake_word_state w;struct le_network_state n;const char*unsupported[16];size_t unsupported_count=0,i,used=0;char wake[128],host[128],short_action[80],long_action[80],remote_url[512];int audio_rc,led_rc,wake_rc,network_rc,first=0,nbytes;if(!c->wake_config_dirty)wake_config_refresh(c);timezone_sync_from_file(c);audio_rc=le_get_audio_state(c->backend,&a);led_rc=le_get_led_state(c->backend,&l);wake_rc=le_get_wake_word_state(c->backend,&w);network_rc=le_get_network_state(c->backend,&n);if(audio_rc){unsupported[unsupported_count++]="volume";unsupported[unsupported_count++]="microphone_gain";unsupported[unsupported_count++]="microphone_muted";}if(led_rc){unsupported[unsupported_count++]="led_r";unsupported[unsupported_count++]="led_g";unsupported[unsupported_count++]="led_b";unsupported[unsupported_count++]="led_brightness";unsupported[unsupported_count++]="led_visualizer_enabled";}if(wake_rc){unsupported[unsupported_count++]="wake_word";unsupported[unsupported_count++]="wake_sensitivity";}if(network_rc)unsupported[unsupported_count++]="hostname";nbytes=snprintf(out,size,"{\n  \"schema_version\": 1,\n  \"hostname_persisted\": true,\n  \"partial\": %s,\n  \"unsupported\": [",unsupported_count?"true":"false");if(nbytes<0||(size_t)nbytes>=size)return LE_IO;used=(size_t)nbytes;for(i=0;i<unsupported_count;i++){nbytes=snprintf(out+used,size-used,"%s\"%s\"",i?",":"",unsupported[i]);if(nbytes<0||(size_t)nbytes>=size-used)return LE_IO;used+=(size_t)nbytes;}nbytes=snprintf(out+used,size-used,"]");if(nbytes<0||(size_t)nbytes>=size-used)return LE_IO;used+=(size_t)nbytes;if(!audio_rc){char wake[128],host[128],short_action[80],long_action[80];if(configuration_item(out,size,&used,&first,"\"volume\": %d",a.volume)||configuration_item(out,size,&used,&first,"\"microphone_gain\": %d",a.microphone_gain)||configuration_item(out,size,&used,&first,"\"microphone_muted\": %s",a.muted?"true":"false")||configuration_item(out,size,&used,&first,"\"microphone_mix\": \"%s\"",a.microphone_mix[0]?a.microphone_mix:"beamformer")||configuration_item(out,size,&used,&first,"\"microphone_lane\": %d",a.microphone_lane)||eq_configuration_items(&a,out,size,&used,&first))return LE_IO;}if(!led_rc){if(configuration_item(out,size,&used,&first,"\"led_r\": %u",l.current.r)||configuration_item(out,size,&used,&first,"\"led_g\": %u",l.current.g)||configuration_item(out,size,&used,&first,"\"led_b\": %u",l.current.b)||configuration_item(out,size,&used,&first,"\"led_brightness\": %d",l.current.brightness)||configuration_item(out,size,&used,&first,"\"led_visualizer_enabled\": %s",l.visualizer_enabled?"true":"false"))return LE_IO;}if(!wake_rc&&!c->configured_wake_valid){snprintf(c->configured_wake_word,sizeof(c->configured_wake_word),"%s",w.wake_word);c->configured_wake_sensitivity=config_wake_sensitivity(&c->wake_config);c->configured_wake_valid=1;}if(!wake_rc||c->configured_wake_valid){json_escape(wake,sizeof(wake),!wake_rc?w.wake_word:c->configured_wake_word);if(configuration_item(out,size,&used,&first,"\"wake_word\": \"%s\"",wake)||configuration_item(out,size,&used,&first,"\"wake_sensitivity\": %d",config_wake_sensitivity(&c->wake_config)))return LE_IO;}if(configuration_item(out,size,&used,&first,"\"wake_engine\": \"%s\"",c->wake_config.wake_engine)||configuration_item(out,size,&used,&first,"\"executorch_sensitivity\": %d",c->wake_config.executorch_sensitivity)||configuration_item(out,size,&used,&first,"\"microwakeword_sensitivity\": %d",c->wake_config.microwakeword_sensitivity))return LE_IO;if(!network_rc){json_escape(host,sizeof(host),n.hostname);if(configuration_item(out,size,&used,&first,"\"hostname\": \"%s\"",host))return LE_IO;}json_escape(short_action,sizeof(short_action),c->button_short);json_escape(long_action,sizeof(long_action),c->button_long);json_escape(remote_url,sizeof(remote_url),c->privacy_audio_remote_url);if(configuration_item(out,size,&used,&first,"\"ssh\": %s",c->net_ssh?"true":"false")||configuration_item(out,size,&used,&first,"\"api_lan\": %s",c->net_api_lan?"true":"false")||configuration_item(out,size,&used,&first,"\"discoverable\": %s",c->discoverable?"true":"false")||configuration_item(out,size,&used,&first,"\"nearest_answers\": %s",c->nearest_answers?"true":"false")||configuration_item(out,size,&used,&first,"\"button_short\": \"%s\"",short_action)||configuration_item(out,size,&used,&first,"\"button_tones\": %s",c->button_tones?"true":"false")||configuration_item(out,size,&used,&first,"\"button_action\": \"%s\"",c->button_action)||configuration_item(out,size,&used,&first,"\"button_action_long\": \"%s\"",c->button_action_long)||configuration_item(out,size,&used,&first,"\"button_action_sounds\": \"%s\"",c->button_action_sounds)||configuration_item(out,size,&used,&first,"\"button_action_brightness\": %d",c->button_action_brightness)||configuration_item(out,size,&used,&first,"\"button_mute_brightness\": %d",c->button_mute_brightness)||configuration_item(out,size,&used,&first,"\"button_long\": \"%s\"",long_action)||configuration_item(out,size,&used,&first,"\"privacy_local_only\": %s",c->privacy_local_only?"true":"false")||configuration_item(out,size,&used,&first,"\"privacy_audio_retention\": %s",!strcmp(c->privacy_audio_mode,"local")?"true":"false")||configuration_item(out,size,&used,&first,"\"privacy_telemetry\": %s",c->privacy_telemetry?"true":"false")||configuration_item(out,size,&used,&first,"\"privacy_crash_reports\": %s",c->privacy_crash_reports?"true":"false")||configuration_item(out,size,&used,&first,"\"privacy_active_ping\": %s",c->privacy_active_ping?"true":"false")||configuration_item(out,size,&used,&first,"\"privacy_log_hours\": %d",c->privacy_log_hours)||configuration_item(out,size,&used,&first,"\"stt_max_utterance_ms\": %d",c->stt_max_utterance_ms)||configuration_item(out,size,&used,&first,"\"stt_end_silence_ms\": %d",c->stt_end_silence_ms)||configuration_item(out,size,&used,&first,"\"stt_vad_floor_rms\": %d",c->stt_vad_floor_rms)||configuration_item(out,size,&used,&first,"\"voice_noise_suppression\": %s",c->voice_noise_suppression?"true":"false")||configuration_item(out,size,&used,&first,"\"timezone\": \"%s\"",c->timezone)||configuration_item(out,size,&used,&first,"\"timezone_name\": \"%s\"",c->timezone_name)||configuration_item(out,size,&used,&first,"\"timezone_source\": \"%s\"",c->timezone_source)||configuration_item(out,size,&used,&first,"\"ui_theme\": \"%s\"",c->ui_theme)||configuration_item(out,size,&used,&first,"\"color_mode\": \"%s\"",c->color_mode)||configuration_item(out,size,&used,&first,"\"room\": \"%s\"",c->room)||configuration_item(out,size,&used,&first,"\"news_enabled\": %s",c->news_enabled?"true":"false")||configuration_item(out,size,&used,&first,"\"home_assistant_url\": \"%s\"",home_assistant_url(c))||configuration_item(out,size,&used,&first,"\"integrations\": %u",c->integrations)||configuration_item(out,size,&used,&first,"\"privacy_audio_mode\": \"%s\"",c->privacy_audio_mode)||configuration_item(out,size,&used,&first,"\"privacy_audio_retention_hours\": %d",c->privacy_audio_retention_hours)||configuration_item(out,size,&used,&first,"\"privacy_audio_max_mb\": %d",c->privacy_audio_max_mb)||configuration_item(out,size,&used,&first,"\"privacy_audio_remote_url\": \"%s\"",remote_url)||configuration_item(out,size,&used,&first,"\"feature_simulation\": %s",c->feature_simulation?"true":"false")||configuration_item(out,size,&used,&first,"\"feature_https\": %s",c->feature_https?"true":"false")||configuration_item(out,size,&used,&first,"\"feature_acoustic_events\": %s",c->feature_acoustic_events?"true":"false")||configuration_item(out,size,&used,&first,"\"do_not_disturb\": %s",c->do_not_disturb?"true":"false")||configuration_item(out,size,&used,&first,"\"mac_wifi\": \"%s\"",c->mac_wifi)||configuration_item(out,size,&used,&first,"\"mac_bt\": \"%s\"",c->mac_bt)
#ifdef LE_RADIO_API
       ||le_api_target_radio_configuration_item(c,out,size,&used,&first)
#endif
       )return LE_IO;nbytes=snprintf(out+used,size-used,"\n}");return nbytes<0||(size_t)nbytes>=size-used?LE_IO:LE_OK;}
static int persist_configuration(struct api_context*c)
{
    char config[8192];
    if(!c->wake_config_dirty)wake_config_refresh(c);
    struct le_esphome_config esphome;
    char mode[48], stt_uri[640], stt_model[256];
    char tts_uri[640], tts_voice[256], previous_mode[48], esphome_wake[192];
#ifdef LE_RADIO_API
    char radio_key[96];
#endif
    size_t length;
    int rc;

    ensure_voice_pipeline_config(c);
    if (config_esphome_read(c->config_path, &esphome))
        return LE_IO;
    rc = configuration_json(c, config, sizeof(config));
    if (rc)
        return rc;
    length = strlen(config);
    if (!length || config[length - 1] != '}')
        return LE_IO;
    json_escape(mode, sizeof(mode), c->voice_pipeline_mode);
    json_escape(stt_uri, sizeof(stt_uri), c->stt_wyoming_uri);
    json_escape(stt_model, sizeof(stt_model), c->stt_wyoming_model);
    json_escape(tts_uri, sizeof(tts_uri), c->tts_wyoming_uri);
    json_escape(tts_voice, sizeof(tts_voice), c->tts_wyoming_voice);
    json_escape(previous_mode, sizeof(previous_mode), c->voice_pipeline_previous_mode);
    esphome_wake[0]=0;
    if(esphome.esphome_active_wake_word_present)
        snprintf(esphome_wake,sizeof esphome_wake,",\n  \"esphome_active_wake_word\": \"%s\"",esphome.esphome_active_wake_word);
    /* Owner option esphome_server_wake survives HA/web saves; the daemon reads it on start and reload. */
    if(esphome.esphome_server_wake_present)
        snprintf(esphome_wake+strlen(esphome_wake),sizeof esphome_wake-strlen(esphome_wake),",\n  \"esphome_server_wake\": %s",esphome.esphome_server_wake?"true":"false");
    if(esphome.esphome_bluetooth_proxy_present)
        snprintf(esphome_wake+strlen(esphome_wake),sizeof esphome_wake-strlen(esphome_wake),",\n  \"esphome_bluetooth_proxy\": %s",esphome.esphome_bluetooth_proxy?"true":"false");
#ifdef LE_RADIO_API
    radio_key[0]=0;
    le_api_target_radio_persist_key(c,radio_key,sizeof radio_key);
#endif
    --length;
    if (snprintf(
            config + length, sizeof(config) - length,
            ",\n  \"voice_pipeline_mode\": \"%s\","
            "\n  \"voice_pipeline_previous_mode\": \"%s\","
            "\n  \"stt_wyoming_uri\": \"%s\","
            "\n  \"stt_wyoming_model\": \"%s\","
            "\n  \"tts_wyoming_uri\": \"%s\","
            "\n  \"tts_wyoming_voice\": \"%s\","
            "\n  \"ha_protocol\": \"esphome\","
#ifdef LE_RADIO_API
            "\n  \"esphome_noise_key\": \"%s\"%s%s\n}",
            mode, previous_mode, stt_uri, stt_model, tts_uri, tts_voice, esphome.esphome_noise_key, radio_key, esphome_wake) >=
#else
            "\n  \"esphome_noise_key\": \"%s\"%s\n}",
            mode, previous_mode, stt_uri, stt_model, tts_uri, tts_voice, esphome.esphome_noise_key, esphome_wake) >=
#endif
        (int)(sizeof(config) - length))
        return LE_IO;
    if (!c->config_path[0])
        return LE_OK;
    if(config_write_atomic(c->config_path, config, strlen(config)))return LE_IO;
    c->wake_config_dirty=0;return LE_OK;
}
/* Where audiod plays samples from; the UI offers whatever lives here. */
#ifndef LE_SOUND_DIR
#define LE_SOUND_DIR "/usr/local/share/libreecho/sounds"
#endif

/*
 * A curated rotation list: comma-separated sound names, in play order.
 *
 * Names are restricted to the same shape audiod already accepts for a sample
 * -- letters, digits, dash, underscore -- because the name becomes a path
 * under the sounds directory. Anything with a slash or a dot would let a
 * setting reach outside it, so the list is rejected whole rather than
 * sanitised piecemeal.
 *
 * An empty list is valid. It means every sound has been switched off, which
 * is a choice a user is entitled to make, and the button falls back to
 * flashing the ring without playing anything.
 */
static int button_sound_list_valid(const char *list)
{
    size_t run = 0;

    if (!list)
        return 0;
    if (strlen(list) >= 192)
        return 0;
    if (!list[0])
        return 1;
    for (; *list; ++list) {
        if (*list == ',') {
            if (run == 0)
                return 0;      /* empty entry: ",,", leading, or trailing comma */
            run = 0;
            continue;
        }
        if (!((*list >= 'a' && *list <= 'z') ||
              (*list >= '0' && *list <= '9') || *list == '-' || *list == '_'))
            return 0;
        if (++run > 48)
            return 0;
    }
    return run != 0;
}

/*
 * The sounds actually present on the device, so the UI can offer a list
 * rather than hard-coding the three that ship today. Read from the same
 * directory audiod plays from; anything dropped in there becomes selectable
 * without a UI change.
 */
static size_t button_sounds_available(char *out, size_t size)
{
    DIR *dir;
    struct dirent *entry;
    size_t used = 0;
    int first = 1;

    used += (size_t)snprintf(out + used, size - used, "[");
    dir = opendir(LE_SOUND_DIR);
    if (dir) {
        while ((entry = readdir(dir)) != NULL) {
            char name[64];
            size_t len = strlen(entry->d_name);

            if (len < 5 || strcmp(entry->d_name + len - 4, ".raw"))
                continue;
            if (len - 4 >= sizeof(name))
                continue;
            memcpy(name, entry->d_name, len - 4);
            name[len - 4] = 0;
            if (!button_sound_list_valid(name))
                continue;
            if (used + strlen(name) + 8 >= size)
                break;
            used += (size_t)snprintf(out + used, size - used, "%s\"%s\"",
                                     first ? "" : ",", name);
            first = 0;
        }
        closedir(dir);
    }
    used += (size_t)snprintf(out + used, size - used, "]");
    return used;
}

/*
 * Whether Spotify Connect can work at all on this image, as distinct from
 * whether it is switched on. The daemon ships in a feature payload, so an
 * image can legitimately lack it; the UI needs to say "not installed" rather
 * than offer a toggle that reports success and does nothing.
 */
static int spotify_installed(struct api_context *c)
{
    struct le_spotify_state st;

    if (le_get_spotify_state(c->backend, &st) != LE_OK)
        return 0;
    return st.installed;
}

static int spotify_enabled(struct api_context *c)
{
    struct le_spotify_state st;

    if (le_get_spotify_state(c->backend, &st) != LE_OK)
        return 0;
    return st.enabled;
}

static int button_action_valid(const char *action)
{
    return action && (!strcmp(action, "sound") || !strcmp(action, "noise") ||
                      !strcmp(action, "listen") || !strcmp(action, "playpause") ||
                      !strcmp(action, "disabled"));
}

/* A long press takes any action, or "same": no separate long press (#372). */
static int button_action_long_valid(const char *action)
{
    return action && (button_action_valid(action) || !strcmp(action, "same"));
}
/* Import: the eq keys are optional (older exports have none); present ones must be valid. */
static int eq_import_parse(const char*j,size_t n,struct eq_request*e){static const char*const keys[LE_EQ_BANDS]={"eq_bass","eq_low_mid","eq_high_mid","eq_treble"};long long boost=0;int i,found;memset(e,0,sizeof(*e));for(i=0;i<LE_EQ_BANDS;i++){found=le_eq_find_number(j,n,keys[i],&e->halves[i]);if(found<0)return -1;e->has_band[i]=found;}found=json_get_string(j,"eq_preset",e->preset,sizeof(e->preset));if(found<0||(found>0&&le_eq_preset_index(e->preset)<0))return -1;e->has_preset=found>0;found=json_get_int64_top_level(j,"boost_db",&boost);if(found<0||(found>0&&(boost<0||boost>6||!le_boost_valid((int)boost))))return -1;e->has_boost=found>0;e->boost_db=(int)boost;return 0;}
static int import_configuration(struct api_context*c,const char*j,size_t n){struct le_wake_config next_wake_config;char theme_in[16],cmode_in[16];config_wake_defaults(&next_wake_config);if(config_wake_parse(j,"wake_sensitivity",&next_wake_config))return LE_INVALID;
#ifdef LE_RADIO_API
    char radio[8]="none";int radio_field;
#endif
int theme_field=json_get_string(j,"ui_theme",theme_in,sizeof(theme_in)),cmode_field=json_get_string(j,"color_mode",cmode_in,sizeof(cmode_in));if(theme_field<0||cmode_field<0||(theme_field>0&&!ui_theme_valid(theme_in))||(cmode_field>0&&cmode_in[0]&&!color_mode_valid(cmode_in)))return LE_INVALID;char room_in[64];int room_field=json_get_string(j,"room",room_in,sizeof(room_in));if(room_field<0||(room_field>0&&!room_valid(room_in)))return LE_INVALID;struct eq_request eq;if(eq_import_parse(j,n,&eq))return LE_INVALID;char wake[LE_TEXT],hostname[LE_TEXT],short_action[32],long_action[32],button_action[24],button_action_long[24],action_sounds[192],mode[16]="none",remote_url[256]="",mac_wifi[64],mac_bt[64],canon[24];int acoustic_events,acoustic_events_field,schema,volume,gain,muted,r,g,b,brightness,button_tones,button_action_brightness,button_mute_brightness,button_tones_field,button_action_field,button_action_long_field,button_action_brightness_field,button_mute_brightness_field,action_sounds_field,visualizer_enabled=1,visualizer_field,sensitivity,ssh,api_lan,local_only,audio_retention,telemetry,crash_reports,log_hours,integrations,max_utterance,end_silence,vad_floor,noise_suppression=0,noise_suppression_field=0,mode_field,hours_field,max_field,url_field,feature_https,feature_simulation,feature_https_field,feature_simulation_field,mac_wifi_field,mac_bt_field,retention_hours=LE_AUDIO_RETENTION_DEFAULT_HOURS,max_mb=LE_AUDIO_RETENTION_DEFAULT_MAX_MB,rc,is_mock;button_tones=c->button_tones;strcpy(button_action,c->button_action);strcpy(button_action_long,c->button_action_long);button_action_brightness=(int)c->button_action_brightness;button_mute_brightness=(int)c->button_mute_brightness;snprintf(action_sounds,sizeof(action_sounds),"%s",c->button_action_sounds);button_tones_field=json_get_bool(j,"button_tones",&button_tones);button_action_field=json_get_string(j,"button_action",button_action,sizeof(button_action));button_action_long_field=json_get_string(j,"button_action_long",button_action_long,sizeof(button_action_long));button_action_brightness_field=json_get_int(j,"button_action_brightness",&button_action_brightness);button_mute_brightness_field=json_get_int(j,"button_mute_brightness",&button_mute_brightness);action_sounds_field=json_get_string(j,"button_action_sounds",action_sounds,sizeof(action_sounds));mode_field=json_get_string(j,"privacy_audio_mode",mode,sizeof(mode));hours_field=json_get_int(j,"privacy_audio_retention_hours",&retention_hours);max_field=json_get_int(j,"privacy_audio_max_mb",&max_mb);url_field=json_get_string(j,"privacy_audio_remote_url",remote_url,sizeof(remote_url));feature_https_field=json_get_bool(j,"feature_https",&feature_https);feature_simulation_field=json_get_bool(j,"feature_simulation",&feature_simulation);mac_wifi_field=json_get_string(j,"mac_wifi",mac_wifi,sizeof(mac_wifi));mac_bt_field=json_get_string(j,"mac_bt",mac_bt,sizeof(mac_bt));
#ifdef LE_RADIO_API
    radio_field=json_get_string(j,"radio",radio,sizeof(radio));
#endif
if(mode_field==0)strcpy(mode,"none");if(mode_field==0&&json_get_bool(j,"privacy_audio_retention",&audio_retention)>0&&audio_retention)strcpy(mode,"local");if(!strcmp(mode,"remote")&&!remote_url[0])return LE_INVALID;if(mode_field<0||hours_field<0||max_field<0||url_field<0||(mode_field>0&&!audio_retention_mode_valid(mode))||(hours_field>0&&!audio_retention_hours_valid(retention_hours))||(max_field>0&&!audio_retention_max_mb_valid(max_mb))||(url_field>0&&remote_url[0]&&!audio_remote_url_valid(remote_url)))return LE_INVALID;visualizer_field=json_get_bool(j,"led_visualizer_enabled",&visualizer_enabled);if(json_duplicate_key(j,n,"feature_acoustic_events")!=0)return LE_INVALID;noise_suppression_field=json_get_top_level_bool(j,n,"voice_noise_suppression",&noise_suppression);if(noise_suppression_field<0)return LE_INVALID;acoustic_events_field=json_get_top_level_bool(j,n,"feature_acoustic_events",&acoustic_events);
#ifdef LE_RADIO_API
    if(radio_field<0||(radio_field>0&&!le_api_target_radio_import_check(radio)))return LE_INVALID;
#endif
is_mock=!strcmp(le_backend_mode(c->backend),"mock");if(visualizer_field<0||acoustic_events_field<0||json_get_int(j,"schema_version",&schema)<1||schema!=1||json_get_int(j,"volume",&volume)<1||volume<0||volume>100||json_get_int(j,"microphone_gain",&gain)<1||gain<0||gain>100||json_get_bool(j,"microphone_muted",&muted)<1||json_get_int(j,"led_r",&r)<1||r<0||r>255||json_get_int(j,"led_g",&g)<1||g<0||g>255||json_get_int(j,"led_b",&b)<1||b<0||b>255||json_get_int(j,"led_brightness",&brightness)<1||brightness<0||brightness>100||json_get_string(j,"wake_word",wake,sizeof(wake))<1||!wake[0]||json_get_int(j,"wake_sensitivity",&sensitivity)<1||sensitivity<0||sensitivity>100||json_get_string(j,"hostname",hostname,sizeof(hostname))<1||(is_mock&&!api_valid_hostname(hostname))||json_get_bool(j,"ssh",&ssh)<1||json_get_bool(j,"api_lan",&api_lan)<1||json_get_string(j,"button_short",short_action,sizeof(short_action))<1||json_get_string(j,"button_long",long_action,sizeof(long_action))<1||button_tones_field<0||button_action_field<0||button_action_brightness_field<0||button_mute_brightness_field<0||action_sounds_field<0||(action_sounds_field>0&&!button_sound_list_valid(action_sounds))||(button_action_field>0&&!button_action_valid(button_action))||button_action_long_field<0||(button_action_long_field>0&&!button_action_long_valid(button_action_long))||(button_action_brightness_field>0&&(button_action_brightness<0||button_action_brightness>100))||(button_mute_brightness_field>0&&(button_mute_brightness<0||button_mute_brightness>100))||json_get_bool(j,"privacy_local_only",&local_only)<1||json_get_bool(j,"privacy_audio_retention",&audio_retention)<1||json_get_bool(j,"privacy_telemetry",&telemetry)<1||json_get_bool(j,"privacy_crash_reports",&crash_reports)<1||json_get_int(j,"privacy_log_hours",&log_hours)<1||(log_hours!=24&&log_hours!=168&&log_hours!=720)||json_get_int(j,"integrations",&integrations)<1||integrations<0||integrations>127||json_get_int(j,"stt_max_utterance_ms",&max_utterance)<1||!stt_max_utterance_valid(max_utterance)||json_get_int(j,"stt_end_silence_ms",&end_silence)<1||!stt_end_silence_valid(end_silence)||json_get_int(j,"stt_vad_floor_rms",&vad_floor)<1||!stt_vad_floor_valid(vad_floor)||feature_https_field<1||feature_simulation_field<1||mac_wifi_field<1||mac_bt_field<1||(mac_wifi_field>0&&mac_wifi[0]&&!mac_override_valid(mac_wifi,canon,sizeof(canon)))||(mac_bt_field>0&&mac_bt[0]&&!mac_override_valid(mac_bt,canon,sizeof(canon))))return LE_INVALID;
/* Snapshot live backend and context state so a failed setter or save rolls back instead of leaving the device half-imported. */
struct le_audio_state prev_audio;struct le_led_state prev_led;struct le_wake_word_state prev_wake;int have_audio=!le_get_audio_state(c->backend,&prev_audio),have_led=!le_get_led_state(c->backend,&prev_led),have_wake=!le_get_wake_word_state(c->backend,&prev_wake);struct api_context *saved=malloc(sizeof(*saved));if(!saved)return LE_IO;*saved=*c;
/* Apply engine before its sensitivity; legacy imports select ExecuTorch. */
if(strcmp(next_wake_config.wake_engine,c->wake_config.wake_engine)&&(rc=le_set_wake_engine(c->backend,next_wake_config.wake_engine)))goto rollback;
c->wake_config=next_wake_config;c->wake_config_dirty=1;
if((rc=le_set_wake_word(c->backend,wake))||(rc=le_set_wake_word_sensitivity(c->backend,sensitivity))||(rc=le_set_volume(c->backend,volume))||(rc=le_set_microphone_gain(c->backend,gain))||(rc=le_set_microphone_muted(c->backend,muted))||(rc=le_set_led_colour(c->backend,(uint8_t)r,(uint8_t)g,(uint8_t)b))||(rc=le_set_led_brightness(c->backend,brightness))||(rc=le_set_led_visualizer_enabled(c->backend,visualizer_enabled))||(is_mock&&(rc=le_set_hostname(c->backend,hostname)))||(eq_request_any(&eq)&&(rc=eq_request_apply(c,&eq))))goto rollback;
c->net_ssh=ssh;c->net_api_lan=api_lan;{int discoverable;if(json_get_bool(j,"discoverable",&discoverable)==1)c->discoverable=discoverable?1:0;if(json_get_bool(j,"nearest_answers",&discoverable)==1)c->nearest_answers=discoverable?1:0;}c->privacy_local_only=local_only;c->privacy_audio_retention=strcmp(mode,"none")!=0;snprintf(c->privacy_audio_mode,sizeof(c->privacy_audio_mode),"%s",mode);c->privacy_audio_retention_hours=retention_hours;c->privacy_audio_max_mb=max_mb;snprintf(c->privacy_audio_remote_url,sizeof(c->privacy_audio_remote_url),"%s",remote_url);c->privacy_telemetry=telemetry;c->privacy_crash_reports=crash_reports;{int active_ping;if(json_get_bool(j,"privacy_active_ping",&active_ping)==1)c->privacy_active_ping=active_ping;}c->privacy_log_hours=log_hours;
/* Bits 0 and 8/16/32/64 only mean the matching service is running: their
 * handlers start the voice pipeline, Bluetooth, AirPlay, Spotify or Sendspin
 * as well as setting the bit. Import cannot run those transitions, and it
 * does not import voice_pipeline_mode, so a real backend keeps its own bits
 * instead of claiming an integration whose service it never started. The
 * mock backend simulates the services, so it takes the file's value. */
if(!is_mock)c->integrations=(c->integrations&(1u|8u|16u|32u|64u))|((unsigned)integrations&~(1u|8u|16u|32u|64u));else c->integrations=(unsigned)integrations;
if(acoustic_events_field>0)c->feature_acoustic_events=acoustic_events;c->stt_max_utterance_ms=max_utterance;c->stt_end_silence_ms=end_silence;c->stt_vad_floor_rms=vad_floor;if(noise_suppression_field>0)c->voice_noise_suppression=noise_suppression?1:0;c->feature_https=feature_https;c->feature_simulation=feature_simulation;if(is_mock&&mac_wifi_field>0){if(!mac_wifi[0])c->mac_wifi[0]=0;else if(mac_override_valid(mac_wifi,canon,sizeof(canon)))snprintf(c->mac_wifi,sizeof(c->mac_wifi),"%s",canon);}if(is_mock&&mac_bt_field>0){if(!mac_bt[0])c->mac_bt[0]=0;else if(mac_override_valid(mac_bt,canon,sizeof(canon)))snprintf(c->mac_bt,sizeof(c->mac_bt),"%s",canon);}strcpy(c->button_short,short_action);strcpy(c->button_long,long_action);if(button_tones_field>0)c->button_tones=button_tones;if(button_action_field>0)strcpy(c->button_action,button_action);if(button_action_long_field>0)strcpy(c->button_action_long,button_action_long);if(button_action_brightness_field>0)c->button_action_brightness=(unsigned)button_action_brightness;if(button_mute_brightness_field>0)c->button_mute_brightness=(unsigned)button_mute_brightness;if(action_sounds_field>0)snprintf(c->button_action_sounds,sizeof(c->button_action_sounds),"%s",action_sounds);if(theme_field>0)strcpy(c->ui_theme,theme_in);if(cmode_field>0)strcpy(c->color_mode,cmode_in);if(room_field>0)snprintf(c->room,sizeof(c->room),"%s",room_in);
#ifdef LE_RADIO_API
    if(radio_field>0)le_api_target_radio_import_apply(c,radio);
#endif
rc=persist_configuration(c);if(!rc){free(saved);return LE_OK;}
rollback:
if(strcmp(c->wake_config.wake_engine,saved->wake_config.wake_engine))(void)le_set_wake_engine(c->backend,saved->wake_config.wake_engine);*c=*saved;free(saved);if(have_wake&&prev_wake.wake_word[0]){(void)le_set_wake_word(c->backend,prev_wake.wake_word);(void)le_set_wake_word_sensitivity(c->backend,prev_wake.sensitivity);}if(have_audio){(void)le_set_volume(c->backend,prev_audio.volume);(void)le_set_microphone_gain(c->backend,prev_audio.microphone_gain);(void)le_set_microphone_muted(c->backend,prev_audio.muted);if(eq_request_any(&eq)){(void)le_set_owner_eq(c->backend,prev_audio.eq_preset[0]?prev_audio.eq_preset:"flat",prev_audio.eq_halves);(void)le_set_speaker_boost(c->backend,prev_audio.boost_db);}}if(have_led){(void)le_set_led_colour(c->backend,prev_led.current.r,prev_led.current.g,prev_led.current.b);(void)le_set_led_brightness(c->backend,prev_led.current.brightness);(void)le_set_led_visualizer_enabled(c->backend,prev_led.visualizer_enabled);}return rc;}
/* Settings copy (#449). The device the owner is on reads the values of the chosen groups and sends them to one paired device as a signed "settings-copy" packet (peer_settings.h lists the keys). The receiver validates every key before it changes anything, and applies only the keys it knows, so identity, network and secrets never move. */
#define LE_SETTINGS_FANOUT_MS 3000
enum { I_WAKE_SENS, I_VOLUME, I_GAIN, I_MAX_UTT, I_END_SIL, I_VAD, I_LED, I_ACTION_BRIGHT, I_MUTE_BRIGHT, I_COUNT };
static const struct { const char *key; int lo, hi; int (*valid)(int); } settings_ints[I_COUNT] = {
    [I_WAKE_SENS] = {"wake_sensitivity", 0, 100, NULL},
    [I_VOLUME] = {"volume", 0, 100, NULL},
    [I_GAIN] = {"microphone_gain", 0, 100, NULL},
    [I_MAX_UTT] = {"stt_max_utterance_ms", 0, 0, stt_max_utterance_valid},
    [I_END_SIL] = {"stt_end_silence_ms", 0, 0, stt_end_silence_valid},
    [I_VAD] = {"stt_vad_floor_rms", 0, 0, stt_vad_floor_valid},
    [I_LED] = {"led_brightness", 0, 100, NULL},
    [I_ACTION_BRIGHT] = {"button_action_brightness", 0, 100, NULL},
    [I_MUTE_BRIGHT] = {"button_mute_brightness", 0, 100, NULL}
};
struct settings_copy { int has[I_COUNT], v[I_COUNT]; int has_wake, has_ha, has_vis, vis; char wake[64], ha[200]; struct eq_request eq; };
static int settings_int_add(char *b, size_t cap, size_t *used, const char *key, int value)
{
    int n = snprintf(b + *used, cap - *used, "%s\"%s\":%d", *used > 1 ? "," : "", key, value);
    if (n < 0 || (size_t)n >= cap - *used) return -1;
    *used += (size_t)n;
    return 0;
}
static int settings_text_add(char *b, size_t cap, size_t *used, const char *key, const char *value)
{
    char esc[512];
    int n;
    json_escape(esc, sizeof esc, value);
    n = snprintf(b + *used, cap - *used, "%s\"%s\":\"%s\"", *used > 1 ? "," : "", key, esc);
    if (n < 0 || (size_t)n >= cap - *used) return -1;
    *used += (size_t)n;
    return 0;
}
static int settings_bool_add(char *b, size_t cap, size_t *used, const char *key, int value)
{
    int n = snprintf(b + *used, cap - *used, "%s\"%s\":%s", *used > 1 ? "," : "", key, value ? "true" : "false");
    if (n < 0 || (size_t)n >= cap - *used) return -1;
    *used += (size_t)n;
    return 0;
}
/* The owner equaliser and boost as flat copy keys (eq_preset, eq_bass..eq_treble, boost_db). */
static int settings_eq_add(char *b, size_t cap, size_t *used, const struct le_audio_state *a)
{
    static const char *const keys[LE_EQ_BANDS] = {"eq_bass", "eq_low_mid", "eq_high_mid", "eq_treble"};
    static const int flat[LE_EQ_BANDS] = {0, 0, 0, 0};
    const int *h = le_eq_valid_halves(a->eq_halves) ? a->eq_halves : flat;
    const char *preset = le_eq_canonical_preset(a->eq_preset[0] ? a->eq_preset : "flat", h);
    char v[16];
    int i, n;
    if (!preset) preset = le_eq_is_flat(h) ? "flat" : "custom";
    if (settings_text_add(b, cap, used, "eq_preset", preset)) return -1;
    for (i = 0; i < LE_EQ_BANDS; i++) {
        if (le_eq_format_db(v, sizeof v, h[i], 0) < 0) return -1;
        n = snprintf(b + *used, cap - *used, ",\"%s\":%s", keys[i], v);
        if (n < 0 || (size_t)n >= cap - *used) return -1;
        *used += (size_t)n;
    }
    return settings_int_add(b, cap, used, "boost_db", le_boost_valid(a->boost_db) ? a->boost_db : 0);
}
/* Sender: the values this device holds for the chosen groups, as a flat JSON object ("{}" when none). Returns the length, or -1. */
static int settings_copy_body(struct api_context *c, unsigned groups, char *b, size_t cap)
{
    struct le_audio_state a;
    struct le_led_state l;
    struct le_wake_word_state w;
    size_t used = 1;
    if (cap < 4) return -1;
    b[0] = '{';
    b[1] = 0;
    if (groups & LE_SETTINGS_VOICE) {
        if (le_get_wake_word_state(c->backend, &w)
            || settings_text_add(b, cap, &used, "wake_word", w.wake_word)
            || settings_int_add(b, cap, &used, "wake_sensitivity", w.sensitivity)
            || settings_int_add(b, cap, &used, "stt_max_utterance_ms", c->stt_max_utterance_ms)
            || settings_int_add(b, cap, &used, "stt_end_silence_ms", c->stt_end_silence_ms)
            || settings_int_add(b, cap, &used, "stt_vad_floor_rms", c->stt_vad_floor_rms))
            return -1;
    }
    if (groups & LE_SETTINGS_AUDIO) {
        if (le_get_audio_state(c->backend, &a)
            || settings_int_add(b, cap, &used, "volume", a.volume)
            || settings_int_add(b, cap, &used, "microphone_gain", a.microphone_gain)
            || settings_eq_add(b, cap, &used, &a))
            return -1;
    }
    if ((groups & LE_SETTINGS_HA) && c->home_assistant_url[0]
        && settings_text_add(b, cap, &used, "home_assistant_url", c->home_assistant_url))
        return -1;
    if (groups & LE_SETTINGS_LED) {
        if (le_get_led_state(c->backend, &l)
            || settings_int_add(b, cap, &used, "led_brightness", l.current.brightness)
            || settings_bool_add(b, cap, &used, "led_visualizer_enabled", l.visualizer_enabled)
            || settings_int_add(b, cap, &used, "button_action_brightness", c->button_action_brightness)
            || settings_int_add(b, cap, &used, "button_mute_brightness", c->button_mute_brightness))
            return -1;
    }
    if (used + 2 > cap) return -1;
    b[used] = '}';
    b[used + 1] = 0;
    return (int)used + 1;
}
/* Receiver: every member is checked before anything is applied. Keys outside the copy list are ignored; a bad value for a listed key refuses the whole packet. */
static int settings_parse(const char *body, size_t blen, struct settings_copy *s)
{
    struct json_member m[LE_SETTINGS_KEYS_MAX];
    size_t count = 0, i, k;
    char key[LE_SETTINGS_KEY_MAX];
    memset(s, 0, sizeof *s);
    if (json_object_members(body, blen, m, LE_SETTINGS_KEYS_MAX, &count) < 0) return -1;
    for (i = 0; i < count; i++) {
        const char *v = m[i].value;
        size_t vl = m[i].value_len;
        if (m[i].name_len >= sizeof key) continue;
        memcpy(key, m[i].name, m[i].name_len);
        key[m[i].name_len] = 0;
        if (!le_settings_key_group(key)) continue;
        if (!strcmp(key, "wake_word")) {
            if (json_string_span(v, vl, s->wake, sizeof s->wake) < 1 || !s->wake[0]) return -1;
            s->has_wake = 1;
            continue;
        }
        if (!strcmp(key, "home_assistant_url")) {
            if (json_string_span(v, vl, s->ha, sizeof s->ha) < 1 || !home_assistant_url_valid(s->ha)) return -1;
            s->has_ha = 1;
            continue;
        }
        if (!strcmp(key, "led_visualizer_enabled")) {
            if (json_bool_span(v, vl, &s->vis) < 1) return -1;
            s->has_vis = 1;
            continue;
        }
        {
            int eq = eq_flat_member(m[i].name, m[i].name_len, v, vl, &s->eq);
            if (eq < 0) return -1;
            if (eq > 0) continue;
        }
        for (k = 0; k < I_COUNT && strcmp(key, settings_ints[k].key); k++) ;
        if (k == I_COUNT || json_int_span(v, vl, &s->v[k]) < 1) return -1;
        if (settings_ints[k].valid ? !settings_ints[k].valid(s->v[k]) : (s->v[k] < settings_ints[k].lo || s->v[k] > settings_ints[k].hi)) return -1;
        s->has[k] = 1;
    }
    return 0;
}
static int settings_ok(int rc) { return rc == LE_NOT_SUPPORTED ? LE_OK : rc; }
static int settings_apply(struct api_context *c, const struct settings_copy *s)
{
    int rc = LE_OK;
    if (s->has_wake && (rc = settings_ok(le_set_wake_word(c->backend, s->wake)))) return rc;
    if (s->has[I_WAKE_SENS] && (rc = settings_ok(le_set_wake_word_sensitivity(c->backend, s->v[I_WAKE_SENS])))) return rc;
    if (s->has[I_VOLUME] && (rc = settings_ok(le_set_volume(c->backend, s->v[I_VOLUME])))) return rc;
    if (s->has[I_GAIN] && (rc = settings_ok(le_set_microphone_gain(c->backend, s->v[I_GAIN])))) return rc;
    if (s->has[I_LED] && (rc = settings_ok(le_set_led_brightness(c->backend, s->v[I_LED])))) return rc;
    if (s->has_vis && (rc = settings_ok(le_set_led_visualizer_enabled(c->backend, s->vis)))) return rc;
    if (eq_request_any(&s->eq) && (rc = settings_ok(eq_request_apply(c, &s->eq)))) return rc;
    if(s->has[I_WAKE_SENS]){wake_config_refresh(c);if(!strcmp(c->wake_config.wake_engine,"microwakeword"))c->wake_config.microwakeword_sensitivity=s->v[I_WAKE_SENS];else c->wake_config.executorch_sensitivity=s->v[I_WAKE_SENS];c->configured_wake_sensitivity=s->v[I_WAKE_SENS];c->wake_config_dirty=1;}
    if (s->has[I_MAX_UTT]) c->stt_max_utterance_ms = s->v[I_MAX_UTT];
    if (s->has[I_END_SIL]) c->stt_end_silence_ms = s->v[I_END_SIL];
    if (s->has[I_VAD]) c->stt_vad_floor_rms = s->v[I_VAD];
    if (s->has[I_ACTION_BRIGHT]) c->button_action_brightness = s->v[I_ACTION_BRIGHT];
    if (s->has[I_MUTE_BRIGHT]) c->button_mute_brightness = s->v[I_MUTE_BRIGHT];
    if (s->has_ha) snprintf(c->home_assistant_url, sizeof c->home_assistant_url, "%s", s->ha);
    return persist_configuration(c);
}
/* Member side: a sealed "settings-copy" packet, verified, validated and applied once. */
static void peer_settings(struct api_context *c, const struct api_request *q, struct api_response *r)
{
    const char *body = NULL;
    size_t blen = 0;
    struct settings_copy s;
    int rc;
    peer_key_ready(c);
    if (!c->peer_key.set) {
        out(r, 409, "{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_paired\",\"message\":\"This device is not paired with other devices\"}}");
        return;
    }
    if (le_peer_open(&c->peer_key, &c->peer_replay, (long long)time(NULL), LE_GROUP_COMMAND_WINDOW_S, LE_SETTINGS_COPY_TYPE, q->body, q->body_len, &body, &blen) != LE_PEER_OK) {
        api_log(c, "warning", "Refused a settings copy that did not verify");
        out(r, 401, "{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_verified\",\"message\":\"The settings copy did not verify with this device's key\"}}");
        return;
    }
    if (settings_parse(body, blen, &s)) {
        err(r, 400, LE_INVALID, "The settings copy holds a value this device does not accept");
        return;
    }
    rc = settings_apply(c, &s);
    if (rc) {
        err(r, rc == LE_INVALID ? 400 : 503, rc, "The settings could not be applied");
        return;
    }
    api_log(c, "info", "Settings copied from a paired device");
    ok(r, "{\"applied\":true}");
}
/* Owner side: POST /api/v1/network/settings/copy {"address","port","voice","audio","ha","led"}. */
static void settings_copy_json(struct api_context *c, const struct api_request *q, struct api_response *r)
{
    static const char *names[] = {"voice", "audio", "ha", "led"};
    char address[32], body[LE_SETTINGS_BODY_MAX], packet[LE_PEER_HEADER_MAX + LE_SETTINGS_BODY_MAX + 16], reply[1024], nonce[LE_PEER_NONCE_HEX + 1], list[32], data[256];
    struct in_addr a;
    int port = 0, flag = 0, status = 0, wire = 0, applied_here = 0, n;
    unsigned groups = LE_SETTINGS_NONE;
    size_t i, used = 0;
    const char *result = "unreachable";
    peer_key_ready(c);
    if (!c->peer_key.set) {
        err(r, 409, LE_BUSY, "Pair this device with the other device before copying settings");
        return;
    }
    if (json_get_string(q->body, "address", address, sizeof address) < 1 || inet_pton(AF_INET, address, &a) != 1 || json_get_int(q->body, "port", &port) < 1 || port < 1 || port > 65535) {
        err(r, 400, LE_INVALID, "A device needs an IPv4 address and a port");
        return;
    }
    for (i = 0; i < sizeof names / sizeof names[0]; i++) {
        int rc = json_get_bool(q->body, names[i], &flag);
        if (rc < 0) {
            err(r, 400, LE_INVALID, "Each settings group must be true or false");
            return;
        }
        if (rc == 1 && flag) groups |= le_settings_group_from_name(names[i]);
    }
    if (!groups) {
        err(r, 400, LE_INVALID, "Choose at least one settings group");
        return;
    }
    if (own_ipv4(address) && port == c->http_port) {
        err(r, 400, LE_INVALID, "Choose another device; this device already has these settings");
        return;
    }
    if (settings_copy_body(c, groups, body, sizeof body) < 0) {
        err(r, 503, LE_IO, "The settings could not be read");
        return;
    }
    if (!strcmp(body, "{}")) {
        err(r, 409, LE_INVALID, "The chosen groups have no settings to copy");
        return;
    }
    if (le_peer_nonce(nonce) || (wire = le_peer_seal(&c->peer_key, LE_SETTINGS_COPY_TYPE, (long long)time(NULL), nonce, body, strlen(body), packet, sizeof packet)) <= 0) {
        err(r, 503, LE_IO, "The settings copy could not be sent");
        return;
    }
    if (!le_peer_post(address, (unsigned)port, "/api/v1/peer/settings", packet, (size_t)wire, LE_SETTINGS_FANOUT_MS, &status, reply, sizeof reply)) {
        if (status == 200 && json_get_bool(reply, "applied", &applied_here) > 0 && applied_here) result = "applied";
        else if (status == 401 || status == 404 || status == 409) result = "unpaired";
        else result = "failed";
    }
    list[0] = 0;
    for (i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (!(groups & le_settings_group_from_name(names[i]))) continue;
        n = snprintf(list + used, sizeof list - used, "%s%s", used ? "," : "", names[i]);
        if (n < 0 || (size_t)n >= sizeof list - used) break;
        used += (size_t)n;
    }
    api_log(c, "info", "Settings copy sent to a paired device");
    n = snprintf(data, sizeof data, "{\"result\":\"%s\",\"groups\":\"%s\",\"address\":\"%s\",\"port\":%d}", result, list, address, port);
    if (n < 0 || (size_t)n >= sizeof data) {
        err(r, 503, LE_IO, "The settings copy could not be reported");
        return;
    }
    ok(r, data);
}
/* Broadcast (#412, first slice). The owner speaks a short text on every paired device, or on one chosen device, as a signed "announcement" packet (peer_announce.h). A member speaks it once the packet verifies; the text is the only thing it takes from the packet. */
#define LE_BROADCAST_FANOUT_MS 3000
#define LE_BROADCAST_TEXT_BYTES 512
#define LE_BROADCAST_DATA_BYTES 8192
/* This device's own announcement path, with the same result words as a remote device. */
static const char *announce_here(struct api_context *c, const char *text)
{
    int rc = le_announce(c->backend, text);
    return rc == LE_OK ? "applied" : rc == LE_NOT_SUPPORTED ? "not_supported" : "failed";
}
/* One signed announcement to one remote device. Returns applied, not_supported, unpaired, failed or unreachable. */
static const char *announce_to(struct api_context *c, const char *address, unsigned port, const char *text, long long deadline)
{
    char packet[LE_PEER_HEADER_MAX + LE_ANNOUNCE_TEXT_MAX + 16], reply[512], nonce[LE_PEER_NONCE_HEX + 1];
    int status = 0, wire = 0, spoken = 0;
    long long left;
    if (own_ipv4(address) && port == (unsigned)c->http_port) return announce_here(c, text);
    left = deadline - group_now_ms();
    if (left <= 0 || le_peer_nonce(nonce) || (wire = le_peer_seal(&c->peer_key, LE_ANNOUNCE_TYPE, (long long)time(NULL), nonce, text, strlen(text), packet, sizeof packet)) <= 0) return "unreachable";
    if (le_peer_post(address, port, "/api/v1/peer/announce", packet, (size_t)wire, (int)left, &status, reply, sizeof reply)) return "unreachable";
    if (status == 200 && json_get_bool(reply, "spoken", &spoken) > 0 && spoken) return "applied";
    if (status == 501) return "not_supported";
    if (status == 401 || status == 404 || status == 409) return "unpaired";
    return "failed";
}
/* Member side: a sealed "announcement" packet, verified and spoken once. */
static void peer_announce(struct api_context *c, const struct api_request *q, struct api_response *r)
{
    const char *body = NULL;
    size_t blen = 0;
    char text[LE_ANNOUNCE_TEXT_MAX + 1];
    int rc;
    peer_key_ready(c);
    if (!c->peer_key.set) {
        out(r, 409, "{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_paired\",\"message\":\"This device is not paired with other devices\"}}");
        return;
    }
    if (le_peer_open(&c->peer_key, &c->peer_replay, (long long)time(NULL), LE_GROUP_COMMAND_WINDOW_S, LE_ANNOUNCE_TYPE, q->body, q->body_len, &body, &blen) != LE_PEER_OK) {
        api_log(c, "warning", "Refused an announcement that did not verify");
        out(r, 401, "{\"ok\":false,\"data\":null,\"error\":{\"code\":\"not_verified\",\"message\":\"The announcement did not verify with this device's key\"}}");
        return;
    }
    if (!le_announce_body_valid(body, blen)) {
        err(r, 400, LE_INVALID, "The announcement text is not valid");
        return;
    }
    memcpy(text, body, blen);
    text[blen] = 0;
    rc = le_announce(c->backend, text);
    if (rc) {
        err(r, rc == LE_NOT_SUPPORTED ? 501 : 503, rc, "This device could not speak the announcement");
        return;
    }
    api_log(c, "info", "Announcement from a paired device spoken");
    ok(r, "{\"spoken\":true}");
}
/* Owner side: POST /api/v1/network/broadcast {"text", "address"?, "port"?}. With an address the text goes to that one device. Without one it goes to every paired device found on the LAN and is spoken here too. Devices of another house, and devices that are off, are skipped or reported. */
static void broadcast_json(struct api_context *c, const struct api_request *q, struct api_response *r)
{
    char text[LE_BROADCAST_TEXT_BYTES], address[32], data[LE_BROADCAST_DATA_BYTES], name[160];
    struct sockaddr_in dest;
    struct le_peer list[LE_PEERS_MAX];
    int self[LE_PEERS_MAX], trust[LE_PEERS_MAX], truncated = 0, have_dest, have_address, port = 0, cnt, n, sent = 0, applied = 0, skipped = 0;
    size_t i, used = 0;
    long long deadline;
    const char *result;
    struct in_addr a;
    peer_key_ready(c);
    if (!c->peer_key.set) {
        err(r, 409, LE_BUSY, "Pair this device with the others before sending announcements");
        return;
    }
    if (json_get_string(q->body, "text", text, sizeof text) < 1 || !le_announce_body_valid(text, strlen(text))) {
        err(r, 400, LE_INVALID, "Announcement text must be 1 to 240 characters with no control characters");
        return;
    }
    have_address = json_get_string(q->body, "address", address, sizeof address);
    if (have_address < 0) {
        err(r, 400, LE_INVALID, "The address is not valid");
        return;
    }
    deadline = group_now_ms();
    if (deadline < 0) {
        err(r, 503, LE_IO, "The announcement could not be sent");
        return;
    }
    deadline += LE_BROADCAST_FANOUT_MS;
    if (have_address > 0) {
        if (inet_pton(AF_INET, address, &a) != 1 || json_get_int(q->body, "port", &port) < 1 || port < 1 || port > 65535) {
            err(r, 400, LE_INVALID, "A device needs an IPv4 address and a port");
            return;
        }
        result = announce_to(c, address, (unsigned)port, text, deadline);
        sent = 1;
        applied = !strcmp(result, "applied");
        n = snprintf(data, sizeof data, "{\"text_length\":%zu,\"this_device\":\"not_included\",\"devices\":[{\"address\":\"%s\",\"port\":%d,\"result\":\"%s\"}],\"sent\":%d,\"applied\":%d,\"skipped\":0,\"truncated\":false}", strlen(text), address, port, result, sent, applied);
    } else {
        have_dest = peers_destination(&dest);
        cnt = le_peers_browse(have_dest ? &dest : NULL, LE_PEERS_BROWSE_MS, list, LE_PEERS_MAX, &truncated);
        if (cnt < 0) {
            err(r, 503, LE_IO, "The local network could not be searched");
            return;
        }
        for (i = 0; i < (size_t)cnt; i++) self[i] = peer_is_self(c, &list[i]);
        le_peer_verify_all(&c->peer_key, list, (size_t)cnt, self, LE_PEER_VERIFY_MS, trust);
        result = announce_here(c, text);
        n = snprintf(data, sizeof data, "{\"text_length\":%zu,\"this_device\":\"%s\",\"devices\":[", strlen(text), result);
        if (n < 0 || (size_t)n >= sizeof data) goto overflow;
        used = (size_t)n;
        for (i = 0; i < (size_t)cnt; i++) {
            if (self[i]) continue;
            if (trust[i] != LE_PEER_TRUST_PAIRED) { skipped++; continue; }
            result = announce_to(c, list[i].address, list[i].port, text, deadline);
            sent++;
            if (!strcmp(result, "applied")) applied++;
            json_escape(name, sizeof name, list[i].name);
            n = snprintf(data + used, sizeof data - used, "%s{\"name\":\"%s\",\"address\":\"%s\",\"port\":%u,\"result\":\"%s\"}", sent > 1 ? "," : "", name, list[i].address, list[i].port, result);
            if (n < 0 || (size_t)n >= sizeof data - used) goto overflow;
            used += (size_t)n;
        }
        n = snprintf(data + used, sizeof data - used, "],\"sent\":%d,\"applied\":%d,\"skipped\":%d,\"truncated\":%s}", sent, applied, skipped, truncated ? "true" : "false");
    }
    if (n < 0 || (size_t)n >= sizeof data) goto overflow;
    api_log(c, "info", "Announcement sent to paired devices");
    ok(r, data);
    return;
overflow:
    err(r, 503, LE_IO, "The announcement could not be reported");
}
static int read_central_logs(char lines[LE_MAX_LOGS][LE_LOGD_MSG_MAX],size_t*count){FILE*f;char line[LE_LOGD_MSG_MAX],ordered[LE_MAX_LOGS][LE_LOGD_MSG_MAX];size_t next=0,total=0;if(!count)return 0;*count=0;f=fopen(LE_LOGD_FILE,"r");if(!f)return 0;while(fgets(line,sizeof(line),f)){size_t n=strlen(line);if(n&&line[n-1]=='\n')line[n-1]=0;memcpy(lines[next%LE_MAX_LOGS],line,sizeof(lines[0]));next++;if(total<LE_MAX_LOGS)total++;}fclose(f);if(total){size_t i,first=next-total;for(i=0;i<total;i++){memcpy(ordered[i],lines[(first+i)%LE_MAX_LOGS],sizeof(ordered[i]));}for(i=0;i<total;i++)memcpy(lines[i],ordered[i],sizeof(lines[i]));*count=total;}return *count>0;}
static void logs_json(struct api_context*c,struct api_response*r){char central[LE_MAX_LOGS][LE_LOGD_MSG_MAX],message[256],escaped[512],level[16],service[32];size_t central_count=0,first,i,n=0;int timestamp,boot_seconds;int from_central=read_central_logs(central,&central_count);n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"{\"ok\":true,\"data\":{\"entries\":[");if(from_central){for(i=0;i<central_count&&n<sizeof(r->body)-500;i++){timestamp=0;boot_seconds=0;level[0]=0;service[0]=0;message[0]=0;json_get_int(central[i],"ts",&timestamp);json_get_int(central[i],"boot_seconds",&boot_seconds);json_get_string(central[i],"level",level,sizeof(level));json_get_string(central[i],"service",service,sizeof(service));json_get_string(central[i],"msg",message,sizeof(message));if(service[0]&&strncmp(message,service,strlen(service))){char prefixed[256];snprintf(prefixed,sizeof(prefixed),"%s: %s",service,message);strncpy(message,prefixed,sizeof(message)-1);message[sizeof(message)-1]=0;}json_escape(escaped,sizeof(escaped),message);n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"%s{\"timestamp\":%d,\"boot_seconds\":%d,\"level\":\"%s\",\"message\":\"%s\"}",i?",":"",timestamp,boot_seconds,level[0]?level:"INFO",escaped);}}else{first=c->log_next-c->log_count;for(i=0;i<c->log_count&&n<sizeof(r->body)-500;i++)n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"%s%s",i?",":"",c->logs[(first+i)%LE_MAX_LOGS]);}n+=(size_t)snprintf(r->body+n,sizeof(r->body)-n,"],\"source\":\"%s\",\"bounded\":true,\"capacity\":%d},\"error\":null}",from_central?"central-file":"web-memory",LE_MAX_LOGS);r->status=200;strcpy(r->type,"application/json; charset=utf-8");r->length=n;}
static void logs_stream_json(struct api_context*c,struct api_response*r){const char*prefix="event: logs\ndata: ",*suffix="\n\n";size_t prefix_len=strlen(prefix),suffix_len=strlen(suffix),n;logs_json(c,r);if(r->status!=200)return;if(r->length>sizeof(r->body)-prefix_len-suffix_len-1){err(r,503,LE_IO,"Log stream is too large");return;}n=r->length;memmove(r->body+prefix_len,r->body,n);memcpy(r->body,prefix,prefix_len);memcpy(r->body+prefix_len+n,suffix,suffix_len);r->length=prefix_len+n+suffix_len;r->body[r->length]=0;strcpy(r->type,"text/event-stream; charset=utf-8");}
static int service_ready(const char*pidfile,const char*socket_path){FILE*f;long pid=0;int pid_ok=0,socket_ok=0;struct stat st;if(pidfile){f=fopen(pidfile,"r");if(f){if(fscanf(f,"%ld",&pid)==1&&pid>1)pid_ok=kill((pid_t)pid,0)==0;fclose(f);}}/* The readiness predicate must reject a stale regular file left at the socket path (init/libreecho-web.init uses -S). */if(socket_path)socket_ok=lstat(socket_path,&st)==0&&S_ISSOCK(st.st_mode);return pid_ok&&(!socket_path||socket_ok);}
/*
 * The Wyoming readiness inputs are overridable so a host test can point the
 * predicate at synthetic pidfiles, socket and listening port. The defaults are
 * the shipped device paths; every override is opt-in and empty values fall back
 * to the shipped default.
 */
static const char *esphomed_pidfile_path(void){const char*p=getenv("LIBREECHO_ESPHOMED_PIDFILE");return p&&*p?p:LE_ESPHOMED_PIDFILE;}
#include "esphome_health.h"
static int esphome_status_flag(const char *key)
{
    return le_esphome_health_default(esphomed_pidfile_path(),key);
}
static int esphome_satellite_ready(void){return esphome_status_flag("ready");}
static int esphome_satellite_connected(void){return esphome_status_flag("connected");}
static const char*time_status_path(void){const char*p=getenv("LIBREECHO_TIME_STATUS");return p&&*p?p:"/run/libreecho/time.status";}
static int time_status_value(const char*key,char*value,size_t size){FILE*f;char line[1200],*equals;size_t key_len=strlen(key);if(!size)return 0;value[0]=0;f=fopen(time_status_path(),"r");if(!f)return 0;while(fgets(line,sizeof(line),f)){equals=strchr(line,'=');if(!equals)continue;if((size_t)(equals-line)!=key_len||strncmp(line,key,key_len))continue;equals++;equals[strcspn(equals,"\r\n")]=0;strncpy(value,equals,size-1);value[size-1]=0;fclose(f);return 1;}fclose(f);return 0;}
static int time_status_int(const char*key,long*fallback){char value[64],*end;long parsed;if(!time_status_value(key,value,sizeof(value)))return 0;errno=0;parsed=strtol(value,&end,10);if(errno||*end)return 0;*fallback=parsed;return 1;}
/*
 * Time servers (#369). timed already prefers a persistent override at
 * ntp.conf beside the web configuration over the image's public defaults; this
 * reads and writes that file with timed's own peer rules (1-4 peers, letters,
 * digits and ".-_:") and restarts timed, which only reads its peers at start.
 * An empty list removes the override so the image defaults apply again.
 */
#define NTP_MAX_PEERS 4
#define NTP_MAX_PEER_LEN 253
static const char*ntp_defaults_path(void){const char*p=getenv("LIBREECHO_NTP_DEFAULTS");return p&&*p?p:"/etc/libreecho/ntp.conf";}
static const char*timed_init_path(void){const char*p=getenv("LIBREECHO_TIMED_INIT");return p&&*p?p:"/etc/init.d/libreecho-timed.init";}
static int ntp_path(const struct api_context*c,char*out,size_t size){const char*slash;if(!c->config_path[0]||!(slash=strrchr(c->config_path,'/')))return -1;return snprintf(out,size,"%.*s/ntp.conf",(int)(slash-c->config_path),c->config_path)<(int)size?0:-1;}
static int ntp_peer_valid(const char*p,size_t n){size_t i;if(!n||n>NTP_MAX_PEER_LEN)return 0;for(i=0;i<n;i++){unsigned char ch=(unsigned char)p[i];if(!(isalnum(ch)||ch=='.'||ch=='-'||ch=='_'||ch==':'))return 0;}return 1;}
/* Adds one peer to a comma-separated list; -1 when invalid or a fifth peer. */
static int ntp_add(const char*p,size_t n,char*csv,size_t size,int*count){size_t used=strlen(csv);if(!ntp_peer_valid(p,n)||*count>=NTP_MAX_PEERS||used+n+2>size)return -1;snprintf(csv+used,size-used,"%s%.*s",used?",":"",(int)n,p);(*count)++;return 0;}
/* timed's file format: one peer per line, optionally "server <peer>", '#' comments. Returns the peer count, or -1 when missing or invalid (timed then ignores the file). */
static int ntp_read_file(const char*path,char*csv,size_t size){FILE*f;char line[512],*s,*e;int count=0;csv[0]=0;if(!(f=fopen(path,"r")))return -1;while(fgets(line,sizeof(line),f)){for(s=line;isspace((unsigned char)*s);s++);if(!*s||*s=='#')continue;if(!strncmp(s,"server",6)&&isspace((unsigned char)s[6]))for(s+=6;isspace((unsigned char)*s);s++);for(e=s+strlen(s);e>s&&isspace((unsigned char)e[-1]);e--);if(ntp_add(s,(size_t)(e-s),csv,size,&count)){fclose(f);csv[0]=0;return -1;}}fclose(f);if(!count)csv[0]=0;return count?count:-1;}
static void ntp_json(struct api_context*c,struct api_response*r,const char*applies){char path[512],servers[1100]="",defaults[1100]="",active[1100]="",e_servers[2200],e_defaults[2200],e_active[2200];int custom=!ntp_path(c,path,sizeof(path))&&ntp_read_file(path,servers,sizeof(servers))>0;if(ntp_read_file(ntp_defaults_path(),defaults,sizeof(defaults))<0)defaults[0]=0;time_status_value("servers",active,sizeof(active));json_escape(e_servers,sizeof(e_servers),custom?servers:"");json_escape(e_defaults,sizeof(e_defaults),defaults);json_escape(e_active,sizeof(e_active),active);out(r,200,"{\"ok\":true,\"data\":{\"servers\":\"%s\",\"custom\":%s,\"defaults\":\"%s\",\"active\":\"%s\"%s%s%s},\"error\":null}",e_servers,custom?"true":"false",e_defaults,e_active,applies?",\"applies\":\"":"",applies?applies:"",applies?"\"":"");}
/* PUT {"servers": "a, b"}: commas or whitespace separate peers; "" restores the image defaults. */
static void ntp_put(struct api_context*c,const struct api_request*q,struct api_response*r){char raw[1100],csv[1100]="",path[512],file[1200],*s,*save=NULL;int count=0,n,linux=!strcmp(le_backend_mode(c->backend),"linux");size_t used=0;if(json_get_string(q->body,"servers",raw,sizeof(raw))!=1){err(r,400,LE_INVALID,"Servers must be a string of at most four host names or addresses");return;}for(s=strtok_r(raw,", \t\r\n",&save);s;s=strtok_r(NULL,", \t\r\n",&save))if(ntp_add(s,strlen(s),csv,sizeof(csv),&count)){err(r,400,LE_INVALID,"Use at most four time servers; each is a host name or address of letters, digits, dots, hyphens, underscores or colons");return;}if(ntp_path(c,path,sizeof(path))){err(r,501,LE_NOT_SUPPORTED,"Time servers cannot be stored on this device");return;}if(!count){if(unlink(path)&&errno!=ENOENT){err(r,503,LE_IO,"Time servers could not be reset");return;}}else{file[0]=0;for(s=strtok_r(csv,",",&save);s;s=strtok_r(NULL,",",&save)){n=snprintf(file+used,sizeof(file)-used,"server %s\n",s);if(n<0||(size_t)n>=sizeof(file)-used){err(r,400,LE_INVALID,"Time servers are too long");return;}used+=(size_t)n;}if(config_write_atomic(path,file,used)){err(r,503,LE_IO,"Time servers could not be saved");return;}}api_log(c,"info",count?"Custom time servers saved":"Time servers reset to defaults");
 /* timed reads its peers only at start; restart it so the change applies now. */
 if(linux&&!access(timed_init_path(),X_OK)){if(run_init_command(timed_init_path(),"restart")){err(r,503,LE_IO,"Time servers were saved but the time service could not restart; they apply at the next start");return;}ntp_json(c,r,"now");return;}ntp_json(c,r,"next-start");}
static void diagnostics_json(struct api_context*c,struct api_response*r){struct le_wake_word_state w;struct le_audio_state a;int wr=le_get_wake_word_state(c->backend,&w),muted=le_get_audio_state(c->backend,&a)==LE_OK&&a.muted;const char*wake_health=le_wake_diagnostic(&w,wr,muted,strcmp(le_backend_mode(c->backend),"linux")!=0);int linux=!strcmp(le_backend_mode(c->backend),"linux");const char*logging=linux?(service_ready("/var/run/libreecho-logd.pid",LE_LOGD_SOCK)?"ok":"degraded"):"development";const char*network=linux?(service_ready("/var/run/libreecho-networkd.pid","/run/libreecho/network.sock")?"ok":"degraded"):"development";const char*timekeeping=linux?(service_ready("/var/run/libreecho-timed.pid",NULL)?"ok":"degraded"):"development";const char*audio=linux?(service_ready("/var/run/libreecho-audiod.pid","/run/libreecho/audio.sock")?"ok":"degraded"):"development";const char*microphone=linux?(service_ready("/var/run/libreecho-micd.pid",LE_ADAPTER_MIC_SOCK)?"ok":"degraded"):"development";const char*led=linux?(service_ready("/var/run/libreecho-ledd.pid","/run/libreecho/led.sock")?"ok":"degraded"):"development";const char*bluetooth=linux?(service_ready("/var/run/libreecho-btd.pid","/run/libreecho/bluetooth.sock")?"ok":"degraded"):"development";const char*wifi=linux?(access("/sys/class/net/wlan0",F_OK)==0?"ok":"unavailable"):"development";out(r,200,"{\"ok\":true,\"data\":{\"checks\":[{\"name\":\"configuration\",\"status\":\"ok\"},{\"name\":\"backend\",\"status\":\"ok\"},{\"name\":\"central logging\",\"status\":\"%s\"},{\"name\":\"network adapter\",\"status\":\"%s\"},{\"name\":\"time synchronization\",\"status\":\"%s\"},{\"name\":\"audio adapter\",\"status\":\"%s\"},{\"name\":\"microphone adapter\",\"status\":\"%s\"},{\"name\":\"LED adapter\",\"status\":\"%s\"},{\"name\":\"Bluetooth adapter\",\"status\":\"%s\"},{\"name\":\"wlan0\",\"status\":\"%s\"},{\"name\":\"wake word\",\"status\":\"%s\"}]},\"error\":null}",logging,network,timekeeping,audio,microphone,led,bluetooth,wifi,wake_health);}
static void provenance_json(struct api_response*r){
    char components[LE_FEATURE_COMPONENTS_JSON_MAX],authority[LE_AUTHORITY_PROVENANCE_JSON_MAX],state[80],last_result[80];
    le_feature_transaction_state transaction;
    le_feature_transaction_state_read(&transaction);
    le_feature_components_json(components,sizeof(components),&transaction);
    le_authority_provenance_json(authority,sizeof(authority));
    json_escape(state,sizeof(state),transaction.state);
    json_escape(last_result,sizeof(last_result),transaction.last_result);
    out(r,200,"{\"ok\":true,\"data\":{\"os_version\":\"%s\",\"source_commit\":\"%s\",\"source_dirty\":%s,\"source_digest\":\"%s\",\"components\":%s,\"transaction_state\":\"%s\",\"last_transaction_result\":\"%s\",\"authority_provenance\":%s},\"error\":null}",
        LE_OS_VERSION_STRING,LE_SOURCE_COMMIT,
        !strcmp(LE_SOURCE_DIRTY,"1")?"true":"false",LE_SOURCE_DIGEST,
        components,state,last_result,authority);
}
static void boot_control_json(struct api_response*r){
    struct le_boot_control boot;
    char payload[LE_BOOT_CONTROL_JSON_MAX],body[LE_BOOT_CONTROL_JSON_MAX+64];
    le_boot_control_read(&boot);
    if(le_boot_control_json(payload,sizeof(payload),&boot)){err(r,503,LE_IO,"Boot diagnostics are unavailable");return;}
    snprintf(body,sizeof(body),"{\"ok\":true,\"data\":%s,\"error\":null}",payload);
    out(r,200,body);
}
static void system_json(struct api_context*c,struct api_response*r){time_t now=time(0);int valid=now>=1577836800,linux=!strcmp(le_backend_mode(c->backend),"linux");long synchronized=0,rtc_available=0,rtc_persisted=0,last_sync=0;char state[64]="unavailable",source[64],servers[1100]="",escaped_state[128],escaped_source[128],escaped_servers[2200];const char*tz;char escaped_tz[128];/* The configured zone: daemons that render local time follow it live (timezone.h); the web daemon itself is started without TZ. */timezone_sync_from_file(c);tz=c->timezone;strcpy(source,valid?"system-clock":"unset");if(linux){time_status_value("state",state,sizeof(state));time_status_value("source",source,sizeof(source));time_status_value("servers",servers,sizeof(servers));time_status_int("synchronized",&synchronized);time_status_int("rtc_available",&rtc_available);time_status_int("rtc_persisted",&rtc_persisted);time_status_int("last_sync_epoch",&last_sync);if(!rtc_available&&access("/sys/class/rtc/rtc0",F_OK)==0)rtc_available=1;}json_escape(escaped_tz,sizeof(escaped_tz),tz&&tz[0]?tz:"UTC");json_escape(escaped_state,sizeof(escaped_state),state);json_escape(escaped_source,sizeof(escaped_source),source);json_escape(escaped_servers,sizeof(escaped_servers),servers);out(r,200,"{\"ok\":true,\"data\":{\"update_channel\":\"stable\",\"ota\":{\"supported\":false,\"design\":\"A/B\",\"current_slot\":\"A\",\"inactive_slot\":\"B\",\"state\":\"idle\",\"progress\":0,\"rollback_available\":false},\"timezone\":\"%s\",\"timezone_name\":\"%s\",\"timezone_source\":\"%s\",\"boot_estimate_seconds\":null,\"ntp\":%s,\"ntp_state\":\"%s\",\"ntp_servers\":\"%s\",\"last_sync_epoch\":%ld,\"clock_valid\":%s,\"clock_source\":\"%s\",\"rtc_available\":%s,\"rtc_persisted\":%s},\"error\":null}",escaped_tz,c->timezone_name,c->timezone_source,synchronized&&valid?"true":"false",escaped_state,escaped_servers,last_sync,valid?"true":"false",escaped_source,rtc_available?"true":"false",rtc_persisted?"true":"false");}
#define LE_AUTH_FAILURE_LIMIT 5
#define LE_AUTH_FAILURE_WINDOW 60
#define LE_AUTH_BLOCK_SECONDS 60
#define api_handle api_handle_inner
static int bluetooth_append(char *buffer,size_t size,size_t*used,const char*fmt,...){va_list ap;int n;if(!buffer||!used||*used>=size)return-1;va_start(ap,fmt);n=vsnprintf(buffer+*used,size-*used,fmt,ap);va_end(ap);if(n<0||(size_t)n>=size-*used)return-1;*used+=(size_t)n;return 0;}
/* The MUSB port is dr_mode="otg", so the role is switchable at runtime through
 * the usb_role class. mediatek.c's mtk_otg_switch_set() is register writes and
 * a phy_set_mode() with no waiting, unlike musb_core's "mode" attribute, which
 * blocks until a session it cannot get and takes the ADB gadget down with it.
 * Only the role switch is safe to drive from a request. Read /sys directly, as
 * this file already does for /proc/idme and /sys/class/net. */
static int usb_role_path(char*out,size_t size){DIR*d=opendir("/sys/class/usb_role");struct dirent*e;int found=0;if(!d)return 0;while((e=readdir(d))!=NULL){if(e->d_name[0]=='.')continue;if(snprintf(out,size,"/sys/class/usb_role/%s/role",e->d_name)<(int)size)found=1;break;}closedir(d);return found;}
static int usb_role_read(char*out,size_t size){char path[192];FILE*f;size_t n;if(!usb_role_path(path,sizeof(path)))return 0;if(!(f=fopen(path,"r")))return 0;n=fread(out,1,size-1,f);fclose(f);out[n]=0;while(n&&(out[n-1]=='\n'||out[n-1]=='\r'||out[n-1]==' '))out[--n]=0;return n>0;}
static int usb_role_write(const char*role){char path[192];FILE*f;int ok;if(!usb_role_path(path,sizeof(path)))return LE_NOT_SUPPORTED;if(!(f=fopen(path,"w")))return LE_IO;ok=fprintf(f,"%s",role)>0;if(fclose(f)!=0)ok=0;return ok?LE_OK:LE_IO;}
/* Host mode removes the ADB gadget, which is this device's only shell, so the
 * kernel ring buffer becomes unreadable exactly when it matters. /dev/kmsg
 * returns one record per read() and EAGAIN once the reader has caught up, so a
 * bounded non-blocking drain retrieves it over the network instead. Records are
 * "<prio>,<seq>,<ts>,<flag>;<text>"; only the text is kept, and only the most
 * recent LE_KMSG_LINES survive the ring. */
#define LE_KMSG_LINES 80
#define LE_KMSG_TEXT 200
static void kernel_log_json(struct api_context*c,struct api_response*r){static char buf[32768];static char ring[LE_KMSG_LINES][LE_KMSG_TEXT];long got;size_t count=0,next=0,i,n=0;char*line,*save;(void)c;
 /* klogctl(SYSLOG_ACTION_READ_ALL) is what dmesg uses and returns the whole
  * ring in one call (action 3 = SYSLOG_ACTION_READ_ALL). /dev/kmsg was tried first and is not usable here: an open
  * lands on the newest record and lseek(SEEK_SET) does not rewind it on this
  * kernel, so a drain yielded exactly one line however it was called. */
 got=klogctl(3,buf,(int)sizeof(buf)-1);
 if(got<0){err(r,503,LE_NOT_SUPPORTED,"Kernel log is unavailable");return;}
 buf[got]='\0';
 for(line=strtok_r(buf,"\n",&save);line;line=strtok_r(NULL,"\n",&save)){if(!*line)continue;snprintf(ring[next%LE_KMSG_LINES],LE_KMSG_TEXT,"%s",line);next++;if(count<LE_KMSG_LINES)count++;}
 if(bluetooth_append(r->body,sizeof(r->body),&n,"{\"ok\":true,\"data\":{\"lines\":[")){err(r,503,LE_IO,"Kernel log response is too large");return;}
 for(i=next-count;i<next;i++){char esc[LE_KMSG_TEXT*2];json_escape(esc,sizeof(esc),ring[i%LE_KMSG_LINES]);if(bluetooth_append(r->body,sizeof(r->body),&n,"%s\"%s\"",i>next-count?",":"",esc))break;}
 if(bluetooth_append(r->body,sizeof(r->body),&n,"],\"count\":%u},\"error\":null}",(unsigned)count)){err(r,503,LE_IO,"Kernel log response is too large");return;}
 r->status=200;strcpy(r->type,"application/json; charset=utf-8");r->length=n;}
/* USB mass storage on the OTG port. Switching that port to host mode removes
 * the ADB gadget -- the only shell this image has -- so a drive attached to it
 * can only be inspected over the network. Find the first SCSI disk the kernel
 * enumerated, mount its first partition read-only, and list what is on it.
 * Strictly read-only: MS_RDONLY on the mount, and nothing here ever writes to
 * the drive. Bounded like the rest of this file: one disk, one partition, and
 * at most LE_USB_ENTRIES names. */
#define LE_USB_MOUNT "/run/libreecho/usb"
#define LE_USB_ENTRIES 64
#define LE_USB_PATH_MAX 255
#define LE_USB_ESCAPED_MAX (LE_USB_PATH_MAX * 6 + 1)
static int usb_disk_find(char*node,size_t node_size,char*part,size_t part_size){DIR*d=opendir("/sys/block");struct dirent*e;int found=0;if(!d)return 0;while((e=readdir(d))!=NULL){char path[256];DIR*pd;struct dirent*pe;if(strncmp(e->d_name,"sd",2))continue;snprintf(node,node_size,"%s",e->d_name);
 /* Prefer the first partition; a drive written whole-disk has none. */
 snprintf(part,part_size,"%s",e->d_name);snprintf(path,sizeof(path),"/sys/block/%s",e->d_name);if((pd=opendir(path))!=NULL){while((pe=readdir(pd))!=NULL){if(strncmp(pe->d_name,e->d_name,strlen(e->d_name)))continue;if(!pe->d_name[strlen(e->d_name)])continue;snprintf(part,part_size,"%s",pe->d_name);break;}closedir(pd);}
 found=1;break;}closedir(d);return found;}
/*
 * This image mounts no devtmpfs -- doing so hides the property area adbd
 * needs -- and init materialises block nodes only for mmcblk0*.  A
 * hot-plugged USB disk therefore has no /dev entry at all, so the mount
 * below never even reached the filesystem layer.  Create the node from the
 * major:minor sysfs already publishes.
 */
static int usb_node_ready(const char*part,const char*dev){struct stat st;char sys[160];unsigned maj=0,min=0;FILE*f;
 if(!stat(dev,&st))return 1;
 snprintf(sys,sizeof(sys),"/sys/class/block/%s/dev",part);
 f=fopen(sys,"r");if(!f)return 0;
 if(fscanf(f,"%u:%u",&maj,&min)!=2){fclose(f);return 0;}
 fclose(f);
 if(mknod(dev,S_IFBLK|0600,makedev(maj,min))&&errno!=EEXIST)return 0;
 return 1;}
static int usb_mount_record(const char*part,char*fstype,size_t fstype_size)
{
 FILE*f;char line[1024],dev_field[64],mountpoint[256],mounted_type[64],source[256];struct stat st;unsigned maj,min;char dev[64];int found=0;
 if(fstype&&fstype_size)fstype[0]='\0';
 snprintf(dev,sizeof(dev),"/dev/%s",part);
 if(stat(dev,&st)<0)return 0;
 maj=major(st.st_rdev);min=minor(st.st_rdev);
 f=fopen("/proc/self/mountinfo","r");if(!f)return 0;
 while(fgets(line,sizeof(line),f)){
  char*sep=strstr(line," - ");
  if(!sep)continue;
  if(sscanf(line,"%*u %*u %63s %*s %255s",dev_field,mountpoint)!=2)continue;
  if(strcmp(mountpoint,LE_USB_MOUNT))continue;
  if(sscanf(sep+3,"%63s %255s",mounted_type,source)!=2)continue;
  if(sscanf(dev_field,"%u:%u",&maj,&min)!=2)continue;
  if(maj==major(st.st_rdev)&&min==minor(st.st_rdev)){
   if(fstype&&fstype_size)snprintf(fstype,fstype_size,"%s",mounted_type);
   found=1;
  }
  break;
 }
 fclose(f);return found;
}
static int usb_mount_exists(void)
{
 FILE*f;char line[1024];int found=0;
 f=fopen("/proc/self/mountinfo","r");if(!f)return 0;
 while(fgets(line,sizeof(line),f)){char dev[64],mountpoint[256];if(sscanf(line,"%*u %*u %63s %*s %255s",dev,mountpoint)==2&&!strcmp(mountpoint,LE_USB_MOUNT)){found=1;break;}}
 fclose(f);return found;
}
static void usb_unmount_stale(void)
{
 if(usb_mount_exists())(void)umount(LE_USB_MOUNT);
}
static const char*usb_mount_try(const char*part)
{
 static const char*const kinds[]={"exfat","vfat","ext4"};
 char dev[64],existing[64];size_t i,j;struct stat st;
 snprintf(dev,sizeof(dev),"/dev/%s",part);
 if(!usb_node_ready(part,dev))return NULL;
 if(stat(LE_USB_MOUNT,&st))mkdir(LE_USB_MOUNT,0755);
 if(usb_mount_record(part,existing,sizeof(existing)))
  for(i=0;i<sizeof(kinds)/sizeof(kinds[0]);i++)if(!strcmp(existing,kinds[i]))return kinds[i];
 if(usb_mount_exists())usb_unmount_stale();
 for(i=0;i<sizeof(kinds)/sizeof(kinds[0]);i++){
  if(mount(dev,LE_USB_MOUNT,kinds[i],MS_RDONLY|MS_NOSUID|MS_NODEV,NULL)==0)return kinds[i];
  if(errno==EBUSY&&usb_mount_record(part,existing,sizeof(existing)))
   for(j=0;j<sizeof(kinds)/sizeof(kinds[0]);j++)if(!strcmp(existing,kinds[j]))return kinds[j];
  if(errno==EBUSY)usb_unmount_stale();
 }
 return NULL;
}
static int hexval(char ch){if(ch>='0'&&ch<='9')return ch-'0';if(ch>='a'&&ch<='f')return ch-'a'+10;if(ch>='A'&&ch<='F')return ch-'A'+10;return -1;}
/*
 * Browsing sub-directories. The query value is untrusted, so reject anything
 * that could climb out of the mount: no "..", no absolute paths, no
 * backslashes. Everything stays under LE_USB_MOUNT by construction.
 */
static int usb_relative_path_valid(const char*rel)
{
 const char*part=rel;
 while(part&&*part){
  const char*slash=strchr(part,'/');
  size_t length=slash?(size_t)(slash-part):strlen(part);
  if((length==1&&part[0]=='.')||(length==2&&part[0]=='.'&&part[1]=='.'))return 0;
  if(!slash)break;
  part=slash+1;
 }
 return 1;
}
static int usb_subpath(const char*path,char*out_rel,size_t size,char*out_full,size_t full_size)
{
 const char*q=path?strchr(path,'?'):NULL;const char*v;size_t i=0;int overflow=0;
 out_rel[0]='\0';
 if(q&&(v=strstr(q,"path="))){
  v+=5;
  while(*v&&*v!='&'){
   char ch=*v++;
   if(ch=='%'&&v[0]&&v[1]){int hi=hexval(v[0]),lo=hexval(v[1]);if(hi>=0&&lo>=0){ch=(char)((hi<<4)|lo);v+=2;}}
   else if(ch=='+')ch=' ';
   if(!ch)return -1;
   if(i+1>=size){overflow=1;continue;}
   out_rel[i++]=ch;
  }
  out_rel[i]='\0';
 }
 if(overflow||strchr(out_rel,'\\')||out_rel[0]=='/'||!usb_relative_path_valid(out_rel)){out_rel[0]='\0';return -1;}
 if(out_rel[0]){if((size_t)snprintf(out_full,full_size,"%s/%s",LE_USB_MOUNT,out_rel)>=full_size)return -1;}
 else if((size_t)snprintf(out_full,full_size,"%s",LE_USB_MOUNT)>=full_size)return -1;
 return 0;
}
static int usb_open_dir(const char*rel)
{
 int fd,next;char copy[256],*save,*part;
 fd=open(LE_USB_MOUNT,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
 if(fd<0)return-1;
 if(!rel||!rel[0])return fd;
 if((size_t)snprintf(copy,sizeof(copy),"%s",rel)>=sizeof(copy)){close(fd);return-1;}
 for(part=strtok_r(copy,"/",&save);part;part=strtok_r(NULL,"/",&save)){
  if(!strcmp(part,"."))continue;
  if(!strcmp(part,"..")){close(fd);return-1;}
  next=openat(fd,part,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
  if(next<0){close(fd);return-1;}
  close(fd);fd=next;
 }
 return fd;
}
static int usb_open_file(const char*rel)
{
 char copy[256],*slash,*base;int dirfd,fd;struct stat st;
 if(!rel||!rel[0]||(size_t)snprintf(copy,sizeof(copy),"%s",rel)>=sizeof(copy))return-1;
 slash=strrchr(copy,'/');
 if(slash){*slash='\0';base=slash+1;dirfd=usb_open_dir(copy);}else{base=copy;dirfd=usb_open_dir("");}
 if(dirfd<0||!base[0]){if(dirfd>=0)close(dirfd);return-1;}
 fd=openat(dirfd,base,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
 close(dirfd);
 if(fd<0||fstat(fd,&st)<0||!S_ISREG(st.st_mode)){if(fd>=0)close(fd);return-1;}
 return fd;
}
/*
 * Play a file from the mounted drive. radiod decodes MPEG-1/2 Layer III and,
 * when this image was built with the decoder, Ogg Opus (the container is
 * sniffed, so a .ogg file is tried just like a .opus one). Everything else is
 * refused by extension with a reason rather than started and left silent --
 * there is no AAC decoder on this image.
 */
static void usb_play_json(struct api_context*c,const struct api_request*q,struct api_response*r)
{
 char rel[LE_USB_PATH_MAX+1],full[512],esc[LE_USB_ESCAPED_MAX];const char*dot;int rc;
 if(json_get_string(q->body,"path",rel,sizeof(rel))<1||!rel[0]){err(r,400,LE_INVALID,"path is required");return;}
 if(!usb_relative_path_valid(rel)||strchr(rel,'\\')||rel[0]=='/'){err(r,400,LE_INVALID,"That path is not inside the drive");return;}
 if((size_t)snprintf(full,sizeof(full),"%s/%s",LE_USB_MOUNT,rel)>=sizeof(full)){err(r,400,LE_INVALID,"That path is too long");return;}
 /* Capability gate before the filesystem: an image without the decoder must
    refuse .opus/.ogg independently of whether the file happens to exist, and
    the playable_formats hint in GET storage/usb is not the enforcement. */
 dot=strrchr(rel,'.');
 if(!dot){err(r,415,LE_NOT_SUPPORTED,"Only MP3 files can be played; this image has no AAC decoder");return;}
 if(!strcasecmp(dot,".opus")||!strcasecmp(dot,".ogg")){
  struct le_radio_status radio;
  if(le_radio_playing(c->backend,&radio)!=LE_OK||!radio.opus){err(r,415,LE_NOT_SUPPORTED,"This image has no Ogg Opus decoder");return;}
 } else if(strcasecmp(dot,".mp3")){
  err(r,415,LE_NOT_SUPPORTED,"Only MP3 files can be played; this image has no AAC decoder");return;}
 {int checked=usb_open_file(rel);if(checked<0){err(r,404,LE_INVALID,"No such file on the drive");return;}close(checked);}
 rc=le_radio_play(c->backend,full);
 if(rc){err(r,rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?501:503,rc,
            rc==LE_NOT_SUPPORTED?"Playback is not available on this image":"The file could not be played");return;}
 json_escape(esc,sizeof(esc),rel);
 api_log(c,"info","USB file playback started");
 {char body[LE_USB_ESCAPED_MAX + 128];snprintf(body,sizeof(body),"{\"playing\":true,\"path\":\"%s\"}",esc);ok(r,body);}
}
static void usb_storage_json(struct api_context*c,const struct api_request*q,struct api_response*r)
{
 char node[64],part[64],esc[LE_USB_ESCAPED_MAX],rel[LE_USB_PATH_MAX+1],dirpath[512],relesc[LE_USB_ESCAPED_MAX];
 unsigned long long bytes=0,used=0,avail=0;
 const char *fs,*formats="[\"mp3\"]";
 struct le_radio_status radio;
 size_t n=0,listed=0;
 DIR *d;struct dirent *e;struct stat st;struct statvfs vfs;
 (void)c;
 /* The opus decoder is a capability: advertise it only when radiod reports it. */
 if(le_radio_playing(c->backend,&radio)==LE_OK&&radio.opus)formats="[\"mp3\",\"opus\",\"ogg\"]";
 if(usb_subpath(q?q->path:NULL,rel,sizeof(rel),dirpath,sizeof(dirpath))<0){err(r,400,LE_INVALID,"That path is not inside the drive");return;}
 if(!usb_disk_find(node,sizeof(node),part,sizeof(part))){usb_unmount_stale();out(r,200,"{\"ok\":true,\"data\":{\"present\":false,\"mounted\":false,\"playable_formats\":%s,\"message\":\"No USB disk is attached. The OTG port must be in host mode.\"},\"error\":null}",formats);return;}
 fs=usb_mount_try(part);
 if(fs&&statvfs(LE_USB_MOUNT,&vfs)==0){unsigned long long fr=(unsigned long long)vfs.f_frsize;bytes=fr*(unsigned long long)vfs.f_blocks;avail=fr*(unsigned long long)vfs.f_bavail;used=fr*((unsigned long long)vfs.f_blocks-(unsigned long long)vfs.f_bfree);}
 json_escape(relesc,sizeof(relesc),rel);
 if(bluetooth_append(r->body,sizeof(r->body),&n,"{\"ok\":true,\"data\":{\"present\":true,\"device\":\"%s\",\"partition\":\"%s\",\"size_bytes\":%llu,\"used_bytes\":%llu,\"free_bytes\":%llu,\"filesystem\":\"%s\",\"mounted\":%s,\"playable_formats\":%s,\"path\":\"%s\",\"rel_path\":\"%s\",\"entries\":[",node,part,bytes,used,avail,fs?fs:"",fs?"true":"false",formats,LE_USB_MOUNT,relesc)){err(r,503,LE_IO,"Storage response is too large");return;}
 if(fs&&(d=fdopendir(usb_open_dir(rel)))!=NULL){int dfd=dirfd(d);while((e=readdir(d))!=NULL&&listed<LE_USB_ENTRIES){if(e->d_name[0]=='.')continue;if(fstatat(dfd,e->d_name,&st,AT_SYMLINK_NOFOLLOW)||S_ISLNK(st.st_mode))continue;json_escape(esc,sizeof(esc),e->d_name);if(bluetooth_append(r->body,sizeof(r->body),&n,"%s{\"name\":\"%s\",\"directory\":%s,\"size_bytes\":%llu}",listed?",":"",esc,S_ISDIR(st.st_mode)?"true":"false",(unsigned long long)st.st_size))break;listed++;}closedir(d);}
 if(bluetooth_append(r->body,sizeof(r->body),&n,"],\"entry_count\":%u},\"error\":null}",(unsigned)listed)){err(r,503,LE_IO,"Storage response is too large");return;}
 r->status=200;strcpy(r->type,"application/json; charset=utf-8");r->length=n;
}
static void features_json(struct api_context*c,struct api_response*r){char role[32],esc[64],na[32]={0},fp[128]={0};int have=usb_role_read(role,sizeof(role));json_escape(esc,sizeof(esc),have?role:"");
/* https_port is set only when the listener actually bound, so the UI can tell
   "switched on" from "switched on and serving". */
if(c->https_cert[0])le_tls_cert_info(c->https_cert,na,sizeof(na),fp,sizeof(fp));
out(r,200,"{\"ok\":true,\"data\":{\"simulation\":%s,\"usb_host\":%s,\"usb_role\":\"%s\",\"usb_role_supported\":%s,\"https\":%s,\"https_active\":%s,\"https_port\":%d,\"https_expires\":\"%s\",\"https_fingerprint\":\"%s\",\"acoustic_events\":%s,\"acoustic_events_available\":false},\"error\":null}",c->feature_simulation?"true":"false",(have&&!strcmp(role,"host"))?"true":"false",esc,have?"true":"false",c->feature_https?"true":"false",c->https_active?"true":"false",c->https_port,na,fp,c->feature_acoustic_events?"true":"false");}
static void bluetooth_json(struct api_context*c,struct api_response*r){struct le_bluetooth_state b;size_t i,n=0;int rc;char btaddr[48],btfac[48],btcfg[48];char state[64],transport[64],hci[64],local_name[LE_TEXT*2],error[192],disconnect_reason[96],connect_failed_status[96],profile_state[32],profile_error[192],name[LE_TEXT*2];json_escape(btcfg,sizeof(btcfg),c->mac_bt);if((rc=le_get_bluetooth_state(c->backend,&b))==LE_NOT_SUPPORTED){out(r,200,"{\"ok\":true,\"data\":{\"available\":false,\"unavailable\":true,\"address_configured\":\"%s\",\"message\":\"Bluetooth status is unavailable\"},\"error\":null}",btcfg);return;}else if(rc){err(r,503,rc,"Bluetooth status is unavailable");return;}json_escape(state,sizeof(state),b.state);json_escape(transport,sizeof(transport),b.transport);json_escape(hci,sizeof(hci),b.hci);json_escape(btaddr,sizeof(btaddr),b.address);json_escape(btfac,sizeof(btfac),b.address_factory);json_escape(btcfg,sizeof(btcfg),c->mac_bt);json_escape(local_name,sizeof(local_name),b.local_name);json_escape(error,sizeof(error),b.last_error);json_escape(disconnect_reason,sizeof(disconnect_reason),b.last_disconnect_reason);json_escape(connect_failed_status,sizeof(connect_failed_status),b.last_connect_failed_status);json_escape(profile_state,sizeof(profile_state),b.profile_state);json_escape(profile_error,sizeof(profile_error),b.profile_error);if(bluetooth_append(r->body,sizeof(r->body),&n,"{\"ok\":true,\"data\":{\"state\":\"%s\",\"available\":%s,\"enabled\":%s,\"activation_attempted\":%s,\"transport\":\"%s\",\"hci\":\"%s\",\"address\":\"%s\",\"address_factory\":\"%s\",\"address_configured\":\"%s\",\"local_name\":\"%s\",\"last_error\":\"%s\",\"last_disconnect_reason\":\"%s\",\"last_connect_failed_status\":\"%s\",\"profile_state\":\"%s\",\"profile_error\":\"%s\",\"profile_services\":{\"sdp\":%s,\"a2dp_sink\":%s,\"avrcp\":%s,\"rfcomm\":%s,\"bnep\":%s,\"hidp\":%s},\"wall_clock\":{\"enabled\":%s,\"connected\":%s},\"scanning\":%s,\"pairing\":%s,\"pairing_mode\":%s,\"capabilities\":{\"classic\":%s,\"le\":%s,\"ssp\":%s,\"secure_connection\":%s,\"connectable\":%s,\"discoverable\":%s,\"bondable\":%s},\"pending_pairing\":",state,b.available?"true":"false",b.enabled?"true":"false",b.activation_attempted?"true":"false",transport,hci,btaddr,btfac,btcfg,local_name,error,disconnect_reason,connect_failed_status,profile_state,profile_error,b.profile_sdp?"true":"false",b.profile_a2dp_sink?"true":"false",b.profile_avrcp?"true":"false",b.profile_rfcomm?"true":"false",b.profile_bnep?"true":"false",b.profile_hidp?"true":"false",b.wall_clock_enabled?"true":"false",b.wall_clock_connected?"true":"false",b.scanning?"true":"false",b.pairing?"true":"false",b.pairing_mode?"true":"false",b.classic?"true":"false",b.le?"true":"false",b.ssp?"true":"false",b.secure_connection?"true":"false",b.connectable?"true":"false",b.discoverable?"true":"false",b.bondable?"true":"false")){err(r,503,LE_IO,"Bluetooth status response is too large");return;}if(b.pairing){json_escape(name,sizeof(name),b.pending_pairing.address);{char method[48];json_escape(method,sizeof(method),b.pending_pairing.method);if(bluetooth_append(r->body,sizeof(r->body),&n,"{\"address\":\"%s\",\"type\":%d,\"method\":\"%s\",\"value\":%u}",name,b.pending_pairing.type,method,b.pending_pairing.value)){err(r,503,LE_IO,"Bluetooth status response is too large");return;}}}else if(bluetooth_append(r->body,sizeof(r->body),&n,"null")){err(r,503,LE_IO,"Bluetooth status response is too large");return;}if(bluetooth_append(r->body,sizeof(r->body),&n,",\"discovered\":[")){err(r,503,LE_IO,"Bluetooth status response is too large");return;}for(i=0;i<b.discovered_count&&i<LE_MAX_BLUETOOTH_DEVICES;i++){char address[32];json_escape(address,sizeof(address),b.discovered[i].address);json_escape(name,sizeof(name),b.discovered[i].name);if(bluetooth_append(r->body,sizeof(r->body),&n,"%s{\"address\":\"%s\",\"name\":\"%s\",\"type\":%d,\"rssi\":%d,\"rssi_valid\":%s,\"paired\":%s,\"connected\":%s}",i?",":"",address,name,b.discovered[i].type,b.discovered[i].rssi,b.discovered[i].rssi_valid?"true":"false",b.discovered[i].paired?"true":"false",b.discovered[i].connected?"true":"false")){err(r,503,LE_IO,"Bluetooth status response is too large");return;}}if(bluetooth_append(r->body,sizeof(r->body),&n,"],\"known_devices\":[")){err(r,503,LE_IO,"Bluetooth status response is too large");return;}for(i=0;i<b.known_count&&i<LE_MAX_BLUETOOTH_DEVICES;i++){char address[32];json_escape(address,sizeof(address),b.known[i].address);json_escape(name,sizeof(name),b.known[i].name);if(bluetooth_append(r->body,sizeof(r->body),&n,"%s{\"address\":\"%s\",\"name\":\"%s\",\"type\":%d,\"rssi\":%d,\"rssi_valid\":%s,\"connected\":%s}",i?",":"",address,name,b.known[i].type,b.known[i].rssi,b.known[i].rssi_valid?"true":"false",b.known[i].connected?"true":"false")){err(r,503,LE_IO,"Bluetooth status response is too large");return;}}if(bluetooth_append(r->body,sizeof(r->body),&n,"]},\"error\":null}")){err(r,503,LE_IO,"Bluetooth status response is too large");return;}r->status=200;strcpy(r->type,"application/json; charset=utf-8");r->length=n;}
static int auth_rate_limited(struct api_context*c){time_t now=time(0);if(!c->auth.enabled)return 0;if(c->auth_blocked_until>now)return 1;if(c->auth_blocked_until)c->auth_blocked_until=0;if(!c->auth_window_started||now-c->auth_window_started>=LE_AUTH_FAILURE_WINDOW){c->auth_window_started=now;c->auth_failures=0;}return c->auth_failures>=LE_AUTH_FAILURE_LIMIT;}
static void auth_record_failure(struct api_context*c){time_t now=time(0);if(!c->auth_window_started||now-c->auth_window_started>=LE_AUTH_FAILURE_WINDOW){c->auth_window_started=now;c->auth_failures=0;}if(c->auth_failures<LE_AUTH_FAILURE_LIMIT)c->auth_failures++;if(c->auth_failures>=LE_AUTH_FAILURE_LIMIT)c->auth_blocked_until=now+LE_AUTH_BLOCK_SECONDS;}
static void auth_users_json(struct api_context*c,struct api_response*r)
{
    char data[1024];
    size_t i,used=0;
    used+=(size_t)snprintf(data+used,sizeof(data)-used,"{\"users\":[");
    for(i=0;i<c->auth.user_count&&used<sizeof(data);i++){
        char escaped[LE_AUTH_USERNAME_MAX*2];
        json_escape(escaped,sizeof(escaped),c->auth.users[i].username);
        used+=(size_t)snprintf(data+used,sizeof(data)-used,"%s{\"username\":\"%s\"}",i?",":"",escaped);
    }
    used+=(size_t)snprintf(data+used,sizeof(data)-used,"],\"count\":%zu}",c->auth.user_count);
    if(used>=sizeof(data)){err(r,503,LE_IO,"User list is too large");return;}
    ok(r,data);
}
static int auth_credentials(const struct api_request*q,char*username,char*password,char*confirm)
{
    return json_get_string(q->body,"username",username,LE_AUTH_USERNAME_MAX)>0&&
           json_get_string(q->body,"password",password,LE_AUTH_PASSWORD_MAX+1)>0&&
           json_get_string(q->body,"password_confirm",confirm,LE_AUTH_PASSWORD_MAX+1)>0;
}
static void auth_bootstrap_json(struct api_context*c,const struct api_request*q,struct api_response*r)
{
    char username[LE_AUTH_USERNAME_MAX],password[LE_AUTH_PASSWORD_MAX+1],confirm[LE_AUTH_PASSWORD_MAX+1],token[LE_AUTH_TOKEN_MAX],escaped[LE_AUTH_USERNAME_MAX*2];
    int expires;
    if(!api_bootstrap_required_internal(c)){err(r,409,LE_BUSY,"Initial account setup has already been completed");return;}
    if(!auth_credentials(q,username,password,confirm)||strcmp(password,confirm)){err(r,400,LE_INVALID,"Username, password, and matching password confirmation are required");goto clear;}
    if(le_auth_add_user(&c->auth,c->users_path,username,password)||le_auth_login(&c->auth,username,password,token,sizeof(token),&expires)){err(r,400,LE_INVALID,"Account details are invalid or could not be saved");goto clear;}if(q->https&&c->sessions_path[0]&&le_auth_save_issued_session(&c->auth,c->sessions_path,token)!=0){err(r,503,LE_IO,"The initial session could not be saved");goto clear;}
    json_escape(escaped,sizeof(escaped),username);
    api_log(c,"info","Initial local account created");
    out(r,200,"{\"ok\":true,\"data\":{\"token\":\"%s\",\"username\":\"%s\",\"expires_in\":%d},\"error\":null}",token,escaped,expires);
clear:
    memset(password,0,sizeof(password));
    memset(confirm,0,sizeof(confirm));
}
static void auth_add_user_json(struct api_context*c,const struct api_request*q,struct api_response*r)
{
    char username[LE_AUTH_USERNAME_MAX],password[LE_AUTH_PASSWORD_MAX+1],confirm[LE_AUTH_PASSWORD_MAX+1];
    if(!auth_credentials(q,username,password,confirm)||strcmp(password,confirm)){err(r,400,LE_INVALID,"Username, password, and matching password confirmation are required");goto clear;}
    if(le_auth_add_user(&c->auth,c->users_path,username,password)){err(r,409,LE_INVALID,"User could not be added");goto clear;}
    api_log(c,"info","Local user added");
    auth_users_json(c,r);
clear:
    memset(password,0,sizeof(password));
    memset(confirm,0,sizeof(confirm));
}
static void auth_remove_user_json(struct api_context*c,const struct api_request*q,struct api_response*r)
{
    const char*username=q->path+strlen("/api/v1/auth/users/");
    if(!*username||strchr(username,'/')){err(r,400,LE_INVALID,"A valid username is required");return;}
    if(le_auth_remove_user(&c->auth,c->users_path,username)){err(r,409,LE_BUSY,"User could not be removed; at least one user must remain");return;}
    if(persist_auth_sessions(c)&&le_auth_save_persisted_sessions(&c->auth,c->sessions_path)){err(r,503,LE_IO,"User was removed, but sessions could not be saved");return;}
    api_log(c,"warning","Local user removed");
    auth_users_json(c,r);
}
static void auth_login_json(struct api_context*c,const struct api_request*q,struct api_response*r){char username[LE_AUTH_USERNAME_MAX],password[LE_AUTH_PASSWORD_MAX+1],token[LE_AUTH_TOKEN_MAX],escaped[LE_AUTH_USERNAME_MAX*2];int expires;if(json_get_string(q->body,"username",username,sizeof(username))<1||json_get_string(q->body,"password",password,sizeof(password))<1){err(r,400,LE_INVALID,"Username and password are required");return;}if(auth_rate_limited(c)){memset(password,0,sizeof(password));err(r,429,LE_BUSY,"Too many login attempts; try again later");return;}if(le_auth_login(&c->auth,username,password,token,sizeof(token),&expires)!=0){auth_record_failure(c);memset(password,0,sizeof(password));if(auth_rate_limited(c))err(r,429,LE_BUSY,"Too many login attempts; try again later");else err(r,401,LE_AUTH,"Invalid username or password");return;}c->auth_failures=0;c->auth_window_started=0;c->auth_blocked_until=0;memset(password,0,sizeof(password));json_escape(escaped,sizeof(escaped),username);
if(q->https&&c->sessions_path[0]&&le_auth_save_issued_session(&c->auth,c->sessions_path,token)!=0){err(r,503,LE_IO,"The session could not be saved");return;}
if(!q->https&&persist_auth_sessions(c)&&c->auth.persisted_session_evicted&&le_auth_save_persisted_sessions(&c->auth,c->sessions_path)!=0){err(r,503,LE_IO,"The evicted session could not be removed");return;}
c->auth.persisted_session_evicted=0;
api_log(c,"info","Authenticated user session created");out(r,200,"{\"ok\":true,\"data\":{\"token\":\"%s\",\"username\":\"%s\",\"expires_in\":%d},\"error\":null}",token,escaped,expires);}
static void auth_current_json(struct api_context*c,const struct api_request*q,struct api_response*r){char username[LE_AUTH_USERNAME_MAX],escaped[LE_AUTH_USERNAME_MAX*2];if(!strncmp(q->authorization,"Bearer ",7)&&le_auth_session(&c->auth,q->authorization+7,username,sizeof(username))){json_escape(escaped,sizeof(escaped),username);out(r,200,"{\"ok\":true,\"data\":{\"authenticated\":true,\"username\":\"%s\"},\"error\":null}",escaped);}else if(c->auth_token[0])ok(r,"{\"authenticated\":true,\"username\":\"token\"}");else err(r,401,LE_AUTH,"Authentication is required");}
static int button_status_value(const char *data, const char *key, char *out, size_t size)
{
    char pattern[64];
    const char *start, *end;
    size_t n;
    if (!data || !key || !out || !size || snprintf(pattern, sizeof(pattern), "%s=", key) >= (int)sizeof(pattern)) return 0;
    start = strstr(data, pattern);
    if (!start) return 0;
    start += strlen(pattern);
    end = strchr(start, '\n');
    n = end ? (size_t)(end - start) : strlen(start);
    if (!n || n >= size) return 0;
    memcpy(out, start, n); out[n] = 0;
    return 1;
}

static void buttons_json(struct api_context *c, struct api_response *r)
{
    char available[512];
    char data[512], state[32] = "unavailable", value[16];
    char escaped_short[80], escaped_long[80];
    struct stat st;
    time_t now = time(NULL);
    int fd, fresh = 0, volume = 0, mute = 0, action = 0, privacy = -1, lamp = -1;
    const char *latch;
    const char *lamp_state;
    ssize_t n;
    json_escape(escaped_short, sizeof(escaped_short), c->button_short);
    json_escape(escaped_long, sizeof(escaped_long), c->button_long);
    fd = open(c->buttond_status_path, O_RDONLY | O_CLOEXEC
#ifdef O_NOFOLLOW
              | O_NOFOLLOW
#endif
    );
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        n = read(fd, data, sizeof(data) - 1); data[n > 0 ? n : 0] = 0; close(fd);
        fresh = n > 0 && now >= st.st_mtime && now - st.st_mtime <= 15;
        if (fresh && button_status_value(data, "state", state, sizeof(state))) {
            if (button_status_value(data, "volume", value, sizeof(value))) volume = !strcmp(value, "1");
            if (button_status_value(data, "microphone_mute", value, sizeof(value))) mute = !strcmp(value, "1");
            if (button_status_value(data, "action", value, sizeof(value))) action = !strcmp(value, "1");
            if (button_status_value(data, "privacy_state", value, sizeof(value))) privacy = atoi(value);
            if (button_status_value(data, "lamp_control", value, sizeof(value))) lamp = atoi(value);
        }
    } else if (fd >= 0) close(fd);
    if (!fresh) strcpy(state, "stale");
    /*
     * The mute button's lamp is wired to the kernel privacy latch, and while the
     * latch is engaged the button owns that lamp. On an image with no mute-lamp
     * control the latch is therefore the only truthful source for whether the
     * lamp is lit: a software mute lights the ring and leaves the lamp dark.
     * Report it as null rather than false when it is unknown, so the reader is
     * not told a dark lamp it cannot see. `hardware_mute` above is a capability
     * ("this device has a mute button"), not a state, and stays as it was.
     */
    latch = (fresh && privacy >= 0) ? (privacy ? "true" : "false") : "null";
    /*
     * Whether software can light the mute button's lamp at all (the kernel's
     * mute_lamp control, and a board that accepts the write). The UI describes
     * the lamp differently depending on this, so an unknown answer is null
     * rather than false -- and a write the kernel defers while the button's
     * latch owns the line is not evidence either way. Like privacy_latch above,
     * this describes the lamp indication, not the hardware privacy latch.
     */
    lamp_state = (fresh && lamp >= 0) ? (lamp ? "true" : "false") : "null";
    button_sounds_available(available, sizeof(available));
    out(r, 200, "{\"ok\":true,\"data\":{\"short_press\":\"%s\",\"long_press\":\"%s\",\"available\":%s,\"state\":\"%s\",\"volume_capable\":%s,\"hardware_mute\":%s,\"action_capable\":%s,\"stale\":%s,\"privacy_latch\":%s,\"lamp_control\":%s,\"tones\":%s,\"action\":\"%s\",\"action_long\":\"%s\",\"action_sounds\":\"%s\",\"available_sounds\":%s,\"action_brightness\":%d,\"mute_brightness\":%d},\"error\":null}", escaped_short, escaped_long, fresh && !strcmp(state, "connected") ? "true" : "false", state, volume ? "true" : "false", mute ? "true" : "false", action ? "true" : "false", !fresh ? "true" : "false", latch, lamp_state, c->button_tones ? "true" : "false", c->button_action, c->button_action_long, c->button_action_sounds, available, c->button_action_brightness, c->button_mute_brightness);
}

/*
 * Accept "aa:bb:cc:dd:ee:ff" or bare hex, store the canonical lower-case
 * colon form, and treat empty as "clear the override, use the board's".
 * Multicast addresses are refused: the low bit of the first octet marks a
 * group address and no interface may source traffic from one.
 */
static int mac_override_valid(const char *in, char *out, size_t out_size)
{
    size_t i, n = 0;
    unsigned first = 0;
    int digits = 0;

    if (!in) return 0;
    for (i = 0; in[i]; ++i) {
        if (in[i] == ':' || in[i] == '-') continue;
        if (!isxdigit((unsigned char)in[i])) return 0;
        digits++;
    }
    if (digits != 12) return 0;
    for (i = 0; in[i] && n + 3 < out_size; ++i) {
        int ch = (unsigned char)in[i];
        if (ch == ':' || ch == '-') continue;
        if (n && n % 3 == 2) out[n++] = ':';
        out[n++] = (char)tolower(ch);
    }
    out[n] = '\0';
    if (sscanf(out, "%2x", &first) != 1 || (first & 1))
        return 0;
    {
        size_t z;
        for (z = 0; out[z]; ++z)
            if (out[z] != '0' && out[z] != ':')
                return 1;
        return 0;
    }
}

static int timer_id_from_path(const char *path, unsigned *id)
{
    const char *text = path + strlen("/api/v1/timers/");
    const char *it;
    char *end;
    unsigned long value;

    if (!text[0])
        return 0;
    for (it = text; *it; ++it)
        if (!isdigit((unsigned char)*it))
            return 0;
    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno == ERANGE || end == text || *end || value == 0 ||
        value > UINT_MAX)
        return 0;
    if (id)
        *id = (unsigned)value;
    return 1;
}

static void alarm_days_text(unsigned mask,char*out,size_t size);
static int alarm_id_from_path(const char *path, unsigned *id)
{
    const char *text = path + strlen("/api/v1/alarms/");
    const char *it;
    char *end;
    unsigned long value;

    if (!text[0])
        return 0;
    for (it = text; *it; ++it)
        if (!isdigit((unsigned char)*it))
            return 0;
    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno == ERANGE || end == text || *end || value == 0 ||
        value > UINT_MAX)
        return 0;
    if (id)
        *id = (unsigned)value;
    return 1;
}

/* "HH:MM" on a 24-hour clock, strictly: no seconds, no am/pm, no spaces. */
static int alarm_time_parse(const char *text, int *hour, int *minute)
{
    if (strlen(text) != 5 || !isdigit((unsigned char)text[0]) ||
        !isdigit((unsigned char)text[1]) || text[2] != ':' ||
        !isdigit((unsigned char)text[3]) || !isdigit((unsigned char)text[4]))
        return 0;
    *hour = (text[0] - '0') * 10 + (text[1] - '0');
    *minute = (text[3] - '0') * 10 + (text[4] - '0');
    return *hour <= 23 && *minute <= 59;
}

/* Alarms are the kind=alarm entries of the shared schedule. The wall-clock
   time is derived from the daemon's remaining seconds, so it is the same
   instant the daemon will ring at. */
static void alarms_json(struct api_context*c,struct api_response*r){
 struct le_timer_list list;char body[4096];char escaped[128];char days_text[48];size_t used=0;int i,written,rc;
 long long now;
 rc=le_get_timers(c->backend,&list);
 /* Read the clock after the daemon, so the remaining seconds it reported cannot
    push the rendered minute past the one it is due in. */
 now=(long long)time(NULL);
 if(rc!=LE_OK){if(rc!=LE_NOT_SUPPORTED){err(r,503,rc,"Alarm list could not be read");return;}memset(&list,0,sizeof(list));}
 written=snprintf(body,sizeof(body),"{\"available\":%s,\"alarms\":[",list.available?"true":"false");
 if(written<0||(size_t)written>=sizeof(body)){err(r,500,LE_IO,"Alarm list could not be rendered");return;}
 used=(size_t)written;
 for(i=0;i<list.count;i++){
  time_t due;struct tm local;char hhmm[8];
  if(strcmp(list.items[i].kind,"alarm"))continue;
  due=(time_t)(now+list.items[i].seconds_remaining);
  /* A repeating alarm shows the time it is set for; a snoozed one would
     otherwise show the snooze instant. */
  if(list.items[i].repeat_days&&list.items[i].hour>=0&&list.items[i].minute>=0)snprintf(hhmm,sizeof(hhmm),"%02d:%02d",list.items[i].hour,list.items[i].minute);
  else{if(!localtime_r(&due,&local))continue;snprintf(hhmm,sizeof(hhmm),"%02d:%02d",local.tm_hour,local.tm_min);}
  alarm_days_text(list.items[i].repeat_days,days_text,sizeof(days_text));
  json_escape(escaped,sizeof(escaped),list.items[i].label);
  written=snprintf(body+used,sizeof(body)-used,"%s{\"id\":%u,\"state\":\"%s\",\"time\":\"%s\",\"days\":\"%s\",\"due_epoch\":%lld,\"seconds_remaining\":%ld,\"label\":\"%s\"}",used&&body[used-1]!='['?",":"",list.items[i].id,list.items[i].state,hhmm,days_text,now+list.items[i].seconds_remaining,list.items[i].seconds_remaining,escaped);
  if(written<0||(size_t)written>=sizeof(body)-used){err(r,500,LE_IO,"Alarm list could not be rendered");return;}
  used+=(size_t)written;}
 written=snprintf(body+used,sizeof(body)-used,"]}");
 if(written<0||(size_t)written>=sizeof(body)-used){err(r,500,LE_IO,"Alarm list could not be rendered");return;}
 ok(r,body);}

/* Repeat days as a comma list of lower-case three-letter names, or "daily",
   "weekdays" or "weekends". Empty means a one-off alarm. Returns 0 when the
   text is not one of those, so the caller can refuse it with a 400. */
static int alarm_days_parse(const char*text,unsigned*mask){
 static const struct{const char*name;unsigned bit;}names[]={{"sun",1u<<0},{"mon",1u<<1},{"tue",1u<<2},{"wed",1u<<3},{"thu",1u<<4},{"fri",1u<<5},{"sat",1u<<6}};
 const char*cursor=text;unsigned days=0;size_t i;
 if(!strcmp(text,"daily")){*mask=0x7fu;return 1;}
 if(!strcmp(text,"weekdays")){*mask=0x3eu;return 1;}
 if(!strcmp(text,"weekends")){*mask=0x41u;return 1;}
 if(!text[0]){*mask=0;return 1;}
 while(*cursor){int matched=0;for(i=0;i<sizeof(names)/sizeof(names[0]);i++){size_t n=strlen(names[i].name);if(!strncmp(cursor,names[i].name,n)&&(cursor[n]==','||cursor[n]==0)){days|=names[i].bit;cursor+=n;matched=1;break;}}if(!matched)return 0;if(*cursor==',')cursor++;}
 *mask=days;return 1;}
static void alarm_days_text(unsigned mask,char*out,size_t size){
 static const char*const names[]={"sun","mon","tue","wed","thu","fri","sat"};
 size_t used=0;int i;
 if(size)out[0]=0;
 for(i=0;i<7;i++){if(!(mask&(1u<<i)))continue;if(used&&used+1<size)out[used++]=',';if(used+3<size){memcpy(out+used,names[i],3);used+=3;out[used]=0;}}
 if(size)out[used<size?used:size-1]=0;}

static void alarm_create_json(struct api_context*c,const struct api_request*q,struct api_response*r){
 char time_text[8]="",label[48]="",days_text[48]="";unsigned id=0,days=0;int hour=0,minute=0,label_result,time_result,days_result;long long due=0;
 if(json_duplicate_key(q->body,q->body_len,"time")||json_duplicate_key(q->body,q->body_len,"label")||json_duplicate_key(q->body,q->body_len,"days")){err(r,400,LE_INVALID,"Alarm fields must not be duplicated");return;}
 (void)le_timezone_follow(c->config_path[0]?c->config_path:NULL);/* due_epoch below is computed here, so use the current zone */
 time_result=json_get_string_top_level(q->body,"time",time_text,sizeof(time_text));
 if(time_result!=1||!alarm_time_parse(time_text,&hour,&minute)){err(r,400,LE_INVALID,"time is required as HH:MM on a 24-hour clock");return;}
 label_result=json_get_string_top_level(q->body,"label",label,sizeof(label));
 if(label_result<0||!valid_utf8(label,strlen(label))){err(r,400,LE_INVALID,"Alarm label is invalid or too long");return;}
 days_result=json_get_string_top_level(q->body,"days",days_text,sizeof(days_text));
 if(days_result<0||(days_result>0&&!alarm_days_parse(days_text,&days))){err(r,400,LE_INVALID,"days must be a list such as mon,wed,fri, or daily, weekdays, weekends; leave it out for a one-off alarm");return;}
 if(days){
  if(le_timer_next_repeat_epoch((long long)time(NULL),hour,minute,days,&due)!=LE_TIMER_OK){err(r,409,LE_BUSY,"The clock is not set yet, so an alarm cannot be placed");return;}
  switch(le_add_repeat_alarm(c->backend,hour,minute,days,label,&id)){
  case LE_OK:break;
  case LE_INVALID:err(r,400,LE_INVALID,"Alarm time or days are out of range");return;
  case LE_BUSY:err(r,409,LE_BUSY,"Alarm capacity is full or the clock is not set yet");return;
  default:err(r,503,LE_NOT_SUPPORTED,"Timer service is unavailable");return;}
  alarm_days_text(days,days_text,sizeof(days_text));
  out(r,201,"{\"ok\":true,\"data\":{\"id\":%u,\"time\":\"%02d:%02d\",\"days\":\"%s\",\"due_epoch\":%lld},\"error\":null}",id,hour,minute,days_text,due);return;}
 if(le_timer_next_alarm_epoch((long long)time(NULL),hour,minute,&due)!=LE_TIMER_OK){err(r,409,LE_BUSY,"The clock is not set yet, so an alarm cannot be placed");return;}
 switch(le_add_alarm(c->backend,due,label,&id)){
 case LE_OK:break;
 case LE_INVALID:err(r,400,LE_INVALID,"Alarm time is out of range");return;
 case LE_BUSY:err(r,409,LE_BUSY,"Alarm capacity is full or the clock is not set yet");return;
 default:err(r,503,LE_NOT_SUPPORTED,"Timer service is unavailable");return;}
 out(r,201,"{\"ok\":true,\"data\":{\"id\":%u,\"time\":\"%02d:%02d\",\"days\":\"\",\"due_epoch\":%lld},\"error\":null}",id,hour,minute,due);}

/* A spoken reminder at HH:MM, once or on the given days. Reminders share the
   schedule with alarms; they are listed on /api/v1/timers with kind reminder
   and cancelled through DELETE /api/v1/timers/{id}. */
static void reminder_create_json(struct api_context*c,const struct api_request*q,struct api_response*r){
 char time_text[8]="",label[48]="",days_text[48]="";unsigned id=0,days=0;int hour=0,minute=0,label_result,time_result,days_result;long long due=0;
 if(json_duplicate_key(q->body,q->body_len,"time")||json_duplicate_key(q->body,q->body_len,"label")||json_duplicate_key(q->body,q->body_len,"days")){err(r,400,LE_INVALID,"Reminder fields must not be duplicated");return;}
 (void)le_timezone_follow(c->config_path[0]?c->config_path:NULL);/* due_epoch below is computed here, so use the current zone */
 time_result=json_get_string_top_level(q->body,"time",time_text,sizeof(time_text));
 if(time_result!=1||!alarm_time_parse(time_text,&hour,&minute)){err(r,400,LE_INVALID,"time is required as HH:MM on a 24-hour clock");return;}
 label_result=json_get_string_top_level(q->body,"label",label,sizeof(label));
 if(label_result<0||!valid_utf8(label,strlen(label))){err(r,400,LE_INVALID,"Reminder label is invalid or too long");return;}
 days_result=json_get_string_top_level(q->body,"days",days_text,sizeof(days_text));
 if(days_result<0||(days_result>0&&!alarm_days_parse(days_text,&days))){err(r,400,LE_INVALID,"days must be a list such as mon,wed,fri, or daily, weekdays, weekends; leave it out for a one-off reminder");return;}
 if(days?le_timer_next_repeat_epoch((long long)time(NULL),hour,minute,days,&due)!=LE_TIMER_OK:le_timer_next_alarm_epoch((long long)time(NULL),hour,minute,&due)!=LE_TIMER_OK){err(r,409,LE_BUSY,"The clock is not set yet, so a reminder cannot be placed");return;}
 switch(le_add_reminder(c->backend,hour,minute,days,label,&id)){
 case LE_OK:break;
 case LE_INVALID:err(r,400,LE_INVALID,"Reminder time or days are out of range");return;
 case LE_BUSY:err(r,409,LE_BUSY,"Timer capacity is full or the clock is not set yet");return;
 default:err(r,503,LE_NOT_SUPPORTED,"Timer service is unavailable");return;}
 alarm_days_text(days,days_text,sizeof(days_text));
 out(r,201,"{\"ok\":true,\"data\":{\"id\":%u,\"time\":\"%02d:%02d\",\"days\":\"%s\",\"due_epoch\":%lld},\"error\":null}",id,hour,minute,days_text,due);}

static void alarm_cancel_json(struct api_context*c,const char*path,struct api_response*r){
 struct le_timer_list list;unsigned id=0;int i,rc,found=0;
 if(!alarm_id_from_path(path,&id)){err(r,404,LE_INVALID,"Alarm was not found");return;}
 rc=le_get_timers(c->backend,&list);
 if(rc!=LE_OK){err(r,503,rc,"Timer service is unavailable");return;}
 for(i=0;i<list.count;i++)if(list.items[i].id==id&&!strcmp(list.items[i].kind,"alarm")&&!strcmp(list.items[i].state,"pending"))found=1;
 if(!found){err(r,404,LE_INVALID,"Alarm was not found");return;}
 rc=le_cancel_timer(c->backend,id);
 if(rc==LE_INVALID){err(r,404,LE_INVALID,"Alarm was not found");return;}
 if(rc!=LE_OK){err(r,503,rc,"Timer service is unavailable");return;}
 ok(r,"{\"cancelled\":true}");}

static void timers_json(struct api_context*c,struct api_response*r){
 struct le_timer_list list;char body[4096];char escaped[128];char timefield[96];size_t used=0;int i,written,rc;
 rc=le_get_timers(c->backend,&list);
 if(rc!=LE_OK){if(rc!=LE_NOT_SUPPORTED){err(r,503,rc,"Timer service could not be read");return;}memset(&list,0,sizeof(list));}
 written=snprintf(body,sizeof(body),"{\"available\":%s,\"ringing\":%d,\"missed\":%d,\"timers\":[",list.available?"true":"false",list.ringing,list.missed);
 if(written<0||(size_t)written>=sizeof(body)){err(r,500,LE_IO,"Timer list could not be rendered");return;}
 used=(size_t)written;
 for(i=0;i<list.count;i++){
  json_escape(escaped,sizeof(escaped),list.items[i].label);
  /* An alarm also carries its local HH:MM, from the device zone, so the page never has to guess. */
  timefield[0]='\0';
  /* A repeating alarm reports the time it is set for, as /alarms does; the due instant of a snooze would show the snooze time instead (#516). */
  if(!strcmp(list.items[i].kind,"alarm")){time_t due=(time_t)((long long)time(NULL)+list.items[i].seconds_remaining);struct tm*lt=localtime(&due);if(list.items[i].repeat_days&&list.items[i].hour>=0&&list.items[i].minute>=0)snprintf(timefield,sizeof(timefield),",\"time\":\"%02d:%02d\"",list.items[i].hour,list.items[i].minute);else if(lt)snprintf(timefield,sizeof(timefield),",\"time\":\"%02d:%02d\"",lt->tm_hour,lt->tm_min);}
  /* A reminder reports the time and days it was set for; it is not an alarm, so it never rings. */
  if(!strcmp(list.items[i].kind,"reminder")&&list.items[i].hour>=0&&list.items[i].minute>=0){char days_text[48];alarm_days_text(list.items[i].repeat_days,days_text,sizeof(days_text));snprintf(timefield,sizeof(timefield),",\"time\":\"%02d:%02d\",\"days\":\"%s\"",list.items[i].hour,list.items[i].minute,days_text);}
  written=snprintf(body+used,sizeof(body)-used,"%s{\"id\":%u,\"kind\":\"%s\",\"state\":\"%s\",\"seconds_remaining\":%ld,\"label\":\"%s\"%s}",i?",":"",list.items[i].id,list.items[i].kind,list.items[i].state,list.items[i].seconds_remaining,escaped,timefield);
  if(written<0||(size_t)written>=sizeof(body)-used){err(r,500,LE_IO,"Timer list could not be rendered");return;}
  used+=(size_t)written;}
 written=snprintf(body+used,sizeof(body)-used,"]}");
 if(written<0||(size_t)written>=sizeof(body)-used){err(r,500,LE_IO,"Timer list could not be rendered");return;}
 ok(r,body);}

/*
 * Optional top-level parsers for the new LED and recovery controls. An absent
 * field sets *out to -1 (not supplied); a field that is present but malformed,
 * out of range or duplicated is rejected. This keeps "missing" distinct from
 * "supplied but wrong", which the daemon needs to choose between applying a new
 * value and keeping the current one.
 */
static int opt_int_field(const struct api_request*q,const char*key,int*out,int lo,int hi){int f,v=-1;if(json_duplicate_key(q->body,q->body_len,key))return -1;f=json_get_int(q->body,key,&v);if(f<0)return -1;if(f==0){*out=-1;return 0;}if(v<lo||v>hi)return -1;*out=v;return 0;}
static int opt_bool_field(const struct api_request*q,const char*key,int*out){int f,v=0;if(json_duplicate_key(q->body,q->body_len,key))return -1;f=json_get_bool(q->body,key,&v);if(f<0)return -1;if(f==0){*out=-1;return 0;}*out=v?1:0;return 0;}
static int history_id_valid(const char*s){size_t i,n;if(!s||!s[0])return 0;n=strlen(s);if(n>20||s[0]=='0')return 0;for(i=0;i<n;i++)if(s[i]<'0'||s[i]>'9')return 0;return 1;}
/* Sendspin player (Music Assistant multiroom). Status never carries pairing
   material; the token comes only from POST /api/v1/sendspin/pairing, which the
   security gate already limits to an authenticated, CSRF-checked request. */
static const char*sendspin_state_name(const struct le_sendspin_state*s){if(!s->installed)return"unavailable";if(!s->enabled)return"disabled";if(!s->running||!s->listening)return"starting";if(!s->connected)return"waiting";return s->streaming&&s->time_synced?"playing":"connected";}
static void sendspin_status_json(struct api_context*c,struct api_response*r){struct le_sendspin_state s;char server[160],volume[16];int rc=le_get_sendspin_state(c->backend,&s);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,"Sendspin status is unavailable");return;}json_escape(server,sizeof(server),s.server);if(s.running)snprintf(volume,sizeof(volume),"%d",s.volume);else strcpy(volume,"null");out(r,200,"{\"ok\":true,\"data\":{\"installed\":%s,\"enabled\":%s,\"running\":%s,\"state\":\"%s\",\"listening\":%s,\"discoverable\":%s,\"connected\":%s,\"paired\":%s,\"streaming\":%s,\"time_synced\":%s,\"volume\":%s,\"muted\":%s,\"unpaired_access\":%s,\"server\":%s%s%s},\"error\":null}",s.installed?"true":"false",(c->integrations&64u)?"true":"false",s.running?"true":"false",sendspin_state_name(&s),s.listening?"true":"false",s.discoverable?"true":"false",s.connected?"true":"false",s.paired?"true":"false",s.streaming?"true":"false",s.time_synced?"true":"false",volume,s.muted?"true":"false",s.unpaired_access?"true":"false",s.server[0]?"\"":"null",s.server[0]?server:"",s.server[0]?"\"":"");}
/* Owner's "play without pairing" switch, off by default. The supervisor stores it and restarts the player to apply it. */
static void sendspin_unpaired_json(struct api_context*c,struct api_response*r,const struct api_request*q){int v=0;if(json_get_bool(q->body,"enabled",&v)<=0){err(r,400,LE_INVALID,"enabled must be true or false");return;}if(le_set_sendspin_unpaired(c->backend,v?1:0)){err(r,503,LE_IO,"Sendspin setting could not be saved");return;}api_log(c,"warning",v?"Sendspin play without pairing enabled":"Sendspin play without pairing disabled");ok(r,v?"{\"unpaired_access\":true}":"{\"unpaired_access\":false}");}
/* Forget every paired server (allowed while disabled: it only clears state). */
static void sendspin_unpair_json(struct api_context*c,struct api_response*r){int rc=le_sendspin_reset_pairing(c->backend);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,"Sendspin pairing could not be reset");return;}api_log(c,"info","Sendspin paired servers forgotten");ok(r,"{\"reset\":true}");}
static void sendspin_pairing_json(struct api_context*c,struct api_response*r){char token[160],escaped[200];int rc;if(!(c->integrations&64u)){err(r,409,LE_BUSY,"Enable Sendspin before pairing");return;}rc=le_sendspin_pairing_token(c->backend,token,sizeof(token));if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,"The Sendspin player is not ready to pair");return;}json_escape(escaped,sizeof(escaped),token);memset(token,0,sizeof(token));out(r,200,"{\"ok\":true,\"data\":{\"pairing_token\":\"%s\"},\"error\":null}",escaped);memset(escaped,0,sizeof(escaped));}
static int sendspin_installed(struct api_context*c){struct le_sendspin_state s;return le_get_sendspin_state(c->backend,&s)==LE_OK&&s.installed;}
/*
 * Voice clips: owner-enabled wake near-miss audio kept by voice_clip_store under
 * /data. Listing and settings are JSON envelopes. A clip is served as its own
 * audio/wav body, the one exception to the JSON envelope, and is bounded by
 * LE_VOICE_CLIP_MAX_BYTES, well inside the response buffer.
 */
static void voice_clips_list(struct api_response*r){
    static struct le_voice_clip_entry entries[LE_VOICE_CLIP_LIST_MAX];
    struct le_voice_clip_settings settings;
    char data[8192];
    const char *directory = le_voice_clip_directory();
    unsigned total = 0;
    int listed, start, i;
    size_t used;
    int first = 1;

    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    if (listed < 0) { err(r, 500, LE_IO, "Voice clips could not be read"); return; }
    (void)le_voice_clip_settings_load(directory, &settings);
    used = (size_t)snprintf(data, sizeof(data),
        "{\"near_miss_enabled\":%s,\"count\":%d,\"bytes\":%u,"
        "\"limits\":{\"max_count\":%u,\"max_bytes\":%u,\"max_samples\":%u,\"sample_rate\":%u},"
        "\"clips\":[",
        settings.near_miss_enabled ? "true" : "false", listed, total,
        LE_VOICE_CLIP_MAX_COUNT, LE_VOICE_CLIP_MAX_BYTES,
        LE_VOICE_CLIP_MAX_SAMPLES, LE_VOICE_CLIP_SAMPLE_RATE);
    /* Newest first, at most the store's own bound. */
    start = listed > (int)LE_VOICE_CLIP_MAX_COUNT ? listed - (int)LE_VOICE_CLIP_MAX_COUNT : 0;
    for (i = listed - 1; i >= start; --i) {
        int written = snprintf(data + used, sizeof(data) - used,
            "%s{\"id\":\"%s\",\"kind\":\"%s\",\"created\":%lld,\"bytes\":%lu}",
            first ? "" : ",", entries[i].id, entries[i].kind,
            entries[i].created, entries[i].bytes);
        if (written < 0 || (size_t)written >= sizeof(data) - used - 3U) {
            err(r, 500, LE_IO, "Voice clip list is too large to show");
            return;
        }
        used += (size_t)written;
        first = 0;
    }
    strcpy(data + used, "]}");
    ok(r, data);
}

static void voice_clips_settings(const struct api_request*q, struct api_response*r){
    struct le_voice_clip_settings settings;
    int enabled = 0, found;

    if (!body_ok(q, r)) return;
    found = json_get_bool(q->body, "near_miss_enabled", &enabled);
    if (found <= 0) { err(r, 400, LE_INVALID, "near_miss_enabled must be true or false"); return; }
    settings.near_miss_enabled = enabled ? 1 : 0;
    if (le_voice_clip_settings_save(le_voice_clip_directory(), &settings) != 0) {
        err(r, 500, LE_IO, "Voice clip settings could not be saved");
        return;
    }
    ok(r, settings.near_miss_enabled ? "{\"near_miss_enabled\":true}" : "{\"near_miss_enabled\":false}");
}

static void voice_clip_download(struct api_response*r, const char*id){
    char path[512];
    FILE *file;
    size_t n;

    if (le_voice_clip_path(le_voice_clip_directory(), id, path, sizeof(path)) != 0) {
        err(r, 404, LE_INVALID, "Voice clip was not found");
        return;
    }
    file = fopen(path, "rb");
    if (!file) { err(r, 404, LE_INVALID, "Voice clip was not found"); return; }
    n = fread(r->body, 1, LE_API_RESPONSE_BYTES, file);
    if (!feof(file) || ferror(file)) {
        fclose(file);
        err(r, 500, LE_IO, "Voice clip is larger than the download limit");
        return;
    }
    fclose(file);
    r->status = 200;
    strcpy(r->type, "audio/wav");
    r->length = n;
}

static void voice_clip_delete_route(struct api_response*r, const char*id){
    int removed;

    if (!le_voice_clip_id_valid(id)) { err(r, 400, LE_INVALID, "Voice clip id is invalid"); return; }
    removed = le_voice_clip_delete(le_voice_clip_directory(), id);
    if (removed < 0) { err(r, 500, LE_IO, "Voice clip could not be deleted"); return; }
    if (removed == 0) { err(r, 404, LE_INVALID, "Voice clip was not found"); return; }
    ok(r, "{\"deleted\":true}");
}

static void voice_clips_clear_route(struct api_response*r){
    char data[32];
    int removed = le_voice_clip_clear(le_voice_clip_directory());

    if (removed < 0) { err(r, 500, LE_IO, "Voice clips could not be cleared"); return; }
    snprintf(data, sizeof(data), "{\"removed\":%d}", removed);
    ok(r, data);
}

void api_handle(struct api_context*c,const struct api_request*q,struct api_response*r){const char*p=q->path;int rc=LE_OK,v;if(!security(c,q,r))return;if(!strcmp(p,"/api/v1/setup/vendor-import-force-next-boot")){if(changing(q->method)&&q->body_len&&!body_ok(q,r))return;setup_force_next_boot(c,q,r);return;}if((!strcmp(p,"/api/v1/buttons")&&strcmp(q->method,"GET")&&strcmp(q->method,"PUT"))||(!strcmp(p,"/api/v1/privacy")&&strcmp(q->method,"GET")&&strcmp(q->method,"PUT"))||(!strcmp(p,"/api/v1/integrations")&&strcmp(q->method,"GET"))||(!strcmp(p,"/api/v1/spotify")&&strcmp(q->method,"GET"))||(!strcmp(p,"/api/v1/light")&&strcmp(q->method,"GET"))||(!strncmp(p,"/api/v1/integrations/",21)&&strncmp(p,"/api/v1/integrations/radio",26)&&strcmp(q->method,"PUT"))||(!strcmp(p,"/api/v1/integrations/radio/play")&&strcmp(q->method,"POST"))||(!strcmp(p,"/api/v1/integrations/radio/stop")&&strcmp(q->method,"POST"))||(!strcmp(p,"/api/v1/integrations/radio")&&strcmp(q->method,"GET")&&strcmp(q->method,"PUT"))||(!strcmp(p,"/api/v1/storage/usb/play")&&strcmp(q->method,"POST"))||(!strncmp(p,"/api/v1/storage/usb",19)&&(p[19]==0||p[19]=='?')&&strcmp(q->method,"GET"))||(!strcmp(p,"/api/v1/audio/sample")&&strcmp(q->method,"POST"))||(!strcmp(p,"/api/v1/audio/noise")&&strcmp(q->method,"POST")&&strcmp(q->method,"DELETE"))){method_not_allowed(r);return;}if((!strcmp(p,"/api/v1/alarms")&&strcmp(q->method,"GET")&&strcmp(q->method,"POST"))||(!strncmp(p,"/api/v1/alarms/",15)&&strcmp(p,"/api/v1/alarms/snooze")&&strcmp(p,"/api/v1/alarms/sunrise")&&strcmp(q->method,"DELETE"))||(!strcmp(p,"/api/v1/alarms/snooze")&&strcmp(q->method,"POST"))||(!strcmp(p,"/api/v1/alarms/sunrise")&&strcmp(q->method,"GET")&&strcmp(q->method,"PUT"))){method_not_allowed(r);return;}if((!strcmp(p,"/api/v1/timers")&&(strcmp(q->method,"GET")&&strcmp(q->method,"POST")))||(!strcmp(p,"/api/v1/timers/dismiss")&&strcmp(q->method,"POST"))||(!strncmp(p,"/api/v1/timers/",15)&&strcmp(p,"/api/v1/timers/dismiss")&&strcmp(q->method,"DELETE"))){method_not_allowed(r);return;}if(changing(q->method)&&q->body_len&&!peer_command_path(q)&&!body_ok(q,r))return;if(!strcmp(p,"/api/v1/auth/bootstrap")&&!strcmp(q->method,"POST")){auth_bootstrap_json(c,q,r);return;}if(!strcmp(p,"/api/v1/auth/login")&&!strcmp(q->method,"POST")){auth_login_json(c,q,r);return;}if(!strcmp(p,"/api/v1/auth/users")&& !strcmp(q->method,"GET")){auth_users_json(c,r);return;}if(!strcmp(p,"/api/v1/auth/users")&& !strcmp(q->method,"POST")){auth_add_user_json(c,q,r);return;}if(!strncmp(p,"/api/v1/auth/users/",strlen("/api/v1/auth/users/"))&& !strcmp(q->method,"DELETE")){auth_remove_user_json(c,q,r);return;}if((!strcmp(p,"/api/v1/auth/users")||!strncmp(p,"/api/v1/auth/users/",strlen("/api/v1/auth/users/")))&&strcmp(q->method,"GET")&&strcmp(q->method,"POST")&&strcmp(q->method,"DELETE")){method_not_allowed(r);return;}if(!strcmp(p,"/api/v1/auth")&&!strcmp(q->method,"GET")){auth_current_json(c,q,r);return;}if(!strcmp(p,"/api/v1/auth/logout")&&!strcmp(q->method,"POST")){if(!strncmp(q->authorization,"Bearer ",7)){le_auth_logout(&c->auth,q->authorization+7);if(persist_auth_sessions(c)&&(le_auth_save_persisted_sessions(&c->auth,c->sessions_path)!=0)){err(r,503,LE_IO,"The session could not be saved after logout");return;}}ok(r,"{\"logged_out\":true}");return;}
#ifdef LE_RADIO_API
 if(!strncmp(p,"/api/v1/radio",13)&&(!p[13]||p[13]=='/')){le_api_target_radio_route(c,q,r);return;}
#endif
 if(!strcmp(p,"/api/v1/config/export")&&!strcmp(q->method,"GET")){char config[4096];rc=configuration_json(c,config,sizeof(config));if(rc)err(r,501,rc,"Configuration export is unavailable for this backend");else ok(r,config);return;}if(!strcmp(p,"/api/v1/config/import")&&!strcmp(q->method,"POST")){rc=import_configuration(c,q->body,q->body_len);if(rc)err(r,rc==LE_INVALID?400:501,rc,rc==LE_INVALID?"Configuration file is invalid or incomplete":"Configuration restore is unavailable for this backend");else{api_log(c,"warning","Configuration restored from uploaded JSON");ok(r,"{\"restored\":true,\"schema_version\":1}");}return;}
 if(!strcmp(p,"/api/v1/live")){if(!strcmp(q->method,"GET")){live_result(r,"status",NULL);return;}if(!strcmp(q->method,"PUT")){int enabled;if(json_duplicate_key(q->body,q->body_len,"enabled")||json_get_top_level_bool(q->body,q->body_len,"enabled",&enabled)!=1){err(r,400,LE_INVALID,"enabled must be a single top-level boolean");return;}live_result(r,"set_enabled",enabled?"{\"enabled\":true}":"{\"enabled\":false}");return;}method_not_allowed(r);return;}if(!strcmp(p,"/api/v1/assistant")){if(!strcmp(q->method,"GET")){agent_result(r,"status",NULL);return;}if(!strcmp(q->method,"PUT")){agent_result(r,"configure",q->body);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/assistant/history/clear")){if(!strcmp(q->method,"POST")){agent_result(r,"history_clear",NULL);return;}method_not_allowed(r);return;}
 if(!strncmp(p,"/api/v1/assistant/history/",strlen("/api/v1/assistant/history/"))){
  const char*id=p+strlen("/api/v1/assistant/history/");
  if(strcmp(q->method,"GET")){method_not_allowed(r);return;}
  if(!history_id_valid(id)){err(r,404,LE_INVALID,"Voice history entry was not found");return;}
  {char args[48],data[LE_ADAPTER_MSG_MAX];int entry_rc;snprintf(args,sizeof(args),"{\"id\":%s}",id);entry_rc=agent_command("voice_history_entry",args,data,sizeof(data));if(entry_rc==LE_INVALID){err(r,404,LE_INVALID,data[0]?data:"Voice history entry was not found");return;}if(entry_rc){err(r,entry_rc==LE_NOT_SUPPORTED?503:502,entry_rc,entry_rc==LE_NOT_SUPPORTED?"Voice assistant service is unavailable":"Voice assistant service request failed");return;}ok(r,data);}
  return;}
 if(!strcmp(p,"/api/v1/assistant/history")){
  if(!strcmp(q->method,"GET")){agent_result(r,"voice_history",NULL);return;}
  if(!strcmp(q->method,"DELETE")){agent_result(r,"voice_history_clear",NULL);return;}
  method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/assistant/latency")){if(!strcmp(q->method,"GET")){agent_result(r,"history",NULL);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/assistant/auth/start")&&!strcmp(q->method,"POST")){agent_result(r,"auth_start",NULL);return;}
 if(!strcmp(p,"/api/v1/assistant/auth/poll")&&!strcmp(q->method,"POST")){agent_result(r,"auth_poll",NULL);return;}
 if(!strcmp(p,"/api/v1/assistant/logout")&&!strcmp(q->method,"POST")){agent_result(r,"logout",NULL);return;}
 if(!strcmp(p,"/api/v1/assistant/respond")&&!strcmp(q->method,"POST")){agent_result(r,"respond",q->body);return;}
 if((!strcmp(p,"/api/v1")||!strcmp(p,"/api/v1/"))&&!strcmp(q->method,"GET")){ok(r,"{\"name\":\"LibreEcho API\",\"version\":\"v1\",\"status\":\"/api/v1/status\",\"playback\":\"/api/v1/playback\",\"openapi\":\"/openapi.json\",\"swagger\":\"/swagger.html\"}");return;}if(!strcmp(p,"/api/v1/status")&&!strcmp(q->method,"GET")){status_json(c,r);return;}if(!strcmp(p,"/api/v1/playback")){if(!strcmp(q->method,"GET")){playback_json(c,r);return;}method_not_allowed(r);return;}if(!strcmp(p,"/api/v1/playback/transport")){if(!strcmp(q->method,"POST")){playback_transport(c,q,r);return;}method_not_allowed(r);return;}if(sounds_handle(c,q,r))return;if(!strcmp(p,"/api/v1/timers")&&!strcmp(q->method,"GET")){timers_json(c,r);return;}if(!strcmp(p,"/api/v1/timers")&&!strcmp(q->method,"POST")){int seconds_result,label_result;long long seconds=0;char label[48]="";unsigned id=0;if(json_duplicate_key(q->body,q->body_len,"seconds")||json_duplicate_key(q->body,q->body_len,"label")){err(r,400,LE_INVALID,"Timer fields must not be duplicated");return;}if((seconds_result=json_get_int64_top_level(q->body,"seconds",&seconds))!=1||seconds<LE_TIMER_MIN_SECONDS||seconds>LE_TIMER_MAX_SECONDS){err(r,400,LE_INVALID,"Seconds is required or out of range");return;}label_result=json_get_string_top_level(q->body,"label",label,sizeof(label));if(label_result<0||!valid_utf8(label,strlen(label))){err(r,400,LE_INVALID,"Timer label is invalid or too long");return;}rc=le_add_timer(c->backend,seconds,label,&id);if(rc==LE_INVALID){err(r,400,LE_INVALID,"Timer length is out of range");return;}if(rc==LE_BUSY){err(r,409,LE_BUSY,"Timer capacity is full");return;}if(rc!=LE_OK){err(r,503,rc,"Timer service is unavailable");return;}out(r,201,"{\"ok\":true,\"data\":{\"id\":%u},\"error\":null}",id);return;}if(!strcmp(p,"/api/v1/timers/dismiss")&&!strcmp(q->method,"POST")){int stopped=0;rc=le_dismiss_timers(c->backend,&stopped);if(rc!=LE_OK){err(r,503,rc,"Timer service is unavailable");return;}out(r,200,"{\"ok\":true,\"data\":{\"dismissed\":%d},\"error\":null}",stopped);return;}if(!strncmp(p,"/api/v1/timers/",15)&&!strcmp(q->method,"DELETE")){unsigned id;if(!timer_id_from_path(p,&id)){err(r,404,LE_INVALID,"Timer was not found");return;}rc=le_cancel_timer(c->backend,id);if(rc==LE_INVALID){err(r,404,LE_INVALID,"Timer was not found");return;}if(rc!=LE_OK){err(r,503,rc,"Timer service is unavailable");return;}ok(r,"{\"cancelled\":true}");return;}if(!strcmp(p,"/api/v1/reminders")&&!strcmp(q->method,"POST")){reminder_create_json(c,q,r);return;}if(!strcmp(p,"/api/v1/reminders")){method_not_allowed(r);return;}if(!strcmp(p,"/api/v1/alarms")&&!strcmp(q->method,"GET")){alarms_json(c,r);return;}if(!strcmp(p,"/api/v1/alarms")&&!strcmp(q->method,"POST")){alarm_create_json(c,q,r);return;}if(!strcmp(p,"/api/v1/alarms/sunrise")&&!strcmp(q->method,"GET")){int lead=0;rc=le_get_alarm_sunrise(c->backend,&lead);if(rc!=LE_OK){err(r,503,rc,"Alarm service is unavailable");return;}out(r,200,"{\"ok\":true,\"data\":{\"lead_minutes\":%d},\"error\":null}",lead);return;}if(!strcmp(p,"/api/v1/alarms/sunrise")&&!strcmp(q->method,"PUT")){long long lead=0;if(json_duplicate_key(q->body,q->body_len,"lead_minutes")||json_get_int64_top_level(q->body,"lead_minutes",&lead)!=1||(lead!=0&&(lead<5||lead>30))){err(r,400,LE_INVALID,"lead_minutes must be 0 (off) or from 5 to 30");return;}rc=le_set_alarm_sunrise(c->backend,(int)lead);if(rc==LE_INVALID){err(r,400,LE_INVALID,"lead_minutes must be 0 (off) or from 5 to 30");return;}if(rc!=LE_OK){err(r,503,rc,"Alarm service is unavailable");return;}out(r,200,"{\"ok\":true,\"data\":{\"lead_minutes\":%d},\"error\":null}",(int)lead);return;}if(!strcmp(p,"/api/v1/alarms/snooze")&&!strcmp(q->method,"POST")){int snoozed=0;rc=le_snooze_timers(c->backend,&snoozed);if(rc!=LE_OK){err(r,503,rc,"Timer service is unavailable");return;}out(r,200,"{\"ok\":true,\"data\":{\"snoozed\":%d},\"error\":null}",snoozed);return;}if(!strncmp(p,"/api/v1/alarms/",15)&&!strcmp(q->method,"DELETE")){alarm_cancel_json(c,p,r);return;}if(!strcmp(p,"/api/v1/device")&&!strcmp(q->method,"GET")){device_json(c,r);return;}if(!strcmp(p,"/api/v1/ui/preferences")){if(!strcmp(q->method,"GET")){out(r,200,"{\"ok\":true,\"data\":{\"ui_theme\":\"%s\",\"color_mode\":\"%s\"},\"error\":null}",c->ui_theme,c->color_mode);return;}if(!strcmp(q->method,"PUT")){struct json_member m[4];size_t count=0,k;char theme[16],mode[16],old_theme[sizeof(c->ui_theme)],old_mode[sizeof(c->color_mode)];int tf,mf;if(json_object_members(q->body,q->body_len,m,4,&count)||!count){err(r,400,LE_INVALID,"Send ui_theme and/or color_mode");return;}for(k=0;k<count;k++)if(!member_is(&m[k],"ui_theme")&&!member_is(&m[k],"color_mode")){err(r,400,LE_INVALID,"Only ui_theme and color_mode can be set");return;}if(json_duplicate_key(q->body,q->body_len,"ui_theme")||json_duplicate_key(q->body,q->body_len,"color_mode")){err(r,400,LE_INVALID,"Duplicate preference");return;}tf=json_get_string_top_level(q->body,"ui_theme",theme,sizeof(theme));mf=json_get_string_top_level(q->body,"color_mode",mode,sizeof(mode));if(tf<0||mf<0||(tf>0&&!ui_theme_valid(theme))||(mf>0&&mode[0]&&!color_mode_valid(mode))){err(r,400,LE_INVALID,"ui_theme must be classic or setup and color_mode dark, light or empty");return;}strcpy(old_theme,c->ui_theme);strcpy(old_mode,c->color_mode);if(tf>0)strcpy(c->ui_theme,theme);if(mf>0)strcpy(c->color_mode,mode);if(persist_configuration(c)){strcpy(c->ui_theme,old_theme);strcpy(c->color_mode,old_mode);err(r,500,LE_IO,"Appearance could not be saved");return;}out(r,200,"{\"ok\":true,\"data\":{\"ui_theme\":\"%s\",\"color_mode\":\"%s\"},\"error\":null}",c->ui_theme,c->color_mode);return;}method_not_allowed(r);return;}if(!strcmp(p,"/api/v1/local-services")){if(!strcmp(q->method,"GET")){local_services_json(r);return;}if(!strcmp(q->method,"PUT")){int on;if(json_duplicate_key(q->body,q->body_len,"enabled")||json_get_top_level_bool(q->body,q->body_len,"enabled",&on)!=1){err(r,400,LE_INVALID,"enabled must be a single top-level boolean");return;}rc=local_services_set(on);if(rc==LE_BUSY){err(r,409,LE_BUSY,"/data/libreecho/local is not a plain directory; fix it over USB ADB first");return;}if(rc){err(r,500,LE_IO,"Local services could not be switched");return;}api_log(c,"info",on?"Local services enabled":"Local services disabled");local_services_json(r);return;}method_not_allowed(r);return;}if(!strcmp(p,"/api/v1/device")&&!strcmp(q->method,"PUT")){char room[64],previous[sizeof(c->room)];int rf=json_get_string(q->body,"room",room,sizeof(room));if(rf==0){err(r,400,LE_INVALID,"room is required");return;}if(rf<0||!room_valid(room)){err(r,400,LE_INVALID,"room must be at most 48 bytes on one line, without quotes or backslashes");return;}snprintf(previous,sizeof(previous),"%s",c->room);snprintf(c->room,sizeof(c->room),"%s",room);if(persist_configuration(c)){snprintf(c->room,sizeof(c->room),"%s",previous);err(r,500,LE_IO,"Room could not be saved");return;}api_log(c,"info",room[0]?"Device room updated":"Device room cleared");event_bus_publish(&c->events,"device","{\"changed\":true}");device_json(c,r);return;}if(!strcmp(p,"/api/v1/news")){if(!strcmp(q->method,"GET")){news_json(c,r);return;}if(!strcmp(q->method,"PUT")){int on,old=c->news_enabled;if(json_duplicate_key(q->body,q->body_len,"enabled")||json_get_top_level_bool(q->body,q->body_len,"enabled",&on)!=1){err(r,400,LE_INVALID,"enabled must be a single top-level boolean");return;}c->news_enabled=on;if(persist_configuration(c)){c->news_enabled=old;err(r,500,LE_IO,"News setting could not be saved");return;}if(!on)news_clear();api_log(c,"info",on?"LibreEcho News turned on":"LibreEcho News turned off");news_json(c,r);return;}method_not_allowed(r);return;}if(!strcmp(p,"/api/v1/news/refresh")){struct news_status st;long long now=(long long)time(NULL);if(strcmp(q->method,"POST")){method_not_allowed(r);return;}if(!c->news_enabled){err(r,409,LE_BUSY,"LibreEcho News is turned off");return;}if(!news_supported()){err(r,501,LE_NOT_SUPPORTED,"This image cannot fetch news");return;}news_status_read(&st);if(news_refreshing(&st,now)||(st.attempt&&now-st.attempt<LE_NEWS_MANUAL)){err(r,429,LE_BUSY,"News was refreshed recently; try again in a few minutes");return;}if(news_start_refresh()){err(r,503,LE_IO,"News refresh could not start");return;}out(r,202,"{\"ok\":true,\"data\":{\"refreshing\":true},\"error\":null}");return;}if(!strcmp(p,"/api/v1/config")&&!strcmp(q->method,"GET")){out(r,200,"{\"ok\":true,\"data\":{\"api_version\":1,\"csrf_token\":\"%s\",\"authentication\":\"%s\",\"bootstrap_required\":%s,\"user_count\":%zu,\"bind_policy\":\"%s\",\"max_request_body\":16384,\"ui_theme\":\"%s\",\"color_mode\":\"%s\"},\"error\":null}",c->csrf_token,api_bootstrap_required_internal(c)?"bootstrap-required":c->auth.enabled?"users":c->auth_token[0]?"bearer-token":"development-disabled",api_bootstrap_required_internal(c)?"true":"false",c->auth.user_count,c->allow_insecure_lan?"lan-development":"loopback-default",c->ui_theme,c->color_mode);return;}
 if(!strcmp(p,"/api/v1/audio")){if(!strcmp(q->method,"GET")){audio_json(c,r);return;}if(!strcmp(q->method,"PUT")){char voice[32],mix[16];/* Name the valid microphone_mix values instead of failing generically after other fields were applied (#516). */{int mr=json_get_string(q->body,"microphone_mix",mix,sizeof(mix));if(mr<0||(mr>0&&strcmp(mix,"beamformer")&&strcmp(mix,"average")&&strcmp(mix,"single"))){err(r,400,LE_INVALID,"microphone_mix must be beamformer, average or single");return;}}/* The voice picker only exists for the local engine (#63): validated before anything is applied. */{int vs=json_get_string(q->body,"tts_voice",voice,sizeof(voice));if(vs<0){err(r,400,LE_INVALID,"tts_voice is too long or malformed");return;}if(vs>0&&strcmp(audio_tts_engine(c),"sherpa")){err(r,409,LE_BUSY,!strcmp(audio_tts_engine(c),"wyoming")?"The voice comes from the Wyoming server: change it on the Integrations page":"The voice is chosen in Home Assistant's Assist pipeline");return;}}/* Separate reply volume (#409): reply_volume sets the level; reply_volume_custom:false follows the master again. Validated strictly (integer 0-100, no fraction) before any setting is applied. */long long reply_level=0;int reply_custom=1,rv=json_get_int64_top_level(q->body,"reply_volume",&reply_level),rc2=json_get_bool(q->body,"reply_volume_custom",&reply_custom);if(rc2<0||(rc2>0&&reply_custom&&rv<=0)){err(r,400,LE_INVALID,"reply_volume_custom must be false, or true with reply_volume");return;}if(rv<0||(rv>0&&(reply_level<0||reply_level>100))){err(r,400,LE_INVALID,"reply_volume must be an integer 0-100");return;}/* Residual media level while ducked: duck_percent sets it (integer 0-100); duck_percent_custom:false returns to the engine default. Same strict validation as reply_volume. */long long duck_level=0;int duck_custom=1,dv=json_get_int64_top_level(q->body,"duck_percent",&duck_level),rc3=json_get_bool(q->body,"duck_percent_custom",&duck_custom);if(rc3<0||(rc3>0&&duck_custom&&dv<=0)){err(r,400,LE_INVALID,"duck_percent_custom must be false, or true with duck_percent");return;}if(dv<0||(dv>0&&(duck_level<0||duck_level>100))){err(r,400,LE_INVALID,"duck_percent must be an integer 0-100");return;}/* Owner equaliser and speaker boost: validated whole before any setting is applied. */struct eq_request eq;memset(&eq,0,sizeof(eq));if(q->body&&(strstr(q->body,"\"eq\"")||strstr(q->body,"\"boost_db\""))){struct json_member m[64];size_t count=0,i;int seen_eq=0;if(json_object_members(q->body,q->body_len,m,sizeof(m)/sizeof(m[0]),&count)<0){err(r,400,LE_INVALID,"eq and boost_db need a JSON object body");return;}for(i=0;i<count;i++){if(m[i].name_len==2&&!memcmp(m[i].name,"eq",2)){if(seen_eq++||eq_object_parse(m[i].value,m[i].value_len,&eq)){err(r,400,LE_INVALID,"eq: bass, low_mid, high_mid and treble must be numbers -6 to 6 in steps of 0.5; preset must be flat, bass_boost, treble_boost, vocal, loudness, late_night, warm or custom");return;}}else if(m[i].name_len==8&&!memcmp(m[i].name,"boost_db",8)&&eq_boost_span(m[i].value,m[i].value_len,&eq)){err(r,400,LE_INVALID,"boost_db must be 0, 3 or 6");return;}}}if(json_get_int(q->body,"volume",&v)>0)rc=le_set_volume(c->backend,v);if(!rc&&json_get_int(q->body,"microphone_gain",&v)>0)rc=le_set_microphone_gain(c->backend,v);if(!rc&&json_get_bool(q->body,"microphone_muted",&v)>0)rc=le_set_microphone_muted(c->backend,v);if(!rc&&json_get_string(q->body,"tts_voice",voice,sizeof(voice))>0)rc=le_set_tts_voice(c->backend,voice);if(!rc&&json_get_string(q->body,"microphone_mix",mix,sizeof(mix))>0)rc=le_set_microphone_mix(c->backend,mix);if(!rc&&json_get_int(q->body,"microphone_lane",&v)>0)rc=le_set_microphone_lane(c->backend,v);if(!rc){int lv=json_get_bool(q->body,"volume_leveling",&v);if(lv<0){err(r,400,LE_INVALID,"volume_leveling must be boolean");return;}if(lv>0)rc=le_set_volume_leveling(c->backend,v);}if(!rc){if(rc2>0&&!reply_custom)rc=le_set_reply_volume(c->backend,0,0);else if(rv>0)rc=le_set_reply_volume(c->backend,1,(int)reply_level);}if(!rc){if(rc3>0&&!duck_custom)rc=le_set_duck_percent(c->backend,0,0);else if(dv>0)rc=le_set_duck_percent(c->backend,1,(int)duck_level);}if(!rc&&eq_request_any(&eq))rc=eq_request_apply(c,&eq);if(rc){err(r,rc==LE_INVALID?400:501,rc,"Audio setting could not be applied");return;}api_log(c,"info","Audio settings updated");event_bus_publish(&c->events,"audio","{\"changed\":true}");audio_json(c,r);return;}}
 if(!strcmp(p,"/api/v1/baby-monitor")&&!strcmp(q->method,"GET")){baby_monitor_json(c,r);return;}
 if(!strcmp(p,"/api/v1/microphones/beams")&&!strcmp(q->method,"GET")){microphone_beams_json(c,r);return;}
 if(!strcmp(p,"/api/v1/bluetooth/pairing-mode")&&!strcmp(q->method,"POST")){int enabled=1;if(json_get_bool(q->body,"enabled",&enabled)<1)enabled=1;rc=le_bluetooth_set_pairing_mode(c->backend,enabled);if(rc){err(r,rc==LE_INVALID?400:501,rc,"Bluetooth pairing mode could not be changed");return;}api_log(c,"info",enabled?"Bluetooth pairing mode enabled":"Bluetooth pairing mode disabled");bluetooth_json(c,r);return;}
 if(!strcmp(p,"/api/v1/bluetooth")){if(!strcmp(q->method,"GET")){bluetooth_json(c,r);return;}if(!strcmp(q->method,"PUT")){int changed=0;if(json_get_bool(q->body,"enabled",&v)>0){rc=le_set_bluetooth_enabled(c->backend,v);changed=1;/* The adapter page powers the radio here; record it in the same integration bit the Integrations card uses, so http_server saves it and main.c restores it at boot. */if(!rc){if(v)c->integrations|=8u;else c->integrations&=~8u;}}else if(json_get_bool(q->body,"discoverable",&v)>0){rc=le_bluetooth_set_discoverable(c->backend,v);changed=1;}else if(json_get_bool(q->body,"connectable",&v)>0){rc=le_bluetooth_set_connectable(c->backend,v);changed=1;}else if(json_get_bool(q->body,"wall_clock",&v)>0){/* Echo Wall Clock hosting, off by default; btd stores the choice. */rc=le_bluetooth_set_wall_clock(c->backend,v);changed=1;if(!rc)api_log(c,"info",v?"Echo Wall Clock support turned on":"Echo Wall Clock support turned off");}if(!changed){err(r,400,LE_INVALID,"A Bluetooth setting is required");return;}if(rc){err(r,rc==LE_INVALID?400:501,rc,"Bluetooth setting could not be applied");return;}bluetooth_json(c,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/bluetooth/clock-resync")&&!strcmp(q->method,"POST")){rc=le_bluetooth_clock_resync(c->backend);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,"The wall clock could not be resynced");return;}api_log(c,"info","Wall clock resync requested");ok(r,"{\"resynced\":true}");return;}
 if(!strcmp(p,"/api/v1/bluetooth/scan")&&!strcmp(q->method,"POST")){rc=le_bluetooth_scan(c->backend,1);if(rc){err(r,rc==LE_BUSY?409:501,rc,"Bluetooth discovery could not start");return;}bluetooth_json(c,r);return;}
 if(!strcmp(p,"/api/v1/bluetooth/scan/stop")&&!strcmp(q->method,"POST")){rc=le_bluetooth_scan(c->backend,0);if(rc){err(r,501,rc,"Bluetooth discovery could not stop");return;}bluetooth_json(c,r);return;}
 if((!strcmp(p,"/api/v1/bluetooth/pair")||!strcmp(p,"/api/v1/bluetooth/unpair")||!strcmp(p,"/api/v1/bluetooth/disconnect"))&&!strcmp(q->method,"POST")){char address[24];int type=0,io_capability=3;if(json_get_string(q->body,"address",address,sizeof(address))<1){err(r,400,LE_INVALID,"Bluetooth address is required");return;}json_get_int(q->body,"type",&type);if(!strcmp(p,"/api/v1/bluetooth/pair")){json_get_int(q->body,"io_capability",&io_capability);rc=le_bluetooth_pair(c->backend,address,type,io_capability);}else if(!strcmp(p,"/api/v1/bluetooth/unpair"))rc=le_bluetooth_unpair(c->backend,address,type);else rc=le_bluetooth_disconnect(c->backend,address,type);if(rc){err(r,rc==LE_INVALID?400:501,rc,"Bluetooth device operation failed");return;}bluetooth_json(c,r);return;}
 if(!strcmp(p,"/api/v1/bluetooth/pairing/response")&&!strcmp(q->method,"POST")){char address[24],method[16],pin[24];int type=0,value=0;if(json_get_string(q->body,"address",address,sizeof(address))<1||json_get_string(q->body,"method",method,sizeof(method))<1){err(r,400,LE_INVALID,"Pairing address and method are required");return;}json_get_int(q->body,"type",&type);json_get_int(q->body,"value",&value);pin[0]=0;json_get_string(q->body,"pin",pin,sizeof(pin));if(value<0){err(r,400,LE_INVALID,"Pairing value is invalid");return;}rc=le_bluetooth_pairing_response(c->backend,address,type,method,(unsigned int)value,pin);if(rc){err(r,rc==LE_INVALID?400:501,rc,"Bluetooth pairing response failed");return;}bluetooth_json(c,r);return;}
 if(!strcmp(p,"/api/v1/light")&&!strcmp(q->method,"GET")){struct le_light_state ls;char bus[64];rc=le_get_light_state(c->backend,&ls);if(rc){err(r,501,rc,"Ambient light sensor is not available");return;}json_escape(bus,sizeof(bus),ls.bus);out(r,200,"{\"ok\":true,\"data\":{\"available\":%s,\"lux\":%d,\"calibrated_lux\":%d,\"visible\":%d,\"infrared\":%d,\"gain\":%d,\"integration_us\":%d,\"auto_gain\":%s,\"powered\":%s,\"driver\":\"tsl2540\",\"bus\":\"%s\"},\"error\":null}",ls.available?"true":"false",ls.lux,ls.calibrated_lux,ls.ch0,ls.ch1,ls.gain,ls.integration_us,ls.auto_gain?"true":"false",ls.powered?"true":"false",bus);return;}if(!strcmp(p,"/api/v1/spotify")&&!strcmp(q->method,"GET")){struct le_spotify_state st;char device_name[LE_TEXT*2],status[64];rc=le_get_spotify_state(c->backend,&st);if(rc){err(r,501,rc,"Spotify Connect is not supported by this backend");return;}json_escape(device_name,sizeof(device_name),st.device_name);json_escape(status,sizeof(status),st.status);out(r,200,"{\"ok\":true,\"data\":{\"installed\":%s,\"enabled\":%s,\"playing\":%s,\"device_name\":\"%s\",\"status\":\"%s\"},\"error\":null}",st.installed?"true":"false",st.enabled?"true":"false",st.playing?"true":"false",device_name,status);return;} if(!strcmp(p,"/api/v1/audio/sample")){if(!strcmp(q->method,"POST")){char nm[64];if(json_get_string(q->body,"name",nm,sizeof(nm))<1||!button_sound_list_valid(nm)||strchr(nm,',')){err(r,400,LE_INVALID,"A valid sound name is required");return;}rc=le_play_sound_sample(c->backend,nm);if(rc)err(r,rc==LE_INVALID?400:501,rc,"Sound could not be played");else ok(r,"{\"playing\":true}");return;}method_not_allowed(r);return;}if(!strcmp(p,"/api/v1/audio/test")&&!strcmp(q->method,"POST")){rc=le_play_test_tone(c->backend);if(rc)err(r,501,rc,"Test tone could not be played");else ok(r,"{\"playing\":true}");return;}
if(!strcmp(p,"/api/v1/audio/test")&&!strcmp(q->method,"POST")){rc=le_play_test_tone(c->backend);if(rc)err(r,501,rc,"Test tone could not be played");else ok(r,"{\"playing\":true}");return;}
 if(!strcmp(p,"/api/v1/audio/announce")&&!strcmp(q->method,"POST")){char text[512];if(json_get_string(q->body,"text",text,sizeof(text))<1){err(r,400,LE_INVALID,"Text is required");return;}rc=le_announce(c->backend,text);if(rc)err(r,rc==LE_INVALID?400:501,rc,"Announcement could not be spoken");else{api_log(c,"info","Announcement spoken");ok(r,"{\"speaking\":true}");}return;}
 if(!strcmp(p,"/api/v1/audio/announce/stop")&&!strcmp(q->method,"POST")){rc=le_stop_speech(c->backend);if(rc)err(r,501,rc,"Speech could not be stopped");else ok(r,"{\"speaking\":false}");return;}

/*
 * Optional features, off by default. Simulation plays audio into the
 * microphone path, which is a testing capability rather than something a
 * normal user wants live, so it stays hidden and its endpoint refuses until
 * it is deliberately switched on. Hiding the menu without gating the endpoint
 * would be decoration, not a control.
 */
 if(!strcmp(p,"/api/v1/system/features")){
  if(!strcmp(q->method,"GET")){features_json(c,r);return;}
  if(!strcmp(q->method,"PUT")){int host,av,hv,sim,want_host,want_https,want_sim,want_aed;
   if(json_duplicate_key(q->body,q->body_len,"simulation")!=0||json_duplicate_key(q->body,q->body_len,"https")!=0||json_duplicate_key(q->body,q->body_len,"acoustic_events")!=0||json_duplicate_key(q->body,q->body_len,"usb_host")!=0){err(r,400,LE_INVALID,"feature properties must not be duplicated");return;}
   want_host=json_get_top_level_bool(q->body,q->body_len,"usb_host",&host);want_https=json_get_top_level_bool(q->body,q->body_len,"https",&hv);want_sim=json_get_top_level_bool(q->body,q->body_len,"simulation",&sim);want_aed=json_get_top_level_bool(q->body,q->body_len,"acoustic_events",&av);
   /* usb_host moves the OTG port between gadget and host. It is deliberately
    * not persisted: libreecho-init pins the role back to device on every boot,
    * so the ADB gadget -- this device's only recovery path -- can never be left
    * switched off by a stored setting. */
   /*
    * Entering host mode drops VBUS and raises it again rather than just
    * raising it. A USB device pulls up D+ when it sees VBUS *rise*, so a drive
    * that was already attached and powered produced no attach event and the
    * port looked empty until it was physically unplugged and replugged. The
    * dip gives the drive the edge it is waiting for.
    */
   if(want_host<0||want_https<0||want_sim<0||want_aed<0|| (want_host<1&&want_https<1&&want_sim<1&&want_aed<1)){err(r,400,LE_INVALID,"simulation, https or acoustic_events must be boolean");return;}
   if(want_host>0&&host){usb_role_write("device");usleep(400000);}
   if(want_host>0){int urc=usb_role_write(host?"host":"device");
    if(urc){err(r,urc==LE_NOT_SUPPORTED?501:503,urc,"USB role could not be changed");return;}
    api_log(c,"info",host?"USB port switched to host (storage) mode":"USB port switched to device (ADB) mode");
   }
   /* https and simulation are independent; a request may carry either or both.
    * HTTPS only binds its port at startup, so this stores the choice and the
    * next restart acts on it. */
   {int old_https=c->feature_https,old_sim=c->feature_simulation,old_aed=c->feature_acoustic_events;
    if(want_https>0)c->feature_https=hv;
    if(want_sim>0)c->feature_simulation=sim;
    if(want_aed>0)c->feature_acoustic_events=av;
    rc=persist_configuration(c);
    if(rc){c->feature_https=old_https;c->feature_simulation=old_sim;c->feature_acoustic_events=old_aed;err(r,503,rc,"Feature settings could not be saved");return;}
    /* Remove bearer sessions only after the feature change is durable. */
    if(want_https>0&&!hv&&c->sessions_path[0])
     (void)unlink(c->sessions_path);
   }
    if(want_https>0)api_log(c,"info",hv?"HTTPS enabled; takes effect at next restart":"HTTPS disabled; takes effect at next restart");
   if(want_sim>0)api_log(c,"info",sim?"Simulation feature enabled":"Simulation feature disabled");
    if(want_aed>0)api_log(c,"info",av?"Acoustic event detection preference enabled (not yet implemented)":"Acoustic event detection preference disabled");
   features_json(c,r);return;}
  method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/integrations/radio/play")&&!strcmp(q->method,"POST")){
  char word[32];size_t i;
  if(json_get_string(q->body,"word",word,sizeof(word))<1||!word[0]){err(r,400,LE_INVALID,"word is required");return;}
  for(i=0;i<c->radio_count;i++){
   if(strcmp(c->radio[i].word,word))continue;
   if(!c->radio[i].enabled){err(r,409,LE_BUSY,"That station is switched off");return;}
   rc=le_radio_play(c->backend,c->radio[i].url);
   if(rc){err(r,rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?501:503,rc,
              rc==LE_NOT_SUPPORTED?"Stream playback is not available on this image":
              "The station could not be played");return;}
   snprintf(c->radio_last_word,sizeof(c->radio_last_word),"%s",c->radio[i].word);
   api_log(c,"info","Radio station started");radio_json(c,r);return;}
  err(r,404,LE_INVALID,"No station with that word");return;}
 if(!strcmp(p,"/api/v1/integrations/radio/stop")&&!strcmp(q->method,"POST")){
  rc=le_radio_stop(c->backend);
  if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,"Playback could not be stopped");return;}
  api_log(c,"info","Radio stopped");radio_json(c,r);return;}
 if(!strcmp(p,"/api/v1/integrations/radio")){
  if(!strcmp(q->method,"GET")){radio_json(c,r);return;}
  if(!strcmp(q->method,"PUT")){
   rc=radio_apply(c,q->body);
   if(rc){err(r,rc==LE_INVALID?400:503,rc,
              rc==LE_INVALID?"Each station needs a unique word of lowercase letters, digits, spaces or hyphens, and an http:// or https:// URL"
                            :"The station list could not be saved");return;}
   api_log(c,"info","Radio stations updated");radio_json(c,r);return;}
  method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/audio/simulate")&&!strcmp(q->method,"POST")){
  char text[512];
  if(!c->feature_simulation){err(r,403,LE_NOT_SUPPORTED,"Audio simulation is switched off; enable it under System > Features");return;}
  if(json_get_string(q->body,"text",text,sizeof(text))<1||!text[0]){err(r,400,LE_INVALID,"text is required");return;}
  rc=le_simulate_audio(c->backend,text);
  if(rc){err(r,rc==LE_INVALID?400:rc==LE_BUSY?409:rc==LE_NOT_SUPPORTED?501:503,rc,
             rc==LE_INVALID?"text is empty or too long":
             rc==LE_BUSY?"A simulated phrase is already playing; wait for it to finish":
             rc==LE_NOT_SUPPORTED?"Audio simulation is not available on this image":
             "The phrase could not be rendered");return;}
  api_log(c,"info","Simulated audio queued for the microphone path");
  ok(r,"{\"queued\":true}");return;}
 if(!strcmp(p,"/api/v1/audio/noise")){
  if(!strcmp(q->method,"POST")){
   struct le_noise_request nr;char source[16]="",bed[8]="",colour[16]="white";int level=40,minutes=0;
   memset(&nr,0,sizeof(nr));nr.level=-1;nr.minutes=-1;nr.tempo=-1;nr.fade_seconds=-1;
   if(json_duplicate_key(q->body,q->body_len,"source")||json_duplicate_key(q->body,q->body_len,"colour")||json_duplicate_key(q->body,q->body_len,"bed")||json_duplicate_key(q->body,q->body_len,"level")||json_duplicate_key(q->body,q->body_len,"minutes")||json_duplicate_key(q->body,q->body_len,"tempo")||json_duplicate_key(q->body,q->body_len,"fade_seconds")){err(r,400,LE_INVALID,"Noise fields must not be duplicated");return;}
   if(json_get_string(q->body,"source",source,sizeof(source))<0){err(r,400,LE_INVALID,"source must be white, pink, brown or heartbeat");return;}
   if(json_get_string(q->body,"colour",colour,sizeof(colour))<0){err(r,400,LE_INVALID,"colour must be white, pink or brown");return;}
   if(!source[0]&&colour[0])snprintf(source,sizeof(source),"%s",colour);
   if(source[0]&&strcmp(source,"white")&&strcmp(source,"pink")&&strcmp(source,"brown")&&strcmp(source,"heartbeat")){err(r,400,LE_INVALID,"source must be white, pink, brown or heartbeat");return;}
   {int bf=json_get_string(q->body,"bed",bed,sizeof(bed));if(bf<0||(bf>0&&strcmp(bed,"none")&&strcmp(bed,"pink")&&strcmp(bed,"brown"))){err(r,400,LE_INVALID,"bed must be none, pink or brown");return;}}
   if(json_get_int(q->body,"level",&level)<0||json_get_int(q->body,"minutes",&minutes)<0){err(r,400,LE_INVALID,"level and minutes must be numbers");return;}
   if(level<1||level>100||minutes<0||minutes>600){err(r,400,LE_INVALID,"level 1-100 and minutes 0-600");return;}
   if(opt_int_field(q,"tempo",&nr.tempo,40,100)){err(r,400,LE_INVALID,"tempo must be 40-100");return;}
   if(opt_int_field(q,"fade_seconds",&nr.fade_seconds,0,600)){err(r,400,LE_INVALID,"fade_seconds must be 0-600");return;}
   if(nr.fade_seconds>0&&minutes>0&&nr.fade_seconds>minutes*60){err(r,400,LE_INVALID,"fade_seconds must not exceed the timer");return;}
   snprintf(nr.source,sizeof(nr.source),"%s",source[0]?source:"white");
   if(bed[0])snprintf(nr.bed,sizeof(nr.bed),"%s",bed);
   nr.level=level;nr.minutes=minutes;
   rc=le_start_noise_ex(c->backend,&nr);
   if(rc){err(r,rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?501:503,rc,"Sleep noise could not be started");return;}
   api_log(c,"info","Sleep noise started");audio_json(c,r);return;}
  if(!strcmp(q->method,"DELETE")){
   rc=le_stop_noise(c->backend);
   if(rc){err(r,501,rc,"Sleep noise could not be stopped");return;}
   api_log(c,"info","Sleep noise stopped");audio_json(c,r);return;}
  method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/led")){if(!strcmp(q->method,"GET")){led_json(c,r);return;}if(!strcmp(q->method,"PUT")){int rr,gg,bb,visualizer_enabled,visualizer_field=json_get_bool(q->body,"visualizer_enabled",&visualizer_enabled),listening_direction,direction_field=json_get_bool(q->body,"listening_direction",&listening_direction);if(visualizer_field<0||direction_field<0)rc=LE_INVALID;if(!rc&&json_get_int(q->body,"r",&rr)>0&&json_get_int(q->body,"g",&gg)>0&&json_get_int(q->body,"b",&bb)>0){if(rr<0||rr>255||gg<0||gg>255||bb<0||bb>255)rc=LE_INVALID;else rc=le_set_led_colour(c->backend,(uint8_t)rr,(uint8_t)gg,(uint8_t)bb);}if(!rc&&json_get_int(q->body,"brightness",&v)>0)rc=le_set_led_brightness(c->backend,v);if(!rc&&visualizer_field>0)rc=le_set_led_visualizer_enabled(c->backend,visualizer_enabled);/* Opt-in directional listening ring (PR #531): ledd persists it. */if(!rc&&direction_field>0)rc=le_set_led_listening_direction(c->backend,listening_direction);if(rc){err(r,rc==LE_INVALID?400:501,rc,"LED setting could not be applied");return;}event_bus_publish(&c->events,"led","{\"changed\":true}");led_json(c,r);return;}}
 if(!strcmp(p,"/api/v1/led/test")&&!strcmp(q->method,"POST")){rc=le_run_led_test(c->backend);if(rc)err(r,501,rc,"LED test is not available");else ok(r,"{\"testing\":true}");return;}
 if(!strcmp(p,"/api/v1/led/idle")){
  char mode[16];
  if(strcmp(q->method,"PUT")){method_not_allowed(r);return;}
  int auto_off=-1,auto_off_field;long long auto_off_value=0;
  if(json_duplicate_key(q->body,q->body_len,"mode")||json_get_string(q->body,"mode",mode,sizeof(mode))<1||(strcmp(mode,"off")&&strcmp(mode,"indicator")&&strcmp(mode,"always")&&strcmp(mode,"aurora"))){err(r,400,LE_INVALID,"mode must be off, indicator, always or aurora");return;}
  /* Optional idle auto-off (#323): one of the offered times, never clamped. */
  auto_off_field=json_get_int64(q->body,"auto_off_minutes",&auto_off_value);
  if(json_duplicate_key(q->body,q->body_len,"auto_off_minutes")||auto_off_field<0||(auto_off_field>0&&auto_off_value!=0&&auto_off_value!=5&&auto_off_value!=10&&auto_off_value!=30&&auto_off_value!=60)){err(r,400,LE_INVALID,"auto_off_minutes must be 0, 5, 10, 30 or 60");return;}
  auto_off=(int)auto_off_value;
  if(!auto_off_field)auto_off=-1;
  rc=le_set_led_idle_mode(c->backend,mode,auto_off);
  if(rc){err(r,rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?501:503,rc,"Idle mode could not be applied");return;}
  api_log(c,"info","LED idle mode updated");led_json(c,r);return;}
 if(!strcmp(p,"/api/v1/led/sleep")){
  struct le_led_sleep_request sr;
  if(strcmp(q->method,"PUT")){method_not_allowed(r);return;}
  memset(&sr,0,sizeof(sr));sr.brightness=-1;sr.period_ms=-1;sr.timer_minutes=-1;sr.restore_on_boot=-1;
  if(json_duplicate_key(q->body,q->body_len,"mode")||json_get_string(q->body,"mode",sr.mode,sizeof(sr.mode))<1){err(r,400,LE_INVALID,"mode must be off, solid or pulse");return;}
  if(strcmp(sr.mode,"off")&&strcmp(sr.mode,"solid")&&strcmp(sr.mode,"pulse")){err(r,400,LE_INVALID,"mode must be off, solid or pulse");return;}
  if(opt_int_field(q,"brightness",&sr.brightness,0,20)){err(r,400,LE_INVALID,"brightness must be 0-20");return;}
  if(opt_int_field(q,"period_ms",&sr.period_ms,3000,15000)){err(r,400,LE_INVALID,"period_ms must be 3000-15000");return;}
  if(opt_int_field(q,"timer_minutes",&sr.timer_minutes,0,720)){err(r,400,LE_INVALID,"timer_minutes must be 0-720");return;}
  if(opt_bool_field(q,"restore_on_boot",&sr.restore_on_boot)){err(r,400,LE_INVALID,"restore_on_boot must be a boolean");return;}
  rc=le_set_led_sleep(c->backend,&sr);
  if(rc){err(r,rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?501:503,rc,"Sleep light could not be applied");return;}
  api_log(c,"info","Sleep light updated");led_json(c,r);return;}
 if(!strcmp(p,"/api/v1/system/ntp")){if(!strcmp(q->method,"PUT")){ntp_put(c,q,r);return;}if(!strcmp(q->method,"GET")){ntp_json(c,r,NULL);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/system/timezone")){if(!strcmp(q->method,"PUT")){if(timezone_put(c,q->body,r))return;rc=persist_configuration(c);timezone_put_pinned=0;if(rc){err(r,503,rc,"Timezone could not be saved");return;}api_log(c,"info","Timezone updated");out(r,200,"{\"ok\":true,\"data\":{\"timezone\":\"%s\",\"name\":\"%s\",\"source\":\"%s\",\"applies\":\"now\"},\"error\":null}",c->timezone,c->timezone_name,c->timezone_source);return;}if(!strcmp(q->method,"GET")){timezone_sync_from_file(c);out(r,200,"{\"ok\":true,\"data\":{\"timezone\":\"%s\",\"name\":\"%s\",\"source\":\"%s\"},\"error\":null}",c->timezone,c->timezone_name,c->timezone_source);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/dnd")){if(!strcmp(q->method,"GET")){out(r,200,"{\"ok\":true,\"data\":{\"enabled\":%s},\"error\":null}",c->do_not_disturb?"true":"false");return;}if(!strcmp(q->method,"PUT")){int en;if(json_get_bool(q->body,"enabled",&en)<1){err(r,400,LE_INVALID,"enabled must be true or false");return;}rc=le_set_do_not_disturb(c->backend,en);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,"Do not disturb could not be applied");return;}c->do_not_disturb=en?1:0;api_log(c,"info",en?"Do not disturb turned on":"Do not disturb turned off");out(r,200,"{\"ok\":true,\"data\":{\"enabled\":%s},\"error\":null}",c->do_not_disturb?"true":"false");return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/led/night")){if(!strcmp(q->method,"PUT")){int en,st,e2;if(json_get_bool(q->body,"enabled",&en)<1||json_get_int(q->body,"start_minute",&st)<1||json_get_int(q->body,"end_minute",&e2)<1||st<0||st>1439||e2<0||e2>1439){err(r,400,LE_INVALID,"Night mode needs enabled, start_minute and end_minute (0-1439)");return;}rc=le_set_led_night(c->backend,en,st,e2);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,"Night mode could not be applied");return;}api_log(c,"info","Night mode updated");led_json(c,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/led/profile")&&!strcmp(q->method,"PUT")){char name[24];struct le_led_profile profile;memset(&profile,0,sizeof(profile));if(json_get_string(q->body,"name",name,sizeof(name))<1||json_get_int(q->body,"r",&v)<1||v<0||v>255){err(r,400,LE_INVALID,"A valid LED profile and colour are required");return;}profile.r=(uint8_t)v;if(json_get_int(q->body,"g",&v)<1||v<0||v>255){err(r,400,LE_INVALID,"LED colour is invalid");return;}profile.g=(uint8_t)v;if(json_get_int(q->body,"b",&v)<1||v<0||v>255){err(r,400,LE_INVALID,"LED colour is invalid");return;}profile.b=(uint8_t)v;profile.brightness=100;if(json_get_int(q->body,"brightness",&v)>0){if(v<0||v>100){err(r,400,LE_INVALID,"LED brightness is invalid");return;}profile.brightness=v;}rc=le_set_led_profile(c->backend,name,&profile);if(rc){err(r,rc==LE_INVALID?400:501,rc,"LED profile could not be saved");return;}event_bus_publish(&c->events,"led","{\"changed\":true}");led_json(c,r);return;}
 if(!strcmp(p,"/api/v1/network/pairing")){pairing_handle(c,q,r);return;}
 if(!strncmp(p,"/api/v1/peer/proof",18)&&(p[18]==0||p[18]=='?')){peer_proof(c,q,r);return;}
 if(!strcmp(p,"/api/v1/peer/command")){if(!strcmp(q->method,"POST")){peer_command(c,q,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/peer/settings")){if(!strcmp(q->method,"POST")){peer_settings(c,q,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/peer/announce")){if(!strcmp(q->method,"POST")){peer_announce(c,q,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/network/broadcast")){if(!strcmp(q->method,"POST")){broadcast_json(c,q,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/network/settings/copy")){if(!strcmp(q->method,"POST")){settings_copy_json(c,q,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/network/groups")||!strncmp(p,"/api/v1/network/groups/",23)){groups_handle(c,q,r);return;}
 if(!strcmp(p,"/api/v1/network/peers")){if(!strcmp(q->method,"GET")||!strcmp(q->method,"HEAD")){peers_json(c,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/network")){if(!strcmp(q->method,"GET")){net_json(c,r);return;}if(!strcmp(q->method,"PUT")){char host[64];int changed=0;{char m[64],canon[24];int k;for(k=0;k<2;k++){const char*key=k?"bt_mac":"wifi_mac";int result=json_get_string(q->body,key,m,sizeof(m));if(result<0){err(r,400,LE_INVALID,"MAC override must be a string no longer than 63 bytes");return;}if(result>0&&m[0]&&!mac_override_valid(m,canon,sizeof(canon))){err(r,400,LE_INVALID,"MAC address must be six hex octets and must not be multicast");return;}}}if(json_get_string(q->body,"hostname",host,sizeof(host))>0){rc=le_set_hostname(c->backend,host);changed=1;if(rc){err(r,rc==LE_INVALID?400:501,rc,"Hostname could not be applied");return;}}if(json_get_bool(q->body,"ssh",&v)>0){c->net_ssh=v;changed=1;}if(json_get_bool(q->body,"api_lan",&v)>0){c->net_api_lan=v;changed=1;}if(json_get_bool(q->body,"discoverable",&v)>0){c->discoverable=v?1:0;changed=1;}if(json_get_bool(q->body,"nearest_answers",&v)>0){c->nearest_answers=v?1:0;changed=1;}{char m[64],canon[24];int k;for(k=0;k<2;k++){const char*key=k?"bt_mac":"wifi_mac";char*dst=k?c->mac_bt:c->mac_wifi;size_t cap=k?sizeof(c->mac_bt):sizeof(c->mac_wifi);int result=json_get_string(q->body,key,m,sizeof(m));if(result<0){err(r,400,LE_INVALID,"MAC override must be a string no longer than 63 bytes");return;}if(result==0)continue;if(!m[0]){dst[0]=0;changed=1;continue;}if(!mac_override_valid(m,canon,sizeof(canon))){err(r,400,LE_INVALID,"MAC address must be six hex octets and must not be multicast");return;}snprintf(dst,cap,"%s",canon);changed=1;}}if(!changed){err(r,400,LE_INVALID,"No supported network setting was supplied");return;}if(persist_configuration(c)){err(r,503,LE_IO,"Network settings could not be saved");return;}net_json(c,r);return;}}if(!strcmp(p,"/api/v1/network/wifi/scan")&&!strcmp(q->method,"GET")){struct le_wifi_scan s;rc=le_scan_wifi(c->backend,&s);if(rc){err(r,501,rc,"Wi-Fi scan failed");return;}if(wifi_scan_json(r,&s)<0){err(r,503,LE_IO,"Wi-Fi scan response is too large");return;}return;}
 if(!strcmp(p,"/api/v1/network/recovery")){
  if(!strcmp(q->method,"PUT")){
   int enabled,auto_enabled,timeout;
   if(json_duplicate_key(q->body,q->body_len,"enabled")||json_duplicate_key(q->body,q->body_len,"auto_enabled")||json_duplicate_key(q->body,q->body_len,"timeout_seconds")){err(r,400,LE_INVALID,"Recovery fields must not be duplicated");return;}
   if(json_get_bool(q->body,"enabled",&enabled)<1||json_get_bool(q->body,"auto_enabled",&auto_enabled)<1||json_get_int(q->body,"timeout_seconds",&timeout)<1){err(r,400,LE_INVALID,"enabled, auto_enabled and timeout_seconds are required");return;}
   if(timeout<30||timeout>600){err(r,400,LE_INVALID,"timeout_seconds must be 30-600");return;}
   rc=le_recovery_configure(c->backend,enabled,auto_enabled,timeout*1000);
   if(rc){err(r,rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?501:503,rc,"Recovery settings could not be applied");return;}
   api_log(c,"info","Recovery settings updated");net_json(c,r);return;}
  method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/network/recovery/prepare")){
  char data[LE_ADAPTER_MSG_MAX];int prepare_rc;
  if(!strcmp(q->method,"POST")){
   prepare_rc=le_recovery_prepare(c->backend,data,sizeof(data));
   if(prepare_rc){err(r,prepare_rc==LE_INVALID?409:prepare_rc==LE_NOT_SUPPORTED?501:503,prepare_rc,prepare_rc==LE_INVALID?"Recovery password is unavailable in this mode":"Recovery password could not be prepared");return;}
   r->status=200;strcpy(r->type,"application/json; charset=utf-8");
   r->length=(size_t)snprintf(r->body,sizeof(r->body),"{\"ok\":true,\"data\":%s,\"error\":null}",data);
   if(r->length>=sizeof(r->body)){err(r,503,LE_IO,"Recovery response is too large");return;}
   api_log(c,"info","Recovery password prepared for the owner");
   return;}
  method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/network/recovery/stop")){
  if(!strcmp(q->method,"POST")){rc=le_recovery_stop(c->backend);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,"Recovery mode could not be stopped");return;}api_log(c,"info","Recovery mode stopped");net_json(c,r);return;}
  method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/network/wifi/connect")&&!strcmp(q->method,"POST")){struct le_wifi_credentials w;int security_result;memset(&w,0,sizeof(w));if(json_get_string(q->body,"ssid",w.ssid,sizeof(w.ssid))<1){err(r,400,LE_INVALID,"SSID is required");return;}json_get_string(q->body,"password",w.password,sizeof(w.password));security_result=json_get_string(q->body,"security",w.security,sizeof(w.security));if(security_result<0||(security_result>0&&!api_valid_wifi_security(w.security))){memset(w.password,0,sizeof(w.password));err(r,400,LE_INVALID,"security must be open, wpa2, or wpa3");return;}if(security_result==0)strcpy(w.security,"wpa2");rc=le_connect_wifi(c->backend,&w);memset(w.password,0,sizeof(w.password));if(rc){err(r,rc==LE_INVALID?400:503,rc,"Wi-Fi connection failed");return;}event_bus_publish(&c->events,"network","{\"state\":\"connecting\"}");ok(r,"{\"state\":\"connecting\"}");return;}if(!strcmp(p,"/api/v1/network/wifi/disconnect")&&!strcmp(q->method,"POST")){rc=le_disconnect_wifi(c->backend);if(rc)err(r,501,rc,"Wi-Fi disconnect is unavailable");else ok(r,"{\"state\":\"disconnected\"}");return;}
 if(!strcmp(p,"/api/v1/wake-word")){if(!strcmp(q->method,"GET")){wake_json(c,r);return;}if(!strcmp(q->method,"PUT")){struct le_wake_config old=c->wake_config;rc=api_apply_wake_configuration(c,q->body,"sensitivity");if(rc){err(r,rc==LE_INVALID?400:501,rc,"Wake-word setting could not be applied");return;}/* The boot-time restore already applies wake_sensitivity, but nothing ever wrote it back, so every reboot silently reverted the wake word and sensitivity to the daemon defaults. */rc=persist_configuration(c);if(rc){(void)le_set_wake_engine(c->backend,old.wake_engine);(void)le_set_wake_word_sensitivity(c->backend,config_wake_sensitivity(&old));c->wake_config=old;c->configured_wake_sensitivity=config_wake_sensitivity(&old);c->wake_config_dirty=0;err(r,503,rc,"Wake-word setting could not be saved");return;}wake_json(c,r);return;}}if(!strcmp(p,"/api/v1/wake-word/test")&&!strcmp(q->method,"POST")){rc=le_test_wake_word(c->backend);if(rc)err(r,409,rc,"Wake-word trigger failed");else ok(r,"{\"detected\":true}");return;}
 if(!strcmp(p,"/api/v1/buttons")){if(!strcmp(q->method,"PUT")){char short_action[32],long_action[32],action_value[24],action_long_value[24],action_sounds[192];char old_short[sizeof(c->button_short)],old_long[sizeof(c->button_long)],old_action[sizeof(c->button_action)],old_action_long[sizeof(c->button_action_long)],old_sounds[sizeof(c->button_action_sounds)];int old_tones=c->button_tones,old_action_brightness=c->button_action_brightness,old_mute_brightness=c->button_mute_brightness;int short_field,long_field,sounds_field,action_long_field;int tones,tones_field,action_field,action_brightness_field,mute_brightness_field,action_brightness,mute_brightness;memcpy(old_short,c->button_short,sizeof(old_short));memcpy(old_long,c->button_long,sizeof(old_long));memcpy(old_action,c->button_action,sizeof(old_action));memcpy(old_action_long,c->button_action_long,sizeof(old_action_long));memcpy(old_sounds,c->button_action_sounds,sizeof(old_sounds));short_field=json_get_string(q->body,"short_press",short_action,sizeof(short_action));long_field=json_get_string(q->body,"long_press",long_action,sizeof(long_action));tones_field=json_get_bool(q->body,"tones",&tones);action_field=json_get_string(q->body,"action",action_value,sizeof(action_value));action_long_field=json_get_string(q->body,"action_long",action_long_value,sizeof(action_long_value));action_brightness_field=json_get_int(q->body,"action_brightness",&action_brightness);sounds_field=json_get_string(q->body,"action_sounds",action_sounds,sizeof(action_sounds));mute_brightness_field=json_get_int(q->body,"mute_brightness",&mute_brightness);if(short_field<0||long_field<0||tones_field<0||action_field<0||action_brightness_field<0||mute_brightness_field<0||(action_field>0&&!button_action_valid(action_value))||action_long_field<0||(action_long_field>0&&!button_action_long_valid(action_long_value))||sounds_field<0||(sounds_field>0&&!button_sound_list_valid(action_sounds))||(action_brightness_field>0&&(action_brightness<0||action_brightness>100))||(mute_brightness_field>0&&(mute_brightness<0||mute_brightness>100))){err(r,400,LE_INVALID,"Button settings are invalid");return;}if(!(short_field>0||long_field>0||tones_field>0||action_field>0||action_long_field>0||sounds_field>0||action_brightness_field>0||mute_brightness_field>0)){err(r,400,LE_INVALID,"Button settings are invalid");return;}if(short_field>0)strcpy(c->button_short,short_action);if(long_field>0)strcpy(c->button_long,long_action);{int t;if(json_get_bool(q->body,"tones",&t)>0)c->button_tones=t?1:0;}{char a[24];if(json_get_string(q->body,"action",a,sizeof(a))>0&&button_action_valid(a))strcpy(c->button_action,a);}if(action_long_field>0)strcpy(c->button_action_long,action_long_value);if(sounds_field>0)snprintf(c->button_action_sounds,sizeof(c->button_action_sounds),"%s",action_sounds);{int ab;if(json_get_int(q->body,"action_brightness",&ab)>0&&ab>=0&&ab<=100)c->button_action_brightness=ab;}{int mb;if(json_get_int(q->body,"mute_brightness",&mb)>0&&mb>=0&&mb<=100)c->button_mute_brightness=mb;}rc=persist_configuration(c);if(rc){memcpy(c->button_short,old_short,sizeof(old_short));memcpy(c->button_long,old_long,sizeof(old_long));memcpy(c->button_action,old_action,sizeof(old_action));memcpy(c->button_action_long,old_action_long,sizeof(old_action_long));memcpy(c->button_action_sounds,old_sounds,sizeof(old_sounds));c->button_tones=old_tones;c->button_action_brightness=old_action_brightness;c->button_mute_brightness=old_mute_brightness;err(r,503,rc,"Button settings could not be saved");return;}}buttons_json(c,r);return;}
 if(!strcmp(p,"/api/v1/voice/clips")){if(!strcmp(q->method,"GET")){voice_clips_list(r);return;}if(!strcmp(q->method,"PUT")){voice_clips_settings(q,r);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/voice/clips/clear")){if(!strcmp(q->method,"POST")){voice_clips_clear_route(r);return;}method_not_allowed(r);return;}
 if(!strncmp(p,"/api/v1/voice/clips/",strlen("/api/v1/voice/clips/"))){const char*id=p+strlen("/api/v1/voice/clips/");if(!strcmp(q->method,"GET")){voice_clip_download(r,id);return;}if(!strcmp(q->method,"DELETE")){voice_clip_delete_route(r,id);return;}method_not_allowed(r);return;}
 if(!strcmp(p,"/api/v1/privacy")&&!strcmp(q->method,"PUT")&&json_get_int(q->body,"log_retention_hours",&v)>0&&(v==24||v==168||v==720))c->privacy_log_hours=v;
 if(!strcmp(p,"/api/v1/privacy")){if(!strcmp(q->method,"PUT")){if(json_get_bool(q->body,"local_only",&v)>0)c->privacy_local_only=v;if(json_get_bool(q->body,"diagnostic_telemetry",&v)>0)c->privacy_telemetry=v;if(json_get_bool(q->body,"crash_reports",&v)>0)c->privacy_crash_reports=v;{char retention[16];if(json_get_string(q->body,"audio_retention",retention,sizeof(retention))>0)c->privacy_audio_retention=strcmp(retention,"none")!=0;}}out(r,200,"{\"ok\":true,\"data\":{\"local_only\":%s,\"audio_retention\":\"%s\",\"diagnostic_telemetry\":%s,\"log_retention_hours\":%d,\"crash_reports\":%s},\"error\":null}",c->privacy_local_only?"true":"false",c->privacy_audio_retention?"24h":"none",c->privacy_telemetry?"true":"false",c->privacy_log_hours,c->privacy_crash_reports?"true":"false");return;}if(!strcmp(p,"/api/v1/buttons")){ok(r,"{\"short_press\":\"start_listening\",\"long_press\":\"pairing_mode\",\"hardware_mute\":true}");return;}if(!strcmp(p,"/api/v1/sendspin")){if(strcmp(q->method,"GET")){method_not_allowed(r);return;}sendspin_status_json(c,r);return;}if(!strcmp(p,"/api/v1/sendspin/pairing")){if(strcmp(q->method,"POST")){method_not_allowed(r);return;}sendspin_pairing_json(c,r);return;}if(!strcmp(p,"/api/v1/sendspin/unpaired-access")){if(strcmp(q->method,"PUT")){method_not_allowed(r);return;}sendspin_unpaired_json(c,r,q);return;}if(!strcmp(p,"/api/v1/sendspin/unpair")){if(strcmp(q->method,"POST")){method_not_allowed(r);return;}sendspin_unpair_json(c,r);return;}if(!strncmp(p,"/api/v1/integrations",20)){if(!strcmp(q->method,"PUT")){int enabled;if(json_get_bool(q->body,"enabled",&enabled)<1){err(r,400,LE_INVALID,"Enabled must be a boolean");return;}if(strstr(p,"home-assistant")){if(enabled)c->integrations|=1u;else c->integrations&=~1u;}else if(strstr(p,"mqtt")){if(enabled)c->integrations|=2u;else c->integrations&=~2u;}else if(strstr(p,"rest")){c->net_api_lan=enabled;}else if(strstr(p,"spotify")){rc=le_set_spotify_enabled(c->backend,enabled);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:(rc==LE_INVALID?400:503),rc,"Spotify Connect is not available on this image");return;}if(enabled)c->integrations|=32u;else c->integrations&=~32u;}else if(strstr(p,"airplay2")){rc=le_set_airplay_enabled(c->backend,enabled);if(rc){err(r,rc==LE_INVALID?400:501,rc,"AirPlay 2 control could not be applied");return;}if(enabled)c->integrations|=16u;else c->integrations&=~16u;}else if(strstr(p,"bluetooth")){rc=le_set_bluetooth_enabled(c->backend,enabled);if(rc){err(r,rc==LE_INVALID?400:501,rc,"Bluetooth control could not be applied");return;}if(enabled)c->integrations|=8u;else c->integrations&=~8u;}else if(strstr(p,"sendspin")){rc=le_set_sendspin_enabled(c->backend,enabled);if(rc){err(r,rc==LE_INVALID?400:(rc==LE_NOT_SUPPORTED?501:503),rc,"Sendspin is not available on this image");return;}if(enabled)c->integrations|=64u;else c->integrations&=~64u;}else{err(r,404,LE_INVALID,"Integration was not found");return;}}out(r,200,"{\"ok\":true,\"data\":{\"items\":[{\"id\":\"home-assistant\",\"name\":\"Home Assistant\",\"enabled\":%s},{\"id\":\"mqtt\",\"name\":\"MQTT\",\"enabled\":%s},{\"id\":\"rest\",\"name\":\"Local REST API\",\"enabled\":%s,\"forced\":%s},{\"id\":\"bluetooth\",\"name\":\"Bluetooth audio\",\"enabled\":%s},{\"id\":\"airplay2\",\"name\":\"AirPlay 2\",\"enabled\":%s},{\"id\":\"spotify\",\"name\":\"Spotify Connect\",\"enabled\":%s,\"installed\":%s},{\"id\":\"sendspin\",\"name\":\"Sendspin (Music Assistant)\",\"enabled\":%s,\"installed\":%s}]},\"error\":null}",(c->integrations&1u)?"true":"false",(c->integrations&2u)?"true":"false",(c->allow_insecure_lan||c->net_api_lan)?"true":"false",c->allow_insecure_lan?"true":"false",(c->integrations&8u)?"true":"false",(c->integrations&16u)?"true":"false",(spotify_enabled(c)?"true":"false"),spotify_installed(c)?"true":"false",(c->integrations&64u)?"true":"false",sendspin_installed(c)?"true":"false");return;}
 if(!strcmp(p,"/api/v1/system")&&!strcmp(q->method,"GET")){system_json(c,r);return;}
 if(!strcmp(p,"/api/v1/system/boot")){if(strcmp(q->method,"GET")){method_not_allowed(r);return;}boot_control_json(r);return;}
 if(!strcmp(p,"/api/v1/provenance")&&!strcmp(q->method,"GET")){provenance_json(r);return;}
 if(!strcmp(p,"/api/v1/system/update")&&!strcmp(q->method,"GET")){update_status_json(c,r);return;}
 if(!strcmp(p,"/api/v1/system/update/automatic")){int enabled;if(strcmp(q->method,"PUT")){method_not_allowed(r);return;}if(!update_fetch_supported(c)){err(r,501,LE_NOT_SUPPORTED,"GitHub OTA updates are unavailable on this image");return;}if(json_get_bool(q->body,"enabled",&enabled)<1){err(r,400,LE_INVALID,"Enabled must be a boolean");return;}rc=run_init_command(update_fetch_path(),enabled?"enable-automatic":"disable-automatic");if(rc){err(r,503,rc,"Automatic update preference could not be saved");return;}api_log(c,"info",enabled?"Automatic OTA installation enabled":"Automatic OTA installation disabled");update_status_json(c,r);return;}
 if(!strcmp(p,"/api/v1/system/update/channel")){char channel[16];if(!api_update_channel_authorize(c,q,r,channel,sizeof(channel)))return;if(run_init_command(update_fetch_path(),!strcmp(channel,"dev")?"set-channel-dev":"set-channel-stable")){err(r,503,LE_IO,"Update channel could not be saved");return;}api_log(c,"info","OTA update channel changed");update_status_json(c,r);return;}
 if((!strcmp(p,"/api/v1/system/reboot")||!strcmp(p,"/api/v1/system/reboot-bootloader")||!strcmp(p,"/api/v1/system/shutdown")||!strcmp(p,"/api/v1/system/factory-reset"))&&!strcmp(q->method,"POST")){if(strcmp(q->confirm,"confirm-device-action")){err(r,403,LE_AUTH,"A valid destructive-action confirmation token is required");return;}rc=strstr(p,"factory-reset")?le_factory_reset(c->backend):strstr(p,"shutdown")?le_shutdown(c->backend):strstr(p,"reboot-bootloader")?le_reboot_bootloader(c->backend):le_reboot(c->backend);if(rc){err(r,rc==LE_NOT_SUPPORTED?501:503,rc,rc==LE_NOT_SUPPORTED?"Device action is not available":"Device action failed");return;}api_log(c,"warning",p);ok(r,"{\"accepted\":true}");return;}
 if(!strcmp(p,"/api/v1/logs")&&!strcmp(q->method,"GET")){logs_json(c,r);return;}if(!strcmp(p,"/api/v1/logs/stream")&&!strcmp(q->method,"GET")){logs_stream_json(c,r);return;}if(!strcmp(p,"/api/v1/storage/usb/play")&&!strcmp(q->method,"POST")){usb_play_json(c,q,r);return;}if(!strncmp(p,"/api/v1/storage/usb",19)&&(p[19]==0||p[19]=='?')&&!strcmp(q->method,"GET")){usb_storage_json(c,q,r);return;}if(!strcmp(p,"/api/v1/diagnostics/kernel")&&!strcmp(q->method,"GET")){kernel_log_json(c,r);return;}if(!strcmp(p,"/api/v1/diagnostics")&&!strcmp(q->method,"GET")){diagnostics_json(c,r);return;}if(!strcmp(p,"/api/v1/diagnostics/export")){if(strcmp(q->method,"POST")){method_not_allowed(r);return;}diagnostics_export_json(c,r);return;}
 if(!strcmp(p,"/api/v1/events")&&!strcmp(q->method,"GET")){struct le_event e[8];size_t n,i,used=0;n=event_bus_since(&c->events,0,e,8);r->status=200;strcpy(r->type,"text/event-stream");for(i=0;i<n;i++)used+=(size_t)snprintf(r->body+used,sizeof(r->body)-used,"id: %lu\nevent: %s\ndata: %s\n\n",e[i].id,e[i].type,e[i].data);used+=(size_t)snprintf(r->body+used,sizeof(r->body)-used,"event: status\ndata: {\"refresh\":true}\n\n");r->length=used;return;}
#ifdef LE_DEV_CONTROLS
 if(!strcmp(p,"/api/v1/dev/mock")&&!strcmp(q->method,"POST")&&c->dev_controls){char a[64],v2[128];if(json_get_string(q->body,"action",a,sizeof(a))<1){err(r,400,LE_INVALID,"Mock action is required");return;}if(json_get_string(q->body,"value",v2,sizeof(v2))<1)v2[0]=0;rc=le_backend_mock_control(c->backend,a,v2);if(rc)err(r,400,rc,"Mock control rejected");else ok(r,"{\"applied\":true}");return;}
#endif
 err(r,404,LE_INVALID,"API endpoint was not found");}

#undef api_handle
static int handle_voice_pipeline(struct api_context *c,
                                 const struct api_request *q,
                                 struct api_response *r)
{
    int rc;
    unsigned old_integrations;
    char old_mode[sizeof(c->voice_pipeline_mode)];
    char old_previous[sizeof(c->voice_pipeline_previous_mode)];
    int old_previous_valid;
    int old_local_only;

    if (strcmp(q->path, "/api/v1/voice-pipeline"))
        return 0;
    ensure_voice_pipeline_config(c);
    old_integrations = c->integrations;
    snprintf(old_mode, sizeof(old_mode), "%s", c->voice_pipeline_mode);
    snprintf(old_previous, sizeof(old_previous), "%s",
             c->voice_pipeline_previous_mode);
    old_previous_valid = c->voice_pipeline_previous_valid;
    old_local_only = c->privacy_local_only;
    if (!strcmp(q->method, "GET")) {
        voice_pipeline_json(c, r);
        return 1;
    }
    if (strcmp(q->method, "PUT")) {
        method_not_allowed(r);
        return 1;
    }
    if (voice_pipeline_restart_pending()) {
        err(r, 409, LE_BUSY,
            "A voice pipeline restart is already in progress");
        return 1;
    }
    if (!q->body || !q->body_len) {
        err(r, 400, LE_INVALID,
            "Voice pipeline configuration is required");
        return 1;
    }
    voice_transition_capture(c);
    rc = voice_pipeline_update(c, q->body);
    if (rc) {
        voice_transition.context=NULL;
        err(r, 400, rc,
            "Voice pipeline mode, endpoints, model, or voice is invalid");
        return 1;
    }
    if (!strcmp(c->voice_pipeline_mode, "home-assistant") &&
        strcmp(old_mode, "home-assistant")) {
        /* A direct selection of Home Assistant must remember the previous
           pipeline in the same way the integration toggle does, otherwise a
           later disable restores local instead of the custom pipeline the
           owner was using. */
        snprintf(c->voice_pipeline_previous_mode,
                 sizeof(c->voice_pipeline_previous_mode), "%s", old_mode);
        c->voice_pipeline_previous_valid =
            !strcmp(old_mode, "local") || !strcmp(old_mode, "custom");
    }
    if (!strcmp(c->voice_pipeline_mode, "home-assistant"))
        c->integrations |= 1u;
    else
        c->integrations &= ~1u;
    rc = persist_configuration(c);
    if (rc) {
        c->integrations = old_integrations;
        snprintf(c->voice_pipeline_mode, sizeof(c->voice_pipeline_mode),
                 "%s", old_mode);
        snprintf(c->voice_pipeline_previous_mode,
                 sizeof(c->voice_pipeline_previous_mode), "%s", old_previous);
        c->voice_pipeline_previous_valid = old_previous_valid;
        c->privacy_local_only = old_local_only;
        voice_transition_restore();voice_transition.context=NULL;
        err(r, 503, rc, "Voice pipeline configuration could not be saved");
        return 1;
    }
    /* The mock backend has no daemons to restart, so a pipeline transition is a
       no-op there. Select it the same way the integration toggle does, so a
       direct home-assistant selection records its previous mode and reports
       success instead of failing the capability check the toggle bypasses. */
    rc = !strcmp(le_backend_mode(c->backend), "mock")
        ? LE_OK : apply_voice_pipeline_mode(c->voice_pipeline_mode);
    if (rc == LE_BUSY) {
        if (voice_pipeline_restart_pending()) {
            voice_pipeline_json(c, r);
            r->status = 202;
            return 1;
        }
        /* A very short restart may have completed between fork() and the
         * non-blocking reap above. Treat that as an ordinary completed result
         * rather than turning the launch marker into a false 503. */
        rc = voice_pipeline_restart_result;
        if (rc == LE_OK) {
            api_log(c, "info", "voice pipeline daemons restarted");
            voice_pipeline_json(c, r);
            return 1;
        }
    }
    if (rc) {
        c->integrations = old_integrations;
        snprintf(c->voice_pipeline_mode, sizeof(c->voice_pipeline_mode),
                 "%s", old_mode);
        snprintf(c->voice_pipeline_previous_mode,
                 sizeof(c->voice_pipeline_previous_mode), "%s", old_previous);
        c->voice_pipeline_previous_valid = old_previous_valid;
        c->privacy_local_only = old_local_only;
        voice_transition_restore();voice_transition.context=NULL;
        (void)persist_configuration(c);
        err(r, rc == LE_NOT_SUPPORTED ? 501 : 503, rc,
            "Voice pipeline configuration could not be applied");
        return 1;
    }
    voice_transition.context=NULL;
    api_log(c, "info", "Voice pipeline configuration applied");
    voice_pipeline_json(c, r);
    return 1;
}
/* Anonymous active-device ping (telemetry Tier 0).  Platform's libreecho-ping
   writes the exact body it will send next and the outcome of the last attempt
   as ping-* files directly in /data/libreecho/update (a new /data/libreecho
   directory would fail the boot data contract on older slots); the Privacy page shows both verbatim so the
   owner can see every byte that leaves the device.  It carries no device
   identifier.  The owner can switch it off: privacy_active_ping in the saved
   configuration, which libreecho-ping reads before every attempt. */
#define ACTIVE_PING_ENDPOINT "https://stats.libreecho.org/v1/ping"
static const char *active_ping_dir(void)
{
    const char *dir = getenv("LIBREECHO_PING_STATE");
    return dir && dir[0] ? dir : "/data/libreecho/update";
}
/* The payload is shown as raw JSON, so accept only the character set the
   sender can produce; anything else is reported as unavailable. */
static int active_ping_payload_safe(const char *s)
{
    size_t n = strlen(s);
    if (n < 2 || n > 255 || s[0] != '{' || s[n - 1] != '}')
        return 0;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
              (*s >= '0' && *s <= '9') || strchr("{}\":,._-", *s)))
            return 0;
    return 1;
}
static void active_ping_json(char *dst, size_t size, int enabled)
{
    char path[256], payload[320] = "", result[24] = "", http[8] = "", period[16] = "";
    FILE *f;
    snprintf(path, sizeof(path), "%s/ping-next-payload", active_ping_dir());
    if ((f = fopen(path, "r"))) {
        if (!fgets(payload, sizeof(payload), f))
            payload[0] = 0;
        fclose(f);
        payload[strcspn(payload, "\r\n")] = 0;
    }
    if (!active_ping_payload_safe(payload))
        snprintf(payload, sizeof(payload), "null");
    snprintf(path, sizeof(path), "%s/ping-status", active_ping_dir());
    key_from_file(path, "result", result, sizeof(result));
    key_from_file(path, "http", http, sizeof(http));
    key_from_file(path, "period", period, sizeof(period));
    if (strcmp(result, "sent") && strcmp(result, "rejected") && strcmp(result, "failed") &&
        strcmp(result, "disabled"))
        result[0] = 0;
    if (strspn(http, "0123456789") != strlen(http))
        http[0] = 0;
    if (strspn(period, "0123456789-W") != strlen(period))
        period[0] = 0;
    snprintf(dst, size,
        "{\"enabled\":%s,\"can_disable\":true,\"schema_version\":1,"
        "\"endpoint\":\"" ACTIVE_PING_ENDPOINT "\",\"frequency\":\"once per week, month and year\","
        "\"user_agent\":\"libreecho-ping/1\",\"ip_stored\":false,"
        "\"fields\":["
        "{\"name\":\"v\",\"meaning\":\"Schema version\"},"
        "{\"name\":\"hw\",\"meaning\":\"Hardware model (radar or biscuit)\"},"
        "{\"name\":\"ver\",\"meaning\":\"LibreEcho version\"},"
        "{\"name\":\"ch\",\"meaning\":\"Update channel (dev or stable)\"},"
        "{\"name\":\"build\",\"meaning\":\"Short build hash, development builds only\"},"
        "{\"name\":\"wk\",\"meaning\":\"ISO week (UTC)\"},"
        "{\"name\":\"mo\",\"meaning\":\"Month (UTC)\"},"
        "{\"name\":\"yr\",\"meaning\":\"Year (UTC)\"},"
        "{\"name\":\"w\",\"meaning\":\"1 if first ping this week\"},"
        "{\"name\":\"m\",\"meaning\":\"1 if first ping this month\"},"
        "{\"name\":\"y\",\"meaning\":\"1 if first ping this year\"},"
        "{\"name\":\"i\",\"meaning\":\"Sent once, on this install's first counted ping; absent afterwards\"}],"
        "\"next_payload\":%s,\"last\":%s%s%s%s%s%s%s}",
        enabled ? "true" : "false",
        payload,
        result[0] ? "{\"result\":\"" : "null", result[0] ? result : "",
        result[0] ? "\",\"http\":\"" : "", result[0] ? http : "",
        result[0] ? "\",\"period\":\"" : "", result[0] ? period : "",
        result[0] ? "\"}" : "");
}
static void privacy_json(struct api_context *c, struct api_response *r)
{
    const char *effective, *state, *state_error;
    char url[512], error[256], ping[2048];
    state=audio_retention_state(c,&effective,&state_error);
    json_escape(url,sizeof(url),c->privacy_audio_remote_url);
    json_escape(error,sizeof(error),state_error);
    active_ping_json(ping,sizeof(ping),c->privacy_active_ping);
    out(r,200,"{\"ok\":true,\"data\":{\"active_device_ping\":%s,\"local_only\":%s,\"audio_retention\":\"%s\",\"audio_retention_mode\":\"%s\",\"audio_retention_hours\":%d,\"audio_retention_max_mb\":%d,\"audio_remote_destination\":{\"configured\":%s,\"url\":\"%s\",\"transport\":\"https-post\",\"authentication\":\"required-out-of-band\",\"credential_state\":\"not-configured\",\"available\":%s,\"state\":\"%s\",\"effective_mode\":\"%s\",\"fallback\":\"disabled\",\"last_error\":\"%s\"},\"diagnostic_telemetry\":%s,\"log_retention_hours\":%d,\"crash_reports\":%s},\"error\":null}",ping,c->privacy_local_only?"true":"false",c->privacy_audio_mode,c->privacy_audio_mode,c->privacy_audio_retention_hours,c->privacy_audio_max_mb,c->privacy_audio_remote_url[0]?"true":"false",url,remote_retention_transport_available(c)?"true":"false",state,effective,error,c->privacy_telemetry?"true":"false",c->privacy_log_hours,c->privacy_crash_reports?"true":"false");
}
static int handle_privacy(struct api_context *c,
                          const struct api_request *q,
                          struct api_response *r)
{
    char mode[16], remote_url[256];
    const char *effective_mode, *effective_remote_url;
    int parsed, value, hours, max_mb;
    int mode_present=0, hours_present=0, max_present=0, url_present=0;
    int rc;
    if (strcmp(q->path, "/api/v1/privacy"))
        return 0;
    if (!strcmp(q->method, "GET")) {
        privacy_json(c,r);
        return 1;
    }
    if (strcmp(q->method, "PUT")) {
        method_not_allowed(r);
        return 1;
    }
    parsed=json_get_bool(q->body,"local_only",&value);
    if(parsed<0){err(r,400,LE_INVALID,"local_only must be a boolean");return 1;}
    if(parsed>0&&value&&(!strcmp(c->voice_pipeline_mode,"custom")||!strcmp(c->voice_pipeline_mode,"home-assistant"))){err(r,409,LE_BUSY,"Disable the network voice pipeline before requiring local processing");return 1;}
    /* Top-level only: a nested "enabled" (for example the read-only
       active_device_ping block echoed back) must not switch the ping. */
    parsed=json_get_top_level_bool(q->body,q->body_len,"active_device_ping_enabled",&value);
    if(parsed<0){err(r,400,LE_INVALID,"active_device_ping_enabled must be a boolean");return 1;}
    if(parsed>0)c->privacy_active_ping=value;
    parsed=json_get_bool(q->body,"diagnostic_telemetry",&value);
    if(parsed<0){err(r,400,LE_INVALID,"diagnostic_telemetry must be a boolean");return 1;}
    if(parsed>0)c->privacy_telemetry=value;
    parsed=json_get_bool(q->body,"crash_reports",&value);
    if(parsed<0){err(r,400,LE_INVALID,"crash_reports must be a boolean");return 1;}
    if(parsed>0)c->privacy_crash_reports=value;
    parsed=json_get_string(q->body,"audio_retention",mode,sizeof(mode));
    if(parsed<0){err(r,400,LE_INVALID,"audio_retention must be none, local, or remote");return 1;}
    if(parsed>0){if(!strcmp(mode,"24h"))strcpy(mode,"local");if(!audio_retention_mode_valid(mode)){err(r,400,LE_INVALID,"audio_retention must be none, local, or remote");return 1;}mode_present=1;}
    parsed=json_get_string(q->body,"audio_retention_mode",mode,sizeof(mode));
    if(parsed<0||(parsed>0&&!audio_retention_mode_valid(mode))){err(r,400,LE_INVALID,"audio_retention_mode must be none, local, or remote");return 1;}
    if(parsed>0)mode_present=1;
    parsed=json_get_int(q->body,"audio_retention_hours",&hours);
    if(parsed<0||(parsed>0&&!audio_retention_hours_valid(hours))){err(r,400,LE_INVALID,"audio_retention_hours must be 24, 168, or 720");return 1;}
    if(parsed>0)hours_present=1;
    parsed=json_get_int(q->body,"audio_retention_max_mb",&max_mb);
    if(parsed<0||(parsed>0&&!audio_retention_max_mb_valid(max_mb))){err(r,400,LE_INVALID,"audio_retention_max_mb must be 16, 64, or 256");return 1;}
    if(parsed>0)max_present=1;
    parsed=json_get_string(q->body,"audio_remote_url",remote_url,sizeof(remote_url));
    if(parsed<0||(parsed>0&&remote_url[0]&&!audio_remote_url_valid(remote_url))){err(r,400,LE_INVALID,"audio_remote_url must be an HTTPS URL without embedded credentials");return 1;}
    if(parsed>0)url_present=1;
    effective_mode=mode_present?mode:c->privacy_audio_mode;
    effective_remote_url=url_present?remote_url:c->privacy_audio_remote_url;
    if(!strcmp(effective_mode,"remote")&&!effective_remote_url[0]){err(r,400,LE_INVALID,"A remote HTTPS destination is required for remote retention");return 1;}
    if(parsed>0&&url_present)snprintf(c->privacy_audio_remote_url,sizeof(c->privacy_audio_remote_url),"%s",remote_url);
    if(mode_present)snprintf(c->privacy_audio_mode,sizeof(c->privacy_audio_mode),"%s",mode);
    if(hours_present)c->privacy_audio_retention_hours=hours;
    if(max_present)c->privacy_audio_max_mb=max_mb;
    if(mode_present)c->privacy_audio_retention=strcmp(c->privacy_audio_mode,"none")!=0;
    parsed=json_get_int(q->body,"log_retention_hours",&value);
    if(parsed<0||(parsed>0&&!audio_retention_hours_valid(value))){err(r,400,LE_INVALID,"log_retention_hours must be 24, 168, or 720");return 1;}
    if(parsed>0)c->privacy_log_hours=value;
    parsed=json_get_bool(q->body,"local_only",&value);
    if(parsed>0)c->privacy_local_only=value;
    rc=persist_configuration(c);
    if(rc){err(r,503,rc,"Privacy configuration could not be saved");return 1;}
    privacy_json(c,r);
    return 1;
}
static void after_integration_change(struct api_context *c,
                                     const struct api_request *q,
                                     struct api_response *r)
{
    char old_mode[sizeof(c->voice_pipeline_mode)];
    char old_previous[sizeof(c->voice_pipeline_previous_mode)];
    int old_previous_valid;
    int old_local_only;
    unsigned old_integrations;
    int enabled;
    int home_assistant_change = 0;
    int rc;

    if (strcmp(q->method, "PUT") ||
        strncmp(q->path, "/api/v1/integrations/", 21) ||
        r->status != 200)
        return;
    if (!strstr(q->path, "home-assistant") ||
        json_get_bool(q->body, "enabled", &enabled) != 1)
        return;

    ensure_voice_pipeline_config(c);
    snprintf(old_mode, sizeof(old_mode), "%s", c->voice_pipeline_mode);
    snprintf(old_previous, sizeof(old_previous), "%s",
             c->voice_pipeline_previous_mode);
    old_previous_valid = c->voice_pipeline_previous_valid;
    old_local_only = c->privacy_local_only;
    /* The inner handler already changed bit 1. The old mode is authoritative;
     * inverting the request corrupts a duplicate enable/disable while pending. */
    old_integrations = (c->integrations & ~1u) |
        (!strcmp(c->voice_pipeline_mode, "home-assistant") ? 1u : 0u);
    if(voice_pipeline_restart_pending()){
        c->integrations=old_integrations;
        err(r,409,LE_BUSY,"A voice pipeline restart is already in progress");return;
    }
    voice_transition_capture(c);voice_transition.ha_bit=old_integrations&1u;
    if (enabled ? strcmp(c->voice_pipeline_mode, "home-assistant") != 0
                : !strcmp(c->voice_pipeline_mode, "home-assistant")) {
        home_assistant_change = 1;
        if (enabled) {
            if (strcmp(c->voice_pipeline_mode, "home-assistant")) {
                snprintf(c->voice_pipeline_previous_mode,
                         sizeof(c->voice_pipeline_previous_mode), "%s",
                         c->voice_pipeline_mode);
                c->voice_pipeline_previous_valid =
                    !strcmp(c->voice_pipeline_mode, "local") ||
                    !strcmp(c->voice_pipeline_mode, "custom");
                snprintf(c->voice_pipeline_mode,
                         sizeof(c->voice_pipeline_mode), "%s",
                         "home-assistant");
                /* Activating Home Assistant sends microphone audio to the
                   network, so the persisted local-only requirement must be
                   cleared in the same transactional transition. The privacy
                   endpoint already rejects creating this state directly;
                   leaving the flag set would persist a self-contradictory
                   configuration that the API cannot author. */
                c->privacy_local_only = 0;
            }
        } else if (!strcmp(c->voice_pipeline_mode, "home-assistant")) {
            if (c->voice_pipeline_previous_valid)
                snprintf(c->voice_pipeline_mode,
                         sizeof(c->voice_pipeline_mode), "%s",
                         c->voice_pipeline_previous_mode);
            else
                snprintf(c->voice_pipeline_mode,
                         sizeof(c->voice_pipeline_mode), "%s", "local");
            c->voice_pipeline_previous_valid = 0;
        }
    }
    if (home_assistant_change && voice_pipeline_restart_pending()) {
        c->integrations = old_integrations;
        snprintf(c->voice_pipeline_mode, sizeof(c->voice_pipeline_mode),
                 "%s", old_mode);
        snprintf(c->voice_pipeline_previous_mode,
                 sizeof(c->voice_pipeline_previous_mode), "%s", old_previous);
        c->voice_pipeline_previous_valid = old_previous_valid;
        c->privacy_local_only = old_local_only;
        err(r, 409, LE_BUSY, "A voice pipeline restart is already in progress");
        return;
    }
    if (home_assistant_change && !strcmp(le_backend_mode(c->backend), "linux") &&
        enabled && access(LE_INIT_ESPHOMED, X_OK) < 0) {
        c->integrations = old_integrations;
        snprintf(c->voice_pipeline_mode, sizeof(c->voice_pipeline_mode),
                 "%s", old_mode);
        snprintf(c->voice_pipeline_previous_mode,
                 sizeof(c->voice_pipeline_previous_mode), "%s", old_previous);
        c->voice_pipeline_previous_valid = old_previous_valid;
        c->privacy_local_only = old_local_only;
        voice_transition_restore();voice_transition.context=NULL;
        err(r, 501, LE_NOT_SUPPORTED,
            "Home Assistant voice pipeline is not installed");
        return;
    }
    c->integrations = enabled ? c->integrations | 1u : c->integrations & ~1u;
    rc = persist_configuration(c);
    if (rc) {
        c->integrations = old_integrations;
        snprintf(c->voice_pipeline_mode, sizeof(c->voice_pipeline_mode),
                 "%s", old_mode);
        snprintf(c->voice_pipeline_previous_mode,
                 sizeof(c->voice_pipeline_previous_mode), "%s", old_previous);
        c->voice_pipeline_previous_valid = old_previous_valid;
        c->privacy_local_only = old_local_only;
        voice_transition_restore();voice_transition.context=NULL;
        err(r, 503, rc, "Integration configuration could not be saved");
        return;
    }
    if (home_assistant_change) {
        rc = !strcmp(le_backend_mode(c->backend), "mock")
            ? LE_OK : apply_voice_pipeline_mode(c->voice_pipeline_mode);
        if (rc == LE_BUSY) {
            voice_pipeline_json(c, r);
            r->status = 202;
            return;
        }
        if (rc) {
            c->integrations = old_integrations;
            snprintf(c->voice_pipeline_mode,
                     sizeof(c->voice_pipeline_mode), "%s", old_mode);
            snprintf(c->voice_pipeline_previous_mode,
                     sizeof(c->voice_pipeline_previous_mode), "%s", old_previous);
            c->voice_pipeline_previous_valid = old_previous_valid;
            c->privacy_local_only = old_local_only;
            voice_transition_restore();voice_transition.context=NULL;
            (void)persist_configuration(c);
            err(r, rc == LE_NOT_SUPPORTED ? 501 : 503, rc,
                "Integration configuration could not be applied");
        }
    }
    voice_transition.context=NULL;
}
/* Owner-editable Home Assistant link target. Saving it never restarts the
 * voice pipeline; it only changes where the web UI's setup link points. */
static int handle_home_assistant(struct api_context *c,const struct api_request *q,struct api_response *r)
{
    char url[200],escaped[400],previous[sizeof c->home_assistant_url],key[45];struct le_esphome_config esphome;int rc,field;
    if(strcmp(q->path,"/api/v1/home-assistant"))return 0;
    if(!strcmp(q->method,"PUT")){
        field=q->body?json_get_string(q->body,"url",url,sizeof url):-1;
        if(field!=1||!home_assistant_url_valid(url)){err(r,400,LE_INVALID,"url must be an http:// or https:// Home Assistant address");return 1;}
        snprintf(previous,sizeof previous,"%s",c->home_assistant_url);
        snprintf(c->home_assistant_url,sizeof c->home_assistant_url,"%s",url);
        rc=persist_configuration(c);
        if(rc){snprintf(c->home_assistant_url,sizeof c->home_assistant_url,"%s",previous);err(r,503,rc,"Home Assistant address could not be saved");return 1;}
        api_log(c,"info","Home Assistant address updated");
    }else if(strcmp(q->method,"GET")){method_not_allowed(r);return 1;}
    /* The ESPHome API key is what Home Assistant asks for when adding the
       satellite -- the web equivalent of reading `api: encryption: key:` from
       an ESPHome YAML. Revealed only here: authenticated owner, Home Assistant
       mode, once libreecho-esphomed has generated it. Status, config, logs and
       exports never carry it. */
    key[0]=0;
    if((c->integrations&1u)&&!config_esphome_read(c->config_path,&esphome))
        snprintf(key,sizeof key,"%s",esphome.esphome_noise_key);
    volatile_zero(&esphome,sizeof esphome);
    json_escape(escaped,sizeof escaped,home_assistant_url(c));
    out(r,200,"{\"ok\":true,\"data\":{\"url\":\"%s\",\"default_url\":\"%s\",\"encryption_key\":\"%s\"},\"error\":null}",escaped,LE_HOME_ASSISTANT_URL_DEFAULT,key);
    volatile_zero(key,sizeof key);
    return 1;
}
#define api_handle_inner(c,q,r) do { \
    if (!handle_home_assistant((c),(q),(r)) && \
        !handle_voice_pipeline((c),(q),(r)) && \
        !handle_privacy((c),(q),(r))) { \
        api_handle_inner((c),(q),(r)); \
        after_integration_change((c),(q),(r)); \
    } \
} while (0)
int api_request_authorize(struct api_context*c,const struct api_request*q,struct api_response*r){return security(c,q,r)&&(!changing(q->method)||!q->body_len||peer_command_path(q)||body_ok(q,r));}
/* Owner-staged wake models (docs/OPERATIONS.md). Listing is read-only; upload
   is chunked because a model is megabytes and a request body is 16 KiB. */
#define LE_WAKE_MODEL_PREFIX "/api/v1/wake-word/models"
#define LE_WAKE_MODEL_B64_MAX 11000
struct wake_model_listing{char*body;size_t used,cap;int first,truncated;};
static int wake_model_paths_for(const struct api_context*c,struct le_wake_model_paths*p){return c->config_path[0]&&!le_wake_model_paths_from_config(c->config_path,p)?0:-1;}
static void wake_model_listed(const struct le_wake_model_entry*e,void*opaque){struct wake_model_listing*s=opaque;char name[160],reason[320];int n;json_escape(name,sizeof(name),e->name);json_escape(reason,sizeof(reason),e->reason);n=snprintf(s->body+s->used,s->cap-s->used,"%s{\"name\":\"%s\",\"valid\":%s,\"reason\":\"%s\",\"bytes\":%lu,\"selected\":%s}",s->first?"":",",name,e->valid?"true":"false",reason,e->bytes,e->selected?"true":"false");if(n<0||(size_t)n>=s->cap-s->used){s->truncated=1;return;}s->used+=(size_t)n;s->first=0;}
static void wake_models_get(struct api_context*c,struct api_response*r){struct le_wake_model_paths p;struct wake_model_listing s;char selected[LE_WAKE_MODEL_NAME_MAX]="",sel_json[LE_WAKE_MODEL_NAME_MAX+4]="null";int sel;s.cap=65536;s.body=malloc(s.cap);if(!s.body){err(r,503,LE_IO,"Wake-word models are not available");return;}s.used=0;s.first=1;s.truncated=0;if(wake_model_paths_for(c,&p)){free(s.body);err(r,503,LE_IO,"Wake-word models are not available");return;}sel=le_wake_model_selection_read(&p,selected,sizeof(selected));if(sel==1)snprintf(sel_json,sizeof(sel_json),"\"%s\"",selected);s.body[0]='\0';(void)le_wake_model_scan(&p,wake_model_listed,&s);s.body[s.used]='\0';out(r,200,"{\"ok\":true,\"data\":{\"stock\":{\"name\":\"%s\",\"wake_word\":\"%s\"},\"selected\":%s,\"selection_error\":%s,\"models\":[%s],\"truncated\":%s,\"limits\":{\"files\":3,\"file_bytes_max\":%lu,\"chunk_bytes_max\":%lu}},\"error\":null}",LE_WAKE_MODEL_STOCK_NAME,LE_WAKE_MODEL_STOCK_PHRASE,sel_json,sel<0?"true":"false",s.body,s.truncated?"true":"false",(unsigned long)LE_WAKE_MODEL_MAX_BYTES,(unsigned long)LE_WAKE_MODEL_STAGE_CHUNK_MAX);free(s.body);}
static int wake_model_route(struct api_context*c,const struct api_request*q,struct api_response*r){
    if(!strncmp(q->path,"/api/v1/wake-word/",strlen("/api/v1/wake-word/")))wake_config_refresh(c);
    /* ExecuTorch's three-file custom store must never be offered to TFLite.
       Keep its selection intact when the experimental engine is active. */
    if(!strcmp(c->wake_config.wake_engine,"microwakeword")&&(!strncmp(q->path,LE_WAKE_MODEL_PREFIX,strlen(LE_WAKE_MODEL_PREFIX))||!strcmp(q->path,"/api/v1/wake-word/model"))){
        if(!strcmp(q->path,LE_WAKE_MODEL_PREFIX)&&!strcmp(q->method,"GET")){ok(r,"{\"wake_engine\":\"microwakeword\",\"stock\":{\"name\":\"alexa\",\"wake_word\":\"Alexa\"},\"selected\":null,\"selection_error\":false,\"models\":[],\"truncated\":false,\"limits\":{\"files\":2,\"file_bytes_max\":0,\"chunk_bytes_max\":0}}");return 1;}
        if(!strcmp(q->path,"/api/v1/wake-word/model")&&!strcmp(q->method,"PUT")){char model[64];int field=json_get_string_top_level(q->body,"model",model,sizeof model);if(field==1&&(!model[0]||!strcmp(model,"alexa"))&&!json_duplicate_key(q->body,q->body_len,"model")){ok(r,"{\"selected\":null,\"restart_required\":false}");return 1;}}
        err(r,400,LE_INVALID,"microWakeWord supports its bundled Alexa JSON/TFLite pair only; ExecuTorch model folders are incompatible");return 1;
    }

    struct le_wake_model_paths p;char name[LE_WAKE_MODEL_NAME_MAX+1],file[32],text[LE_WAKE_MODEL_B64_MAX+1],reason[320],esc[400];const char*rest,*tail,*slash;unsigned char bytes[LE_WAKE_MODEL_STAGE_CHUNK_MAX];long long offset;unsigned long staged=0;int rc,decoded;size_t n;
    if(!strcmp(q->path,"/api/v1/wake-word/model")){
        if(strcmp(q->method,"PUT")){method_not_allowed(r);return 1;}
        if(wake_model_paths_for(c,&p)){err(r,503,LE_IO,"Wake-word models are not available");return 1;}
        strcpy(name,"\x01");
        if(json_get_string(q->body,"model",name,sizeof(name))<0||!strcmp(name,"\x01")){err(r,400,LE_INVALID,"The model field is required; use alexa_v0.1 for the stock model");return 1;}
        rc=le_wake_model_select(&p,name);
        if(rc==LE_WAKE_MODEL_STORE_OK){char data[640];int stock=!name[0]||!strcmp(name,LE_WAKE_MODEL_STOCK_NAME);json_escape(esc,sizeof(esc),name);snprintf(data,sizeof(data),"{\"selected\":\"%s\",\"restart_required\":true}",esc);if(stock)snprintf(data,sizeof(data),"{\"selected\":null,\"restart_required\":true}");ok(r,data);return 1;}
        if(rc==LE_WAKE_MODEL_STORE_NOT_FOUND){err(r,404,LE_NOT_SUPPORTED,"No model with that name is installed");return 1;}
        if(rc==LE_WAKE_MODEL_STORE_INVALID){err(r,400,LE_INVALID,"The model name is invalid or the folder does not pass the model check");return 1;}
        err(r,503,LE_IO,"The wake-word selection could not be saved");return 1;
    }
    n=strlen(LE_WAKE_MODEL_PREFIX);
    if(strncmp(q->path,LE_WAKE_MODEL_PREFIX,n)||(q->path[n]!='\0'&&q->path[n]!='/'))return 0;
    if(q->path[n]=='\0'){if(strcmp(q->method,"GET")){method_not_allowed(r);return 1;}wake_models_get(c,r);return 1;}
    if(wake_model_paths_for(c,&p)){err(r,503,LE_IO,"Wake-word models are not available");return 1;}
    rest=q->path+n+1;slash=strchr(rest,'/');tail=slash?slash+1:"";
    {size_t length=slash?(size_t)(slash-rest):strlen(rest);if(length>=sizeof(name)){err(r,404,LE_NOT_SUPPORTED,"No model with that name is installed");return 1;}memcpy(name,rest,length);name[length]='\0';}
    if(!tail[0]){
        if(strcmp(q->method,"DELETE")){method_not_allowed(r);return 1;}
        rc=le_wake_model_delete(&p,name);
        if(rc==LE_WAKE_MODEL_STORE_OK){char data[640];json_escape(esc,sizeof(esc),name);snprintf(data,sizeof(data),"{\"deleted\":\"%s\"}",esc);ok(r,data);return 1;}
        if(rc==LE_WAKE_MODEL_STORE_CONFLICT){err(r,409,LE_BUSY,"The selected model cannot be removed; select the stock model first");return 1;}
        if(rc==LE_WAKE_MODEL_STORE_NOT_FOUND){err(r,404,LE_NOT_SUPPORTED,"No model with that name is installed");return 1;}
        if(rc==LE_WAKE_MODEL_STORE_INVALID){err(r,400,LE_INVALID,"The model name is invalid");return 1;}
        err(r,503,LE_IO,"The model could not be removed");return 1;
    }
    if(!strcmp(tail,"commit")){
        if(strcmp(q->method,"POST")){method_not_allowed(r);return 1;}
        rc=le_wake_model_commit(&p,name,reason,sizeof(reason));
        if(rc==LE_WAKE_MODEL_STORE_OK){char data[640];json_escape(esc,sizeof(esc),name);snprintf(data,sizeof(data),"{\"installed\":\"%s\",\"restart_required\":true}",esc);ok(r,data);return 1;}
        if(rc==LE_WAKE_MODEL_STORE_CONFLICT){err(r,409,LE_BUSY,"A model with this name already exists");return 1;}
        if(rc==LE_WAKE_MODEL_STORE_NOT_FOUND){err(r,404,LE_NOT_SUPPORTED,"Nothing has been uploaded under this name");return 1;}
        if(rc==LE_WAKE_MODEL_STORE_INVALID){json_escape(esc,sizeof(esc),reason[0]?reason:"model rejected");char msg[700];snprintf(msg,sizeof(msg),"Model rejected: %s",esc);err(r,422,LE_INVALID,msg);return 1;}
        err(r,503,LE_IO,"The model could not be installed");return 1;
    }
    if(!strncmp(tail,"files/",6)){
        if(strcmp(q->method,"POST")){method_not_allowed(r);return 1;}
        if(strlen(tail+6)>=sizeof(file)){err(r,400,LE_INVALID,"Unknown model file");return 1;}
        strcpy(file,tail+6);
        offset=-1;(void)json_get_int64(q->body,"offset",&offset);
        if(offset<0){err(r,400,LE_INVALID,"offset is required");return 1;}
        if(json_get_string(q->body,"data",text,sizeof(text))<=0){err(r,400,LE_INVALID,"data (base64) is required");return 1;}
        decoded=le_wake_model_base64_decode(text,strlen(text),bytes,sizeof(bytes));
        if(decoded<=0){err(r,400,LE_INVALID,"data is not valid base64 or is too large");return 1;}
        rc=le_wake_model_stage_chunk(&p,name,file,(unsigned long)offset,bytes,(size_t)decoded,&staged);
        if(rc==LE_WAKE_MODEL_STORE_OK){char data[640];json_escape(esc,sizeof(esc),file);snprintf(data,sizeof(data),"{\"file\":\"%s\",\"staged_bytes\":%lu}",esc,staged);ok(r,data);return 1;}
        if(rc==LE_WAKE_MODEL_STORE_CONFLICT){err(r,409,LE_BUSY,"A model with this name already exists");return 1;}
        if(rc==LE_WAKE_MODEL_STORE_INVALID){err(r,400,LE_INVALID,"Chunk rejected: unknown file, wrong offset, or file too large");return 1;}
        err(r,503,LE_IO,"The chunk could not be stored");return 1;
    }
    err(r,404,LE_NOT_SUPPORTED,"Not found");return 1;
}

/* Owner-supplied HTTPS certificate and private CA trust. Both sets of files live
   in the configuration directory beside the self-signed pair that main.c
   manages. A custom certificate is read per TLS connection, so a replacement
   applies to the next connection without a restart; the trust bundle is read
   when a service starts (news reads it on each refresh). */
void api_set_tls_dir(struct api_context*c,const char*dir)
{
    if(!c||!dir)return;
    snprintf(c->tls_dir,sizeof(c->tls_dir),"%s",dir);
    snprintf(news_trust_dir,sizeof(news_trust_dir),"%s",dir);
}
static int tls_file_path(const struct api_context*c,char*out,size_t size,const char*name)
{
    int n;
    if(!c->tls_dir[0])return 0;
    n=snprintf(out,size,"%s/%s",c->tls_dir,name);
    return n>0&&(size_t)n<size;
}
static const char*system_ca_path(void)
{
    static const char*const fallback[]={"/usr/local/share/libreecho/cacert.pem","/etc/ssl/certs/ca-certificates.crt"};
    const char*env=getenv("LIBREECHO_SYSTEM_CA");
    size_t i;
    if(env&&*env)return env;
    for(i=0;i<sizeof(fallback)/sizeof(fallback[0]);i++)if(!access(fallback[i],R_OK))return fallback[i];
    return fallback[0];
}
static unsigned char*read_bounded_file(const char*path,size_t*len)
{
    const long limit=4L*1024*1024;
    FILE*f;long n;unsigned char*b;size_t got;
    f=fopen(path,"rb");
    if(!f)return 0;
    if(fseek(f,0,SEEK_END)||(n=ftell(f))<0||n>limit||fseek(f,0,SEEK_SET)){fclose(f);return 0;}
    b=malloc((size_t)n+1);
    if(!b){fclose(f);return 0;}
    got=fread(b,1,(size_t)n,f);
    fclose(f);
    if(got!=(size_t)n){free(b);return 0;}
    b[n]=0;
    *len=(size_t)n;
    return b;
}
static int write_trust_bundle(const struct api_context*c,const char*ca_pem,size_t ca_len)
{
    char bundle[384];
    unsigned char*base,*all;
    size_t base_len=0,total;
    int rc=LE_IO;
    if(!tls_file_path(c,bundle,sizeof(bundle),"trust-bundle.pem"))return LE_IO;
    base=read_bounded_file(system_ca_path(),&base_len);
    if(!base)return LE_IO;
    all=malloc(base_len+ca_len+3);
    if(all){
        memcpy(all,base,base_len);
        total=base_len;
        all[total++]='\n';
        memcpy(all+total,ca_pem,ca_len);
        total+=ca_len;
        all[total++]='\n';
        rc=le_tls_install_file(bundle,(const char*)all,total,1);
        free(all);
    }
    free(base);
    return rc;
}
static void https_certificate_report(struct api_context*c,struct api_response*r)
{
    char cert[384],marker[384],na[32]={0},fp[128]={0};
    int custom;
    if(!tls_file_path(c,cert,sizeof(cert),"https-cert.pem")||!tls_file_path(c,marker,sizeof(marker),LE_TLS_CUSTOM_MARKER)){err(r,503,LE_IO,"The configuration directory is unavailable");return;}
    custom=!access(marker,F_OK)&&!access(cert,R_OK);
    if(!access(cert,R_OK))le_tls_cert_info(cert,na,sizeof(na),fp,sizeof(fp));
    out(r,200,"{\"ok\":true,\"data\":{\"tls_available\":%s,\"custom\":%s,\"https_expires\":\"%s\",\"https_fingerprint\":\"%s\"},\"error\":null}",le_tls_available()?"true":"false",custom?"true":"false",na,fp);
}
static void https_certificate_put(struct api_context*c,const struct api_request*q,struct api_response*r)
{
    char cert_path[384],key_path[384],marker[384],*cert,*key;
    size_t cap=q->body_len+1,cn,kn;
    int rc;
    if(!le_tls_available()){err(r,501,LE_NOT_SUPPORTED,"HTTPS is not available in this build");return;}
    if(!tls_file_path(c,cert_path,sizeof(cert_path),"https-cert.pem")||!tls_file_path(c,key_path,sizeof(key_path),"https-key.pem")||!tls_file_path(c,marker,sizeof(marker),LE_TLS_CUSTOM_MARKER)){err(r,503,LE_IO,"The configuration directory is unavailable");return;}
    cert=malloc(cap);
    key=malloc(cap);
    if(!cert||!key){free(cert);free(key);err(r,503,LE_IO,"The certificate could not be read");return;}
    cert[0]=key[0]=0;
    if(json_get_text(q->body,"certificate_pem",cert,cap)<=0||json_get_text(q->body,"private_key_pem",key,cap)<=0){free(cert);free(key);err(r,400,LE_INVALID,"certificate_pem and private_key_pem are required");return;}
    cn=strlen(cert);
    kn=strlen(key);
    rc=le_tls_check_certificate_pair(cert,cn,key,kn);
    if(rc!=LE_OK){free(cert);free(key);err(r,400,LE_INVALID,"The certificate and private key must be a matching PEM pair that has not expired");return;}
    /* Order matters: the marker goes first and comes back last. A crash before
       the final step leaves no marker, and the next boot regenerates a valid
       self-signed pair instead of serving a mismatched one. */
    unlink(marker);
    rc=le_tls_install_file(key_path,key,kn,0);
    if(rc==LE_OK)rc=le_tls_install_file(cert_path,cert,cn,1);
    if(rc==LE_OK)rc=le_tls_install_file(marker,"custom\n",7,0);
    free(cert);
    free(key);
    if(rc!=LE_OK){err(r,503,LE_IO,"The certificate could not be saved");return;}
    api_log(c,"info","Custom HTTPS certificate installed");
    https_certificate_report(c,r);
}
static void https_certificate_reset(struct api_context*c,struct api_response*r)
{
    char cert_path[384],key_path[384],marker[384];
    if(!le_tls_available()){err(r,501,LE_NOT_SUPPORTED,"HTTPS is not available in this build");return;}
    if(!tls_file_path(c,cert_path,sizeof(cert_path),"https-cert.pem")||!tls_file_path(c,key_path,sizeof(key_path),"https-key.pem")||!tls_file_path(c,marker,sizeof(marker),LE_TLS_CUSTOM_MARKER)){err(r,503,LE_IO,"The configuration directory is unavailable");return;}
    unlink(marker);
    unlink(cert_path);
    unlink(key_path);
    if(le_tls_ensure_self_signed(cert_path,key_path,"libreecho")!=LE_OK){err(r,503,LE_IO,"A self-signed certificate could not be created");return;}
    api_log(c,"info","Custom HTTPS certificate removed; self-signed certificate restored");
    https_certificate_report(c,r);
}
static void https_private_ca(struct api_context*c,const struct api_request*q,struct api_response*r)
{
    char ca_path[384],bundle[384],*pem;
    size_t cap=q->body_len+1,n;
    int count,rc;
    if(!tls_file_path(c,ca_path,sizeof(ca_path),"private-ca.pem")||!tls_file_path(c,bundle,sizeof(bundle),"trust-bundle.pem")){err(r,503,LE_IO,"The configuration directory is unavailable");return;}
    if(!strcmp(q->method,"GET")){out(r,200,"{\"ok\":true,\"data\":{\"tls_available\":%s,\"configured\":%s},\"error\":null}",le_tls_available()?"true":"false",access(ca_path,R_OK)?"false":"true");return;}
    if(!strcmp(q->method,"DELETE")){unlink(bundle);unlink(ca_path);api_log(c,"info","Private certificate authority removed");out(r,200,"{\"ok\":true,\"data\":{\"configured\":false},\"error\":null}");return;}
    if(strcmp(q->method,"PUT")){method_not_allowed(r);return;}
    if(!le_tls_available()){err(r,501,LE_NOT_SUPPORTED,"HTTPS is not available in this build");return;}
    pem=malloc(cap);
    if(!pem){err(r,503,LE_IO,"The certificate could not be read");return;}
    pem[0]=0;
    if(json_get_text(q->body,"ca_pem",pem,cap)<=0){free(pem);err(r,400,LE_INVALID,"ca_pem is required");return;}
    n=strlen(pem);
    count=le_tls_check_ca_bundle(pem,n);
    if(count<=0){free(pem);err(r,400,LE_INVALID,"ca_pem must hold one or more PEM CA certificates");return;}
    rc=write_trust_bundle(c,pem,n);
    if(rc==LE_OK){rc=le_tls_install_file(ca_path,pem,n,1);if(rc!=LE_OK)unlink(bundle);}
    free(pem);
    if(rc!=LE_OK){err(r,503,LE_IO,"The private CA could not be saved; the system CA bundle must be present");return;}
    api_log(c,"info","Private certificate authority added; news uses it now, LLM, HA and live services on their next start");
    out(r,200,"{\"ok\":true,\"data\":{\"configured\":true,\"certificates\":%d},\"error\":null}",count);
}
static void https_route(struct api_context*c,const struct api_request*q,struct api_response*r)
{
    if(!strcmp(q->path,"/api/v1/https/certificate")){
        if(!strcmp(q->method,"GET"))https_certificate_report(c,r);
        else if(!strcmp(q->method,"PUT"))https_certificate_put(c,q,r);
        else if(!strcmp(q->method,"DELETE"))https_certificate_reset(c,r);
        else method_not_allowed(r);
        return;
    }
    https_private_ca(c,q,r);
}
void api_handle(struct api_context*c,const struct api_request*q,struct api_response*r){int rc;(void)voice_pipeline_restart_advance(0);if(!api_request_authorize(c,q,r))return;if(!strcmp(q->path,"/api/v1/setup/current")){if(!strcmp(q->method,"GET"))setup_json(c,r);else method_not_allowed(r);return;}if(wake_model_route(c,q,r))return;if(!strcmp(q->path,"/api/v1/https/certificate")||!strcmp(q->path,"/api/v1/https/private-ca")){https_route(c,q,r);return;}if(!strcmp(q->path,"/api/v1/setup")){if(!strcmp(q->method,"GET")){setup_json(c,r);return;}if(!strcmp(q->method,"POST")){rc=setup_apply(c,q->body);if(rc){err(r,rc==LE_BUSY?409:rc==LE_INVALID?400:rc==LE_NOT_SUPPORTED?501:503,rc,rc==LE_BUSY?"Initial setup has already been completed":rc==LE_INVALID?"Setup details are invalid or incomplete":rc==LE_NOT_SUPPORTED?"A required hardware adapter is not available":setup_failure_message(c));return;}api_log(c,"info","Initial setup completed; access-point handoff requested");event_bus_publish(&c->events,"device_state","{\"setup_completed\":true}");ok(r,"{\"completed\":true,\"network_state\":\"connecting\",\"ap_mode_exit_required\":true,\"password_stored\":false}");return;}method_not_allowed(r);return;}if((!strcmp(q->path,"/api/v1")||!strcmp(q->path,"/api/v1/"))&&!strcmp(q->method,"GET")){ok(r,"{\"name\":\"LibreEcho API\",\"version\":\"v1\",\"status\":\"/api/v1/status\",\"playback\":\"/api/v1/playback\",\"setup\":\"/api/v1/setup\",\"openapi\":\"/openapi.json\",\"swagger\":\"/swagger.html\"}");return;}if(!strcmp(q->path,"/api/v1/config")&&!strcmp(q->method,"GET")){out(r,200,"{\"ok\":true,\"data\":{\"api_version\":1,\"os_version\":\"%s\",\"csrf_token\":\"%s\",\"authentication\":\"%s\",\"bootstrap_required\":%s,\"user_count\":%zu,\"bind_policy\":\"%s\",\"max_request_body\":16384,\"setup_completed\":%s,\"setup_url\":\"/setup.html\",\"ui_theme\":\"%s\",\"color_mode\":\"%s\"},\"error\":null}",LE_OS_VERSION_STRING,c->csrf_token,api_bootstrap_required_internal(c)?"bootstrap-required":c->auth.enabled?"users":c->auth_token[0]?"bearer-token":"development-disabled",api_bootstrap_required_internal(c)?"true":"false",c->auth.user_count,c->allow_insecure_lan?"lan-development":"loopback-default",c->setup_completed?"true":"false",c->ui_theme,c->color_mode);return;}api_handle_inner(c,q,r);}

void api_tick(struct api_context*c){(void)c;(void)voice_pipeline_restart_advance(1);}
int api_persist_configuration(struct api_context*c){(void)voice_pipeline_restart_advance(0);return persist_configuration(c);}
int api_diagnostics_kernel_authorize(struct api_context*c,const struct api_request*q,struct api_response*r){if(strcmp(q->method,"GET")){method_not_allowed(r);return 0;}if(!security(c,q,r))return 0;return 1;}
int api_baby_monitor_stream_authorize(struct api_context*c,const struct api_request*q,struct api_response*r,int*card,int*device,int*channels,int*bits,int*channel){const char*prefix="/api/v1/baby-monitor/stream?source=";const char*value;char source[32],pcm[64],extra;size_t n;unsigned parsed_card,parsed_device,parsed_channel=0;if(!c||!q||!r||!card||!device||!channels||!bits||!channel)return 0;if(!security(c,q,r))return 0;if(strcmp(q->method,"GET")){method_not_allowed(r);return 0;}if(strncmp(q->path,prefix,strlen(prefix))){err(r,404,LE_INVALID,"Baby-monitor stream was not found");return 0;}value=q->path+strlen(prefix);n=strcspn(value,"&");if(n==0||query_component_decode(source,sizeof(source),value,n)){err(r,400,LE_INVALID,"A valid microphone source is required");return 0;}if(sscanf(source,"%u:%u%c",&parsed_card,&parsed_device,&extra)!=2||parsed_card>31||parsed_device>31){err(r,400,LE_INVALID,"A valid microphone source is required");return 0;}if(n&&value[n]){const char*ch=strstr(value+n,"&channel=");if(ch&&sscanf(ch+9,"%u%c",&parsed_channel,&extra)!=1){err(r,400,LE_INVALID,"A valid microphone channel is required");return 0;}}if(!strcmp(le_backend_mode(c->backend),"mock")){err(r,501,LE_NOT_SUPPORTED,"Microphone streaming is unavailable in the mock backend");return 0;}{const struct le_audio_profile*profile=baby_audio_profile();if(parsed_card!=(unsigned)profile->capture_card||parsed_device!=(unsigned)profile->capture_device||parsed_channel>6){err(r,400,LE_INVALID,"The selected Echo microphone channel is invalid");return 0;}}snprintf(pcm,sizeof(pcm),"/dev/snd/pcmC%uD%uc",parsed_card,parsed_device);if(access(pcm,R_OK)){err(r,503,LE_NOT_SUPPORTED,"Selected microphone source is unavailable");return 0;}*card=(int)parsed_card;*device=(int)parsed_device;*channels=9;*bits=24;*channel=(int)parsed_channel;return 1;}
