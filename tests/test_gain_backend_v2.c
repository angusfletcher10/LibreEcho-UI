/* MIT; exact backend helper and exact pinned native JSON implementation. */
#include "../src/backend_linux.c"
#include <assert.h>
int main(void) {
    struct le_audio_state o;
    char s[1024];
    const char *bad[] = {
      "{\"micpga_available\":tru}", "{\"micpga_available\":\"true\"}",
      "{\"micpga_available\":true}", "{\"micpga_available\":false",
      "{\"micpga_available\":false,\"micpga_available\":false}",
      "{\"micpga_available\":false,\"micpga_0\":64.5}",
      "{\"micpga_available\":false,\"micpga_0\":6e1}",
      "{\"micpga_available\":false,\"micpga_0\":81}",
      "{\"micpga_available\":true,\"nested\":{\"micpga_0\":64}}",
      "{\"micpga_available\":false,\"micpga_0\":64,\"micpga_0\":63}",
      "{\"micpga_available\":false,\"micpga_0\":64,\"micpga_\\u0030\":63}"
    };
    size_t i;
    memset(&o,0,sizeof(o));
    assert(read_micpga("{\"microphone_gain\":80}",&o)==LE_OK && !o.micpga_available);
    assert(read_micpga("{\"micpga_available\":false}",&o)==LE_OK && !o.micpga_available);
    for(i=0;i<sizeof(bad)/sizeof(*bad);i++) {
        o.micpga_available=1;
        assert(read_micpga(bad[i],&o)==LE_IO && !o.micpga_available);
    }
    strcpy(s,"{\"micpga_available\":true");
    for(i=0;i<8;i++) { char part[40]; snprintf(part,sizeof(part),",\"micpga_%zu\":%zu",i,40+i); strcat(s,part); }
    strcat(s,"}");
    assert(read_micpga(s,&o)==LE_OK && o.micpga_available);
    for(i=0;i<8;i++) assert(o.micpga_raw[i]==40+(int)i);
    s[strlen(s)-1]=0;
    assert(read_micpga(s,&o)==LE_IO && !o.micpga_available);
    puts("native JSON spans: legacy omission, unavailable, eight values, malformed/truncated/duplicate/nested/fraction/exponent/range rejection: PASS");
    return 0;
}
