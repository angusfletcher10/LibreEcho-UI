#include "radar_test_effects.h"
#ifdef READBACK_V3_EMBEDDED
int readback_v2_main(void)
#else
int main(void)
#endif
{
    struct audio_hw a;
    char response[4096], request[] = "{\"v\":1,\"id\":7,\"cmd\":\"status\",\"args\":{}}";
    int i;
    a = fixture(); a.gain = 81; a.requested_volume = 50;
    /* Drifted speaker reference would cause a WRITE in the original GET. */
    a.master = a.micpga[0]; strcpy(a.master.name, "PCM Playback Volume");
    a.master.info.value.integer.max = 255;
    a.capture = a.micpga[1];
    assert(handle_request(&a, request, response, sizeof(response)) > 0);
    assert(strstr(response, "\"ok\":true") && strstr(response, "\"microphone_gain\":81"));
    assert(writes == 0 && a.gain == 81);
    /* Busy clients keep waking poll; status must not reset the deadline. */
    a.guard_due_ms = 1000 + VOLUME_GUARD_POLL_MS;
    for (i = 0; i < VOLUME_GUARD_POLL_MS; i += 50) {
        assert(reference_guard_wait(&a, 1000 + i) == VOLUME_GUARD_POLL_MS - i);
        assert(handle_request(&a, request, response, sizeof(response)) > 0);
        assert(writes == 0);
    }
    assert(reference_guard_wait(&a, 1000 + VOLUME_GUARD_POLL_MS) == VOLUME_GUARD_POLL_MS);
    assert(writes == 1 && values[0][0] == 127);
    assert(reference_guard_wait(&a, 1001 + VOLUME_GUARD_POLL_MS) == VOLUME_GUARD_POLL_MS - 1);
    assert(writes == 1);
    puts("maintenance refresh still restores drifted speaker unity: PASS");
    puts("actual status dispatch with speaker drift and mixed ADC: zero mixer writes; requested81 retained: PASS");
    for (i = 1; i <= 4; ++i) {
        a = fixture(); fail_read = i;
        assert(handle_request(&a, request, response, sizeof(response)) > 0 && writes == 0);
        assert(strstr(response, "\"micpga_available\":false"));
        assert(!strstr(response, "\"micpga_0\":"));
    }
    a = fixture(); a.micpga[1].found = 0;
    assert(handle_request(&a, request, response, sizeof(response)) > 0 && writes == 0);
    assert(strstr(response, "\"micpga_available\":false"));
    assert(handle_request(&a, request, response, 32) < 0 && writes == 0);
    return 0;
}
