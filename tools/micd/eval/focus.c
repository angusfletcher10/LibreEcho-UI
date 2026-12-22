/* Downstream listener experiment. Only the actual wake event can lock the
 * beam. A second input grades isolation without affecting microphone DSP. */
#include "spatial.h"
#include <stdlib.h>

int focus(const uint8_t *raw, const int16_t *shadow, int hops, int decision,
          int bearing, int16_t *out, int16_t *ref, int16_t *angles)
{
    Spatial *s = spatial_new();
    if (!s) return -1;
    for (int r = 0; r <= hops; r++) {
        int16_t scratch[2][HOP];
        if (r == decision) spatial_lock(s, bearing);
        int angle = spatial_process(s, raw+r*HOP*STRIDE,
            r ? out+(r-1)*HOP : scratch[0], shadow+r*HOP*MICS,
            r ? ref+(r-1)*HOP : scratch[1]);
        if (r) angles[r-1] = angle;
    }
    free(s);
    return 0;
}
