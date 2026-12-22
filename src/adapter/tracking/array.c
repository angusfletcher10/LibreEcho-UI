#include "array.h"

#include <math.h>

int array_default(Mic mics[MICS])
{
    for (int m = 0; m < MICS; m++) {
        double angle = (150+60*m)*3.141592653589793/180;
        float radius = m == 6 ? 0 : 36;
        mics[m] = (Mic){m,radius*sinf(angle),radius*cosf(angle),1};
    }
    return MICS;
}
