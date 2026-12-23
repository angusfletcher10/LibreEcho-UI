#ifndef MICD_TRACKING_H
#define MICD_TRACKING_H

/* The only interface between libreecho-micd, which is C99, and its
 * tracking child, which is C++. Plain C on both sides. */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Provided by the tracking child. */
int mic_tracking_main(const char *path, const char *binary);
/* Nonzero only while both mute authorities report the microphone as live. */
int mic_tracking_permitted(void);

/* Provided by micd for its child: the calibration of the seven microphone
 * lanes, the capture path, and the standard mono stream of each hop. */
void mic_tracking_gains(float gains[7]);
int mic_tracking_prepare(void);
void mic_tracking_samples(const uint8_t *pcm, size_t frames, int16_t *mono, int aec);
void mic_tracking_stop(void);

#ifdef __cplusplus
}
#endif
#endif
