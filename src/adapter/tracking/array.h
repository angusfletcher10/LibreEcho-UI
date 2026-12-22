#ifndef MICD_ARRAY_H
#define MICD_ARRAY_H
#include "beam.h"

/* Provisional Radar geometry. Lanes 0-5 sit on a 36 mm ring at 150, 210,
 * 270, 330, 30 and 90 degrees, lane 6 at the centre, all at unity gain.
 * Returns the microphone count. */
int array_default(Mic mics[MICS]);
#endif
