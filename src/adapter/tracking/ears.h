#ifndef MICD_EARS_H
#define MICD_EARS_H

#include "beam.h"
#include "listener.h"
typedef struct Ears Ears;
typedef struct Focus Focus;

Ears *ears_new(const Beam *beam);
void ears_disable_discovery(Ears *e);
void ears_free(Ears *e);
uint64_t ears_end(const Ears *e);
void ears_push(Ears *e, const uint8_t *raw, const Frame *frame, const Audio *audio, Listener *out);
int ears_history(const Ears *e, uint64_t end, int samples, int angle, void *out);
Focus *ears_focus(Ears *e, int angle);
Focus *ears_focus_follow(Ears *e, int angle);
int ears_render(Focus *focus, const uint8_t *raw, int16_t *mono);
void ears_unfocus(Focus *focus);
#endif
