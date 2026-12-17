/* MIT; exact API formatter, no sockets, authentication or hardware effects. */
#define _DEFAULT_SOURCE
#define LE_SOURCE_COMMIT "compile-fixture-only"
#define LE_SOURCE_DIRTY "1"
#define LE_SOURCE_DIGEST "compile-fixture-only"
#include "../src/api.c"
#include <assert.h>

int main(void)
{
    struct le_audio_state a;
    char out[256];
    int i;
    memset(&a, 0, sizeof(a));
    microphone_gain_hardware_json(&a, out, sizeof(out));
    assert(!strcmp(out, "{\"available\":false}"));
    puts(out);
    a.micpga_available = 1;
    for (i = 0; i < 8; ++i) a.micpga_raw[i] = 64;
    microphone_gain_hardware_json(&a, out, sizeof(out));
    assert(strstr(out, "\"consistent\":true"));
    assert(strstr(out, "[[64,64],[64,64],[64,64],[64,64]]"));
    puts(out);
    a.micpga_raw[7] = 40;
    microphone_gain_hardware_json(&a, out, sizeof(out));
    assert(strstr(out, "\"consistent\":false"));
    assert(strstr(out, "[[64,64],[64,64],[64,64],[64,40]]"));
    puts(out);
    return 0;
}
