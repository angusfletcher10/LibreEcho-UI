#ifndef MICD_SPATIAL_H
#define MICD_SPATIAL_H
#include "beam.h"

/* A track-independent beam. It follows the direction with the most new
 * energy until it is locked to a wake bearing or fixed on one angle. */
class Spatial {
public:
    Spatial(const Mic *mics, int count);
    Spatial(const Spatial &other);
    ~Spatial();
    /* Hold exactly this bearing, which may lie between search directions. */
    void fixed(int angle);
    /* Start at this bearing and follow nearby speech from there. */
    void lock(int angle);
    /* Pause or resume tracking a locked grid beam without resetting its DSP. */
    void follow(bool enabled);
    // The synthesis direction can change before the smoothed discovery cue.
    int rendered_angle() const;
    /* Up to three rising directions, strongest first. 1..36 means 0..350
     * degrees and zero ends the list. */
    void growth(uint8_t ranked[3]) const;
    /* Returns the bearing for the preceding hop. An optional shadow is filtered
     * with the exact same mixture weights and never used to estimate anything. */
    int process(const uint8_t *raw, int16_t *output, const int16_t *shadow = nullptr,
                int16_t *projected = nullptr);
    // A subscription processing the same hops as discovery can reuse
    // its seven microphone transforms. Steering, noise and overlap-add
    // remain private to this subscription.
    int process_analyzed(const Spatial &discovery, int16_t *output);

    struct State; /* private to spatial.cpp */
private:
    std::unique_ptr<State> state;
};
#endif
