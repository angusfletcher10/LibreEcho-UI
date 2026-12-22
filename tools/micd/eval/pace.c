/* Test replacement for tinycap. FIXTURE must be a packed, synthetic
 * 9-channel file. Write one hop per 16 ms of monotonic time, followed
 * by a short silent tail so the final classifier window can finish. */
#define _POSIX_C_SOURCE 200809L
#include "beam.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static void send_hop(const unsigned char *pcm, struct timespec *next)
{
    size_t left = HOP*STRIDE;
    while (left) {
        ssize_t n = write(STDOUT_FILENO,pcm,left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) exit(1);
        left -= n;
        pcm += n;
    }
    if ((next->tv_nsec += 16000000) >= 1000000000) {
        next->tv_nsec -= 1000000000;
        ++next->tv_sec;
    }
    int rc;
    do rc = clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,next,NULL);
    while (rc == EINTR);
    if (rc) exit(1);
}

int main(void)
{
    const char *path = getenv("FIXTURE");
    FILE *in = path ? fopen(path,"rb") : NULL;
    if (!in) return 2;
    struct timespec next;
    if (clock_gettime(CLOCK_MONOTONIC,&next)) return 1;
    fprintf(stderr,"start %ld.%03ld\n",(long)next.tv_sec,next.tv_nsec/1000000);
    unsigned char pcm[HOP*STRIDE];
    unsigned hops = 0;
    size_t n;
    while ((n = fread(pcm,1,sizeof(pcm),in)) == sizeof(pcm)) {
        send_hop(pcm,&next);
        ++hops;
    }
    if (n || !hops || ferror(in)) return 1;
    fclose(in);
    fprintf(stderr,"fixture_hops=%u\n",hops);
    for (int i = 0; i < 57; ++i)
        send_hop((unsigned char[HOP*STRIDE]){0},&next);
    return 0;
}
