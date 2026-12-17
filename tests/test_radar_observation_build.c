/* MIT. Check the default observation build. */
#include "radar_test_effects.h"

int main(void)
{
    struct audio_hw a = fixture();
    int before[4][2], i;
    char response[4096];
    char request[] = "{\"v\":1,\"id\":7,\"cmd\":\"status\",\"args\":{}}";
    memcpy(before, values, sizeof(values));
    a.gain = 81; a.muted = 1;
    assert(handle_request(&a, request, response, sizeof(response)) > 0);
    assert(writes == 0 && memcmp(before, values, sizeof(values)) == 0);
    assert(a.gain == 81 && a.muted);
    assert(strstr(response, "\"micpga_available\":true"));
    /* A selected single capture control is the existing legacy routing seam. */
    a.capture = a.micpga[0];
    assert(audio_set_gain(&a, 80) == 0 && a.gain == 80 && a.muted);
    assert(writes == 1 && values[0][0] == 64 && values[0][1] == 64);
    for (i = 1; i < 4; i++) assert(memcmp(values[i], before[i], sizeof(values[i])) == 0);
    puts("default observation build: legacy setter preserved; status read-only: PASS");
    return 0;
}
