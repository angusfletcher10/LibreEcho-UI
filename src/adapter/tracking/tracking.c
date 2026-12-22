#define _POSIX_C_SOURCE 200809L
#include "array.h"
#include "stream.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

int serve_array(const char *socket, const char *binary, const Mic *mics,
                int count, volatile sig_atomic_t *interrupted)
{
    int listener = stream_listen(socket);
    if (listener < 0) { perror("Private microphone socket"); return 1; }
    int rc = 0;
    /* No audio or IDs survive the last subscriber or a privacy change. */
    while (!*interrupted && !rc)
        rc = stream_one(listener,mics,count,binary ? binary : "/sbin/tinycap",interrupted);
    close(listener);
    unlink(socket);
    return rc;
}

#ifdef LE_MIC_TRACKING
static volatile sig_atomic_t stopping;
static void stop(int sig) { stopping = sig; }

int mic_tracking_main(const char *path, const char *binary)
{
    /* Private child of micd. Only the parent parses device configuration. */
    umask(077);
    signal(SIGPIPE,SIG_IGN);
    signal(SIGINT,stop);
    signal(SIGTERM,stop);
    Mic mics[MICS];
    float gains[MICS];
    array_default(mics);
    mic_tracking_gains(gains);
    for (int m = 0; m < MICS; m++) mics[m].gain = gains[m];
    return serve_array(path,binary,mics,MICS,&stopping);
}
#endif
