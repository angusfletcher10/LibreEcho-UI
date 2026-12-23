#ifdef LE_MIC_TRACKING
#include "echo.h"
#include <algorithm>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifndef PATH_ROOT
#define PATH_ROOT ""
#endif

static constexpr char endpoint[] = PATH_ROOT "/run/libreecho-audio/aec-reference.sock";
static constexpr uint64_t freshness = 250000000; // Same 250 ms as stock waked.
// Spend the adaptive taps on the acoustic path, not the playback queue.
static constexpr int block = HOP/2, tail_samples = 4*HOP;
static_assert(RATE == LE_VOICE_AEC_RATE && RATE == LE_VOICE_REFERENCE_OUTPUT_RATE);

Echo::~Echo()
{
    le_voice_reference_close(&reference);
    for (auto &filter : filters) le_voice_aec_destroy(&filter);
}

void Echo::start()
{
    for (auto &filter : filters) {
        if (le_voice_aec_init(&filter,block,tail_samples)) {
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
    filtering = aligned = false;
    reference_gain = 4;
    delay = 0;
    candidate = -1;
    filled = window = skip = 0;
}

// Measure the shared speaker-to-array delay on the centre mic. Probe
// each 64 ms window until two strong, consistent matches establish the
// delay. The renderer can also change latency without losing a packet.
// Recheck every 256 ms, preserving the filter while the path is in range.
const int16_t *Echo::align(const uint8_t *hop)
{
    constexpr int span = MAX_DELAY+WINDOW;
    int16_t *current = history+span-HOP;
    memmove(history,history+HOP,(span-HOP)*sizeof(*history));
    le_voice_reference_read(&reference,current,HOP);
    filled = std::min(span,filled+HOP);
    if (skip) {
        --skip;
        return current-delay;
    }

    // Compare several pitch periods to avoid locking onto a single vowel.
    // Subsample each correlation but try every possible lag. The first
    // window after reset must never match pre-reset reference samples.
    for (int i = 0; i < HOP; i += STEP)
        center[(window+i)/STEP] = decode(hop+i*STRIDE,6);
    window += HOP;
    if (window < WINDOW) return current-delay;
    window = 0;
    if (aligned) skip = 3*WINDOW/HOP;
    float power = 0;
    for (float x : center) power += x*x;
    if (power < 64*(WINDOW/STEP)) {
        candidate = -1;
        return current-delay;
    }
    float best = .25f; // squared normalised correlation above 0.5
    int match = -1;
    int limit = filled-WINDOW;
    // A group of adjacent lags uses contiguous samples of each reference
    // block. This lets the ARM compiler vectorize the full search without
    // reducing its resolution or changing the number of observations.
    for (int first = 0; first <= limit; first += STEP) {
        float dot[STEP]{}, energy[STEP]{};
        int last = std::min(first+STEP-1,limit);
        const int16_t *speaker = history+MAX_DELAY-last;
        for (int i = 0; i < WINDOW; i += STEP) {
            for (int j = 0; j < STEP; ++j) {
                float y = speaker[i+j];
                dot[j] += center[i/STEP]*y;
                energy[j] += y*y;
            }
        }
        for (int j = last-first; j >= 0; --j) {
            float score = dot[j]*dot[j];
            if (energy[j] > 0 && score > best*power*energy[j]) {
                best = score/(power*energy[j]);
                match = last-j;
            }
        }
    }
    if (match < 0 || (aligned && match >= delay && match < delay+tail_samples-2*HOP)) {
        candidate = -1;
        return current-delay;
    }
    if (candidate < 0 || std::abs(candidate-match) > HOP/4) {
        candidate = match;
        skip = 0;
        return current-delay;
    }
    // Leave 4 ms before the peak for earlier arrivals and small skew.
    aligned = true;
    candidate = -1;
    skip = 3*WINDOW/HOP;
    int next = std::max(0,match-HOP/4);
    if (next != delay) {
        delay = next;
        for (auto &filter : filters) le_voice_aec_reset(&filter);
    }
    return current-delay;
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
    int16_t mic[HOP], clean[HOP], scaled[HOP];
    const int16_t *speaker = align(hop);
    // At conversational volume the post-mix reference is very quiet.
    // Give Speex more headroom above its adaptation floor. Scale only
    // its private reference. If a louder mix would clip, fall back to
    // unity for this playback and relearn the path once.
    if (reference_gain > 1) {
        for (int i = 0; i < HOP; ++i) {
            int sample = speaker[i]*reference_gain;
            if (sample < INT16_MIN || sample > INT16_MAX) {
                reference_gain = 1;
                if (filtering)
                    for (auto &filter : filters) le_voice_aec_reset(&filter);
                break;
            }
            scaled[i] = (int16_t)sample;
        }
        if (reference_gain > 1) speaker = scaled;
    }
    // The daemon uses physical lanes 0..6. Calibrate after cancellation,
    // exactly as for an unmodified hop. Leave transport lanes 7 and 8 alone.
    for (int lane = 0; lane < MICS; ++lane) {
        for (int i = 0; i < HOP; ++i) mic[i] = decode(hop+i*STRIDE,lane);
        for (int i = 0; i < HOP; i += block)
            le_voice_aec_process(&filters[lane],mic+i,speaker+i,clean+i);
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
