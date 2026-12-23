#ifndef MICD_EARS_H
#define MICD_EARS_H

#include "beam.h"
#include "listener.h"
#include "spatial.h"
#include <vector>

/* Three seconds of raw microphone history, the discovery beam and the
 * packet that listeners receive for each hop. */
class Ears {
public:
    Ears(const Mic *mics, int count);
    uint64_t capture_id() const { return capture; }
    /* One past the newest sample pushed. */
    uint64_t end() const { return next; }
    int discovery_angle() const { return discovery.rendered_angle(); }
    void push(const uint8_t *raw, const Frame *frame, const Audio *audio, Listener *out,
              const uint8_t *original = nullptr);
    /* Copy audio ending at 'end'. A negative angle selects the packed
     * microphone lanes, otherwise a mono delay-and-sum beam at that bearing.
     * Returns the sample count, or -1 outside the retained interval. */
    int history(uint64_t end, int samples, int angle, void *out) const;
    /* Action starts at the press, using the same centre mic as live packets. */
    int center_history(uint64_t first, uint8_t *out) const;
    // Discovery trails capture by one hop. Copy only fully rendered hops.
    int discovery_history(uint64_t first, uint8_t *out) const;
    /* A beam of its own for one subscriber, starting from the discovery
     * beam's noise model. Null for an angle outside 0..359. */
    std::unique_ptr<Spatial> focus(int angle, bool follow) const;
    // Render this subscription once per push on the same capture clock.
    int render(Spatial &focus, int16_t *mono) const {
        return focus.process_analyzed(discovery,mono);
    }
private:
    std::vector<uint8_t> raw; /* ring of packed frames */
    /* The raw API needs all nine packed lanes. Steered preroll needs
     * only the seven microphone samples used by the live beams. */
    std::vector<int16_t> clean;
    std::vector<int16_t> discovered;
    Mic mics[MICS];
    int count, center = 0;
    uint64_t next = 0, capture = 0;
    Spatial discovery;
};
#endif
