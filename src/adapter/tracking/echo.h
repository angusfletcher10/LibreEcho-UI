#ifndef MICD_ECHO_H
#define MICD_ECHO_H

#include "beam.h"
extern "C" {
#include "../voice_aec.h"
#include "../voice_reference.h"
}

/* One capture lifetime. The seven acoustic paths share one render clock. */
class Echo {
public:
    Echo() { reference.fd = -1; }
    Echo(const Echo &) = delete;
    Echo &operator=(const Echo &) = delete;
    ~Echo();
    void start();
    bool process(uint8_t *hop);
    // The latest render period, before applying the adaptive filter delay.
    // Only valid when process() returned true.
    const int16_t *render() const { return history+MAX_DELAY+WINDOW-HOP; }
    int delay_samples() const { return aligned ? delay : -1; }
private:
    void reset_filters();
    const int16_t *align(const uint8_t *hop);
    // Delay the reference, never the live microphone stream.
    static constexpr int MAX_DELAY = RATE/4;
    static constexpr int WINDOW = 4*HOP, STEP = 8;
    int16_t history[MAX_DELAY+WINDOW]{};
    float center[WINDOW/STEP]{};
    int delay = 0, candidate = -1;
    int reference_gain = 4;
    int filled = 0, window = 0, skip = 0;
    le_voice_reference reference{};
    le_voice_aec filters[MICS]{};
    bool filtering = false, aligned = false;
};
#endif
