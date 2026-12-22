#ifndef MICD_LISTENER_H
#define MICD_LISTENER_H
#include <stdint.h>

/* Private, versioned little-endian PCM16 wire format. No raw microphone
 * data crosses the listener socket. Each active ID owns one mono stream. */
enum { LISTENER_HOP = 256, SOURCES = 4, LISTENER_V1 = 1 };
/* The open agent stream owns this indication. A directional beam uses
 * 1..36 for 0..350 degrees. The centre microphone has no bearing. */
enum { CALL_IDLE = 0, CALL_CENTER = 37 };
typedef struct {
    uint64_t sample;
    int32_t version, count, id[SOURCES], angle[SOURCES];
    int32_t bearing;
    /* Previously reserved. 1..36 means 0..350 degrees, zero ends the list. */
    uint8_t growth[3], call;
    int16_t center[LISTENER_HOP], discovery[LISTENER_HOP];
    int16_t pcm[SOURCES][LISTENER_HOP];
} Listener;
typedef char ListenerWireSize[sizeof(Listener) == 3128 ? 1 : -1];
#endif
