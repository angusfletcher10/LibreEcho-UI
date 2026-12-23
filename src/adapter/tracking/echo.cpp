#ifdef LE_MIC_TRACKING
#include "echo.h"
#include <stdio.h>
#include <time.h>

#ifndef PATH_ROOT
#define PATH_ROOT ""
#endif

static constexpr char endpoint[] = PATH_ROOT "/run/libreecho-audio/aec-reference.sock";
static constexpr uint64_t freshness = 250000000; // Same 250 ms as stock waked.
// The Dot queues roughly 80 ms of playback and capture. Eight partitions
// leave room for reflections while keeping seven filters within one hop.
static constexpr int tail_samples = 8*HOP;
static_assert(RATE == LE_VOICE_AEC_RATE && RATE == LE_VOICE_REFERENCE_OUTPUT_RATE);

Echo::~Echo()
{
    le_voice_reference_close(&reference);
    for (auto &filter : filters) le_voice_aec_destroy(&filter);
}

void Echo::start()
{
    for (auto &filter : filters) {
        if (le_voice_aec_init(&filter,HOP,tail_samples)) {
            fputs("micd: cannot initialise echo cancellation\n",stderr);
            return;
        }
    }
    if (le_voice_reference_open_exclusive(&reference,endpoint))
        perror("micd: speaker reference unavailable");
}

void Echo::reset_filters()
{
    if (filtering)
        for (auto &filter : filters) le_voice_aec_reset(&filter);
    filtering = false;
}

static bool active(const le_voice_reference &reference)
{
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC,&now);
    return le_voice_reference_active(&reference,now.tv_sec*1000000000ULL+now.tv_nsec,freshness);
}

bool Echo::process(uint8_t *hop)
{
    if (reference.fd < 0) return false;
    // tinycap delivers 40 ms bursts. Drain once per hop without waiting for
    // playback, and bound the work even if the sender floods the socket.
    if (reference.count && !active(reference)) {
        le_voice_reference_clear(&reference);
        reset_filters();
    }
    for (int i = 0; i < 32; ++i) {
        unsigned gaps = reference.discontinuities, overruns = reference.overruns;
        int got = le_voice_reference_receive(&reference);
        if (!got) break;
        if (got < 0 || reference.overruns != overruns || !active(reference)) {
            le_voice_reference_clear(&reference);
            reset_filters();
            if (got == -1) break;
        } else if (reference.discontinuities != gaps) {
            // The receiver already discarded all PCM before the sequence gap.
            reset_filters();
        }
    }
    if (reference.count < HOP) {
        // Keep partial periods, but a skipped capture hop invalidates the
        // delay learned by Speex. Never wait for the rest of a packet.
        reset_filters();
        return false;
    }
    int16_t speaker[HOP], mic[HOP], clean[HOP];
    le_voice_reference_read(&reference,speaker,HOP);
    // The daemon uses physical lanes 0..6. Calibrate after cancellation,
    // exactly as for an unmodified hop. Leave transport lanes 7 and 8 alone.
    for (int lane = 0; lane < MICS; ++lane) {
        for (int i = 0; i < HOP; ++i) mic[i] = decode(hop+i*STRIDE,lane);
        le_voice_aec_process(&filters[lane],mic,speaker,clean);
        for (int i = 0; i < HOP; ++i) {
            uint8_t *p = hop+i*STRIDE+3*lane;
            p[0] = 0;
            p[1] = (uint8_t)clean[i];
            p[2] = (uint16_t)clean[i] >> 8;
        }
    }
    filtering = true;
    return true;
}
#endif
