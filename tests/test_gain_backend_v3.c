/* MIT; same native decoder and legacy gain regression, optional DIF1. */
#define main backend_v2_main
#include "test_gain_backend_v2.c"
#undef main
int main(void)
{
    struct le_audio_state o; size_t i; char s[1024],t[1024];
    const char *bad[]={"{\"dif1_available\":true}","{\"dif1_available\":1}","{\"dif1_available\":false", "{\"dif1_available\":false,\"dif1_available\":false}","{\"dif1_available\":false,\"dif1_0\":1.0}","{\"dif1_available\":false,\"dif1_0\":1e0}","{\"dif1_available\":false,\"dif1_0\":2}","{\"dif1_available\":false,\"dif1_0\":-1}","{\"dif1_available\":true,\"nested\":{\"dif1_0\":1}}","{\"dif1_available\":false,\"dif1_0\":0,\"dif1_\\u0030\":1}"};
    backend_v2_main(); memset(&o,0,sizeof(o));
    assert(read_dif1("{\"microphone_gain\":81}",&o)==LE_OK && !o.dif1_available);
    assert(read_dif1("{\"dif1_available\":false}",&o)==LE_OK && !o.dif1_available);
    for(i=0;i<sizeof(bad)/sizeof(*bad);i++) { o.dif1_available=1; assert(read_dif1(bad[i],&o)==LE_IO && !o.dif1_available); }
    strcpy(s,"{\"dif1_available\":true");
    for(i=0;i<8;i++) { char p[40]; snprintf(p,sizeof(p),",\"dif1_%zu\":%zu",i,i%2); strcat(s,p); }
    strcat(s,"}");
    assert(read_dif1(s,&o)==LE_OK && o.dif1_available);
    for(i=0;i<8;i++) assert(o.dif1_raw[i]==(int)(i%2));
    for(i=1;i<strlen(s);i++) { memcpy(t,s,i); t[i]=0; assert(read_dif1(t,&o)==LE_IO && !o.dif1_available); }
    puts("optional DIF1 legacy compatibility, eight exact values, every truncated prefix and malformed/range/duplicate/nested forms: PASS");
    if (fgets(s,sizeof(s),stdin)) {
        assert(read_micpga(s,&o)==LE_OK && o.micpga_available);
        assert(read_dif1(s,&o)==LE_OK && o.dif1_available);
        for(i=0;i<8;i++) assert(o.dif1_raw[i]==(int)(i%2));
        assert(o.micpga_raw[0]==40 && o.micpga_raw[7]==53);
        puts("actual status data accepted by exact backend decoder: PASS");
    }
    return 0;
}
