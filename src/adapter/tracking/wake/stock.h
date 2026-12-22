#ifndef WAKED_STOCK_H
#define WAKED_STOCK_H
#include "detect.h"

/* Follow the detected ID for five seconds of incoming audio. A track
 * can move between slots, and a replacement must never inherit focus. */
typedef struct { int id; uint64_t until; } Focus;

static inline Focus wake_focus(int id, uint64_t next)
{
    return (Focus){id, next + 5*16000};
}

static inline int focus_slot(Focus focus, const Listener *p)
{
    if (focus.id && p->sample < focus.until)
        for (int i = 0; i < p->count; ++i)
            if (p->id[i] == focus.id) return i+1;
    return 0;
}

/* Optional LibreEcho v1 compatibility. Call serially under the live lock. */
typedef struct Stock Stock;
Stock *stock_open(const char *path);
void stock_close(Stock *s);
/* Return the one-based source slot actually used for command audio. */
int stock_service(Stock *s, const Listener *p);
void stock_processed(Stock *s, const Detection *wake);
void stock_disconnect(Stock *s);
#endif
