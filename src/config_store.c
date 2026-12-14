#include "config_store.h"
#include "json.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
void config_wake_defaults(struct le_wake_config*c){memset(c,0,sizeof(*c));snprintf(c->wake_engine,sizeof(c->wake_engine),"executorch");c->executorch_sensitivity=c->microwakeword_sensitivity=50;}
int config_wake_sensitivity(const struct le_wake_config*c){return !strcmp(c->wake_engine,"microwakeword")?c->microwakeword_sensitivity:c->executorch_sensitivity;}
/* Partial updates are parsed into a copy: reject ambiguous, nested, mistyped,
   truncated and out-of-range input before any live setter is called. */
int config_wake_parse(const char*j,const char*active_key,struct le_wake_config*c)
{
    struct le_wake_config next=*c;char engine[32];long long v;int rc,i;
    const char*keys[]={"executorch_sensitivity","microwakeword_sensitivity",active_key};
    if(!j||!json_valid_object(j,strlen(j))||json_duplicate_key(j,strlen(j),"wake_engine"))return -1;
    rc=json_get_string_top_level(j,"wake_engine",engine,sizeof(engine));
    if(rc<0||(rc>0&&strcmp(engine,"executorch")&&strcmp(engine,"microwakeword")))return -1;
    if(rc>0)snprintf(next.wake_engine,sizeof(next.wake_engine),"%s",engine);
    for(i=0;i<3;i++){
        if(json_duplicate_key(j,strlen(j),keys[i]))return -1;
        rc=json_get_int64_top_level(j,keys[i],&v);
        if(rc<0||(rc>0&&(v<0||v>100)))return -1;
        if(rc>0){if(i==0||(i==2&&strcmp(next.wake_engine,"microwakeword")))next.executorch_sensitivity=(int)v;else next.microwakeword_sensitivity=(int)v;}
    }
    *c=next;return 0;
}
int config_wake_write(const char*path,const struct le_wake_config*c)
{
    char old[16384],out[16384];struct json_member m[256];size_t count=0,i,used=1;int n;
    struct le_wake_config check=*c;
    if(config_wake_parse("{}","wake_sensitivity",&check)||
       (strcmp(c->wake_engine,"executorch")&&strcmp(c->wake_engine,"microwakeword"))||
       c->executorch_sensitivity<0||c->executorch_sensitivity>100||
       c->microwakeword_sensitivity<0||c->microwakeword_sensitivity>100)return -1;
    n=config_read(path,old,sizeof old);
    if(n<0||config_wake_parse(old,"wake_sensitivity",&check)||json_object_members(old,(size_t)n,m,256,&count))return -1;
    out[0]='{';
    for(i=0;i<count;i++){
        const char*keys[]={"wake_engine","wake_sensitivity","executorch_sensitivity","microwakeword_sensitivity"};size_t k;
        for(k=0;k<4;k++)if(strlen(keys[k])==m[i].name_len&&!memcmp(keys[k],m[i].name,m[i].name_len))break;
        if(k<4)continue;
        n=snprintf(out+used,sizeof out-used,"%.*s:%.*s,",(int)(m[i].name_len+2),m[i].name-1,(int)m[i].value_len,m[i].value);
        if(n<0||(size_t)n>=sizeof out-used)return -1;
        used+=(size_t)n;
    }
    n=snprintf(out+used,sizeof out-used,"\"wake_engine\":\"%s\",\"wake_sensitivity\":%d,\"executorch_sensitivity\":%d,\"microwakeword_sensitivity\":%d}\n",c->wake_engine,config_wake_sensitivity(c),c->executorch_sensitivity,c->microwakeword_sensitivity);
    if(n<0||(size_t)n>=sizeof out-used)return -1;
    return config_write_atomic(path,out,used+(size_t)n);
}
int config_read(const char*p,char*b,size_t z){int fd;ssize_t n;if(!p||!b||z<2)return-1;fd=open(p,O_RDONLY);if(fd<0)return-1;n=read(fd,b,z-1);close(fd);if(n<0||(size_t)n>=z-1)return-1;b[n]=0;return(int)n;}
int config_write_atomic(const char*p,const char*b,size_t n){char tmp[512],bak[512];int fd;ssize_t w;if(!p||strlen(p)>450)return-1;snprintf(tmp,sizeof(tmp),"%s.tmp",p);snprintf(bak,sizeof(bak),"%s.bak",p);fd=open(tmp,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);if(fd<0)return-1;if(fchmod(fd,0600)){close(fd);unlink(tmp);return-1;}w=write(fd,b,n);if(w!=(ssize_t)n||fsync(fd)){close(fd);unlink(tmp);return-1;}if(close(fd)){unlink(tmp);return-1;}unlink(bak);if(chmod(p,0600)<0&&errno!=ENOENT){unlink(tmp);return-1;}if(link(p,bak)<0&&errno!=ENOENT){/* backup is best effort */}if(rename(tmp,p)){unlink(tmp);return-1;}chmod(p,0600);return 0;}
int config_copy_defaults(const char*from,const char*to){char b[16384];int n=config_read(from,b,sizeof(b));return n<0?-1:config_write_atomic(to,b,(size_t)n);}
/* Canonical 32-byte PSK encoding: 43 alphabet characters and exactly one '='.
 * The low two pad bits must be zero; accept empty only as unprovisioned. */
int config_esphome_key_valid(const char *key)
{
    static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i;const char *last;
    if(!key)return 0;
    if(!key[0])return 1;
    if(strlen(key)!=44||key[43]!='=')return 0;
    for(i=0;i<43;i++)if(!strchr(alphabet,key[i]))return 0;
    last=strchr(alphabet,key[42]);return last&&((last-alphabet)&3)==0;
}
int config_esphome_read(const char *path, struct le_esphome_config *config)
{
    char data[16384];int n,field;
    if(!config)return -1;
    memset(config,0,sizeof(*config));snprintf(config->ha_protocol,sizeof(config->ha_protocol),"esphome");
    if(!path||!path[0])return 0;
    /* config_read may reject oversized input without an errno of its own.
     * Never mistake stale ENOENT for an absent key-bearing configuration. */
    errno=0;
    n=config_read(path,data,sizeof(data));
    if(n<0)return errno==ENOENT?0:-1;
    if(!json_valid_object(data,(size_t)n)||json_duplicate_key(data,(size_t)n,"esphome_noise_key"))return -1;
    field=json_get_string_top_level(data,"esphome_noise_key",config->esphome_noise_key,sizeof(config->esphome_noise_key));
    if(field<0||!config_esphome_key_valid(config->esphome_noise_key)){memset(config->esphome_noise_key,0,sizeof(config->esphome_noise_key));return -1;}
    if(json_duplicate_key(data,(size_t)n,"esphome_active_wake_word"))return -1;
    field=json_get_string_top_level(data,"esphome_active_wake_word",config->esphome_active_wake_word,sizeof(config->esphome_active_wake_word));
    if(field<0||(field>0&&config->esphome_active_wake_word[0]&&strcmp(config->esphome_active_wake_word,"alexa_v0.1")))return -1;
    config->esphome_active_wake_word_present=field>0;
    /* Owner option: invalid or absent means off, and is then dropped on the next save. */
    {int server=0;config->esphome_server_wake_present=json_get_bool(data,"esphome_server_wake",&server)>0;config->esphome_server_wake=config->esphome_server_wake_present&&server;}
    {int ble=0;config->esphome_bluetooth_proxy_present=json_get_bool(data,"esphome_bluetooth_proxy",&ble)>0;config->esphome_bluetooth_proxy=config->esphome_bluetooth_proxy_present&&ble;}
    return 0;
}
