#ifndef MICD_STREAM_H
#define MICD_STREAM_H

#include "beam.h"
#include <signal.h>

#ifdef LE_MIC_TRACKING
void mic_tracking_gains(float gains[MICS]);
int mic_tracking_main(const char *path, const char *binary);
int mic_tracking_prepare(void);
void mic_tracking_samples(const uint8_t *raw, size_t frames, int16_t *mono);
void mic_tracking_stop(void);
#endif

int serve_array(const char *socket, const char *binary, const Mic *mics,
                int count, volatile sig_atomic_t *interrupted);
int stream_listen(const char *path);
/* Serve one capture session shared by all live subscriptions. Tracking,
 * history and IDs start fresh each session, including after a mute or gap. */
int stream_one(int listener, const Mic *mics, int count, const char *binary,
               volatile sig_atomic_t *stop);

#endif
