#ifndef WAKED_DETECT_H
#define WAKED_DETECT_H
#include "../listener.h"
#include "model.h"

/* The hybrid Alexa listener. It always scores micd's discovery beam and
 * adds one isolated source while two separated sources compete. */
typedef struct Detector Detector;

typedef struct {
    uint64_t sample;   /* end of the winning 80 ms block */
    uint64_t emitted;  /* end of the audio heard before deciding */
    const char *path;  /* "spatial" for discovery, "source" for the extra stream */
    int source_id;     /* zero without exactly one matching tracked source */
    int angle;         /* degrees */
    int growth_rank;   /* 1..3 if the bearing matches a rising direction, else 0 */
    int held;          /* micd accepted the five-second hold on source_id */
    float confidence;  /* winning model score, uncalibrated */
} Detection;

/* Model blocks scored per stream, cold starts of the extra stream and
 * blocks it gave up under load. */
typedef struct { uint64_t discovery, extra, starts, guarded; } Work;

/* Ask micd to keep an ID through pauses. Returns zero on success. */
typedef int (*HoldRequest)(void *ctx, int id, unsigned ms);

Detector *detector_new(Model *model, HoldRequest hold, void *ctx);
void detector_free(Detector *d);
/* Report the packets still queued after a read so the extra stream can yield. */
void detector_backlog(Detector *d, unsigned queued_hops);
/* Consume one packet. Returns 1 and fills 'wake' at most once per hop. */
int detector_feed(Detector *d, const Listener *p, Detection *wake);
Work detector_work(const Detector *d);
/* One complete JSON line for stdout. */
void detection_json(const Detection *wake, char line[256]);
#endif
