#ifndef WAKED_MODEL_H
#define WAKED_MODEL_H
#include <memory>
#include <stdint.h>

constexpr int BLOCK = 1280, OVERLAP = 480, MEL = 76*32, EMB = 16*96;

/* Weights are shared. All temporal state, including the 30 ms overlap,
 * belongs to exactly one stream. */
struct History {
    float mel[MEL], features[EMB], tail[OVERLAP];
    int frames;
};

/* Scores 80 ms blocks for the wake word. Separate streams, each with its
 * own history, may be scored from different threads at once. */
class Model {
public:
    virtual ~Model() = default;
    /* Start a stream from settled silence. */
    virtual void reset(History &h) const = 0;
    /* Returns 0..1, and 0 until the history holds enough audio. */
    virtual float score(History &h, const int16_t pcm[BLOCK]) = 0;
};

/* The openWakeWord Alexa networks on ONNX Runtime. Null, with a message,
 * if the runtime library cannot be loaded. */
std::unique_ptr<Model> model_open(const char *library, const char *directory);
#endif
