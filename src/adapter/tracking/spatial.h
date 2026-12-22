#ifndef MICD_SPATIAL_H
#define MICD_SPATIAL_H
#include "beam.h"

typedef struct Spatial Spatial;
Spatial *spatial_new(void);
Spatial *spatial_array(const Mic *mics, int count);
Spatial *spatial_copy(const Spatial *s);
void spatial_fixed(Spatial *s, int angle);
void spatial_lock(Spatial *s, int angle);
void spatial_growth(const Spatial *s, uint8_t ranked[3]);
/* Returns the bearing for the preceding hop. An optional shadow is filtered
 * with the exact same mixture weights and never used to estimate anything. */
int spatial_process(Spatial *s, const uint8_t *raw, int16_t *output,
                    const int16_t *shadow, int16_t *projected);
#endif
