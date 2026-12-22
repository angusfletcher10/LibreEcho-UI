#ifndef MICD_STREAM_H
#define MICD_STREAM_H

#include "beam.h"
#include <signal.h>

int serve_array(const char *socket, const char *binary, const Mic *mics,
                int count, volatile sig_atomic_t *interrupted);
int stream_listen(const char *path);
/* Serve one capture session shared by all live subscriptions. Tracking,
 * history and IDs start fresh each session, including after a mute or gap. */
int stream_one(int listener, const Mic *mics, int count, const char *binary,
               volatile sig_atomic_t *stop);

#endif
