/* MIT; reuse native status dispatch/effect stubs and all v2 regressions. */
#define READBACK_V3_EMBEDDED
#include "test_gain_readback_v2.c"
#undef READBACK_V3_EMBEDDED
static struct audio_hw dif1_fixture(void)
{
    struct audio_hw a = fixture(); int i;
    for (i=0;i<8;i++) {
        struct audio_control *c=&a.dif1[i];
        c->found=1; c->writable=0; c->id.numid=i+5;
        c->info.type=(i%2) ? SNDRV_CTL_ELEM_TYPE_INTEGER : SNDRV_CTL_ELEM_TYPE_BOOLEAN;
        c->info.count=1; c->info.access=SNDRV_CTL_ELEM_ACCESS_READ;
        c->info.value.integer.min=0; c->info.value.integer.max=1;
        dif1_values[i]=i%2;
    }
    return a;
}
int main(void)
{
    struct audio_hw a; int i,raw[8], sentinel[8]; char response[4096];
    char request[]="{\"v\":1,\"id\":7,\"cmd\":\"status\",\"args\":{}}";
    readback_v2_main();
    a=dif1_fixture(); a.gain=81; a.muted=1;
    assert(handle_request(&a,request,response,sizeof(response))>0);
    assert(writes==0 && reads==4 && dif1_reads==8 && a.gain==81 && a.muted==1);
    assert(strstr(response,"\"micpga_available\":true") && strstr(response,"\"dif1_available\":true"));
    assert(strstr(response,"\"dif1_7\":1") && strlen(response)<2048);
    printf("NATIVE_STATUS_JSON=%s",response);
    puts("actual status reads all4 stereo PGAs and8 BOOLEAN/INTEGER DIF1 controls; zero writes, mute/request retained: PASS");
    for(i=0;i<8;i++) sentinel[i]=raw[i]=91+i;
    for(i=1;i<=8;i++) {
        a=dif1_fixture(); fail_dif1_read=i;
        assert(dif1_snapshot(&a,raw)<0 && !memcmp(raw,sentinel,sizeof(raw)) && writes==0);
    }
    a=dif1_fixture(); a.dif1[7].found=0;
    assert(dif1_snapshot(&a,raw)<0 && !memcmp(raw,sentinel,sizeof(raw)));
    assert(dif1_json(&a,response,sizeof(response))>0 && !strcmp(response,"\"dif1_available\":false,"));
    a=dif1_fixture(); dif1_values[7]=2; assert(dif1_snapshot(&a,raw)<0);
    a=dif1_fixture(); dif1_values[7]=-1; assert(dif1_snapshot(&a,raw)<0);
    a=dif1_fixture(); a.dif1[7].info.type=SNDRV_CTL_ELEM_TYPE_INTEGER64; assert(dif1_snapshot(&a,raw)<0);
    a=dif1_fixture(); a.dif1[7].info.count=2; assert(dif1_snapshot(&a,raw)<0);
    a=dif1_fixture(); a.dif1[7].info.access=SNDRV_CTL_ELEM_ACCESS_WRITE; assert(dif1_snapshot(&a,raw)<0);
    a=dif1_fixture(); a.dif1[7].info.value.integer.max=2; assert(dif1_snapshot(&a,raw)<0);
    a=dif1_fixture(); a.dif1[7].info.value.integer.min=-1; assert(dif1_snapshot(&a,raw)<0);
    a=dif1_fixture(); assert(dif1_json(&a,response,8)<0 && writes==0);
    puts("each read failure, partial controls, type/count/access/range and truncated output: unavailable/no partial observation/no writes: PASS");
    return 0;
}
