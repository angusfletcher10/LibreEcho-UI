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
private:
    void reset_filters();
    le_voice_reference reference{};
    le_voice_aec filters[MICS]{};
    bool filtering = false;
};
#endif
