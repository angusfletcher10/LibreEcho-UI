#ifndef WAKED_DETECT_H
#define WAKED_DETECT_H
#include "../listener.h"
#include "model.h"

/* The live backend asks micd for a mono history ending at 'end'.
 * Offline tests use the same request on a simulated capture session. */
typedef int (*HistoryRequest)(void *ctx, uint64_t end, int samples, int angle, int16_t *mono);

typedef enum { FULL, TRACKS_ONLY, REPLAY_ONLY, CENTER_ONLY, SPATIAL, COMBINED, HYBRID } Mode;
typedef struct { uint64_t discovery, extra, starts, guarded; } Work;
typedef struct Detector Detector;
typedef struct { uint64_t sample; int source_id, angle; float confidence; } Detection;
Detection detector_last(const Detector *d);
typedef int (*HoldRequest)(void *ctx, int id, unsigned ms);
void detector_set_hold(Detector *d, HoldRequest hold);
int parse_mode(const char *name, Mode *mode);
Detector *detector_new(Model *model, Mode mode, HistoryRequest request, void *ctx);
void detector_free(Detector *d);
Work detector_work(const Detector *d);
void detector_backlog(Detector *d, unsigned queued_hops);
/* At most one event per hop. Return the resolved bearing or -1. Output
 * is empty or one complete JSON line, including wakes without a bearing. */
int detector_feed(Detector *d, const Listener *p, char event[256]);
#endif
