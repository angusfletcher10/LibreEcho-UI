#define _POSIX_C_SOURCE 200809L
#include "config_store.h"
#include "json.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(void)
{
    struct le_wake_config c,old,loaded;char dir[512],path[600],saved[16384],value[128];
    const char*invalid[]={"{\"wake_engine\":\"x\"}","{\"wake_engine\":\"\"}","{\"wake_engine\":null}","{\"wake_engine\":true}","{\"wake_engine\":\"executorch\",\"wake_engine\":\"microwakeword\"}","{\"wake_sensitivity\":-1}","{\"wake_sensitivity\":101}","{\"wake_sensitivity\":1.5}","{\"wake_sensitivity\":true}","{\"executorch_sensitivity\":null}","{\"microwakeword_sensitivity\":50,\"microwakeword_sensitivity\":60}"};size_t i;
    config_wake_defaults(&c);assert(!strcmp(c.wake_engine,"executorch")&&config_wake_sensitivity(&c)==50);
    assert(!config_wake_parse("{\"wake_sensitivity\":67}","wake_sensitivity",&c));
    assert(c.executorch_sensitivity==67&&c.microwakeword_sensitivity==50);
    assert(!config_wake_parse("{\"wake_engine\":\"microwakeword\",\"sensitivity\":31}","sensitivity",&c));
    assert(config_wake_sensitivity(&c)==31&&c.executorch_sensitivity==67);
    old=c;
    for(i=0;i<sizeof invalid/sizeof invalid[0];i++){assert(config_wake_parse(invalid[i],"wake_sensitivity",&c)<0);assert(!memcmp(&old,&c,sizeof c));}
    assert(snprintf(dir,sizeof dir,"%s/config-wake-XXXXXX",getenv("TMPDIR")?getenv("TMPDIR"):"build")<(int)sizeof dir);assert(mkdtemp(dir));
    snprintf(path,sizeof path,"%s/config.json",dir);
    assert(!config_write_atomic(path,"{\"unrelated\":{\"name\":\"keep\\\"me\"},\"wake_sensitivity\":50}",strlen("{\"unrelated\":{\"name\":\"keep\\\"me\"},\"wake_sensitivity\":50}")));
    assert(!config_wake_write(path,&c));assert(config_read(path,saved,sizeof saved)>0&&json_valid_object(saved,strlen(saved)));
    assert(strstr(saved,"keep\\\"me"));config_wake_defaults(&loaded);assert(!config_wake_parse(saved,"wake_sensitivity",&loaded));assert(!memcmp(&loaded,&c,sizeof c));
    assert(json_get_string_top_level(saved,"wake_engine",value,sizeof value)==1&&!strcmp(value,"microwakeword"));
    unlink(path);snprintf(path,sizeof path,"%s/config.json.bak",dir);unlink(path);assert(!rmdir(dir));
    puts("wake configuration: legacy migration, bounded validation, atomic independent sensitivity persistence: ok");return 0;
}
