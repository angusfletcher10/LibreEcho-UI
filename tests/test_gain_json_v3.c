/* MIT; actual additive API formatter, decoded independently by runner. */
#define main json_v2_main
#include "test_microphone_gain_json.c"
#undef main
int main(void)
{
    struct le_audio_state a; char out[256]; int i;
    memset(&a,0,sizeof(a));
    microphone_input_gain_hardware_json(&a,out,sizeof(out)); puts(out);
    a.dif1_available=1;
    for(i=0;i<8;i++) a.dif1_raw[i]=i%2;
    microphone_input_gain_hardware_json(&a,out,sizeof(out)); puts(out);
    assert(strstr(out,"\"raw_maximum\":1") && strstr(out,"[[0,1],[0,1],[0,1],[0,1]]"));
    a.micpga_available=1;
    for(i=0;i<8;i++) a.micpga_raw[i]=64;
    microphone_gain_hardware_json(&a,out,sizeof(out)); puts(out);
    assert(strstr(out,"\"raw_maximum\":80") && strstr(out,"[[64,64],[64,64],[64,64],[64,64]]"));
    return json_v2_main();
}
