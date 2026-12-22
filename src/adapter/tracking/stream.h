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

void default_array(Mic mics[MICS]);
int serve_array(const char *socket, const char *binary, const Mic *mics,
                int count, volatile sig_atomic_t *interrupted);
int stream_listen(const char *path);
/* Serve one capture session shared by all live subscriptions. The caller
 * supplies a fresh beam for the next session, including after a mute or gap. */
int stream_one(int listener, Beam *beam, const char *binary, volatile sig_atomic_t *stop);

#endif
