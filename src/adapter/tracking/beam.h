#ifndef MICD_BEAM_H
#define MICD_BEAM_H

#include <cstddef>
#include <cstdint>
#include <memory>

/* Sample clock is shared by raw input, detections, diagnostics and output. */
constexpr int RATE = 16000, LANES = 9, STRIDE = LANES * 3, MICS = 7, HOP = 256,
    TRACKS = 3, SECTORS = 72, BANDS = 5, MAX_SECONDS = 30;

struct Mic {
    int lane;
    float x, y;  /* millimetres, right and forward */
    float gain;
};

struct Wake {
    int frame;    /* end of wake in samples */
    int bearing;  /* -1: infer using the wake interval */
};

struct Frame {
    int bearing[TRACKS], id[TRACKS], target, wake;
    float strength[TRACKS], similarity[TRACKS];
    uint8_t votes[SECTORS];
    /* Modelled gain in half dB, offset by 64. */
    uint8_t gain[TRACKS][BANDS][SECTORS];
    uint8_t held[TRACKS];
    float snr_db[TRACKS]; /* Estimated 500–4000 Hz output SNR, -40..40 dB */
};

struct Audio {
    int16_t source[TRACKS][HOP], sum[HOP], focus[HOP], baseline[HOP], linear[HOP];
};

inline int16_t decode(const uint8_t *p, int lane)
{
    return (int16_t)((unsigned)p[3*lane+1] | ((unsigned)p[3*lane+2] << 8));
}

/* Tracks up to three sources and renders one beam and mask per source. */
class Beam {
public:
    // Streams only need the separated tracks. Offline reports also
    // compare linear and baseline beams and plot spatial gain.
    enum class Output { Report, Streams };
    Beam(const Mic *mics, int count, Output output = Output::Report);
    ~Beam();
    /* Pin a confirmed ID for the next hops, or release with zero. Returns -1
     * for an unknown ID. This does not select a target or change the beam. */
    int hold(int id, unsigned hops);
    bool held(int id) const;
    /* Learn a keyword template. Returns -1 for too little audible speech. */
    int enroll(const int16_t *word, int n, float threshold);
    void process(const uint8_t *samples, int n, const Wake *wake, Frame *frame, Audio *out);

    struct State; /* private to beam.cpp and its test bridge */
private:
    std::unique_ptr<State> state;
};
#endif
