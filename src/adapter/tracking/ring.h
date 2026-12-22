#ifndef MICD_RING_H
#define MICD_RING_H

#include "listener.h"
#include <stddef.h>
#include <time.h>

/* Private Unix datagrams. Each is a full snapshot, never PCM. A lost
 * datagram cannot leave a track lit indefinitely. */
enum { RING_V2 = 0x52494e02, RING_V3 = 0x52494e03, RING_END = -1 };
typedef struct {
    int64_t sent_ms;
    int32_t version, count, angle[SOURCES];
    int32_t wake;     /* One-shot event, including wakes with no source. */
    int32_t focus;    /* 1-based index in this snapshot, zero for no match. */
    int32_t call;     /* Listener.call, independent of the five-second focus. */
    int32_t reserved;
} RingUpdate;
static_assert(offsetof(RingUpdate,call) == 40 && sizeof(RingUpdate) == 48);

static inline int64_t ring_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (int64_t)ts.tv_sec*1000+ts.tv_nsec/1000000;
}
#endif
