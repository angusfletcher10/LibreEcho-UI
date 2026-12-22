#ifndef WAKED_DETECT_H
#define WAKED_DETECT_H
#include "../listener.h"
#include "hybrid.h"
#include "priority.h"
#include "model.h"
#include <functional>
#include <optional>
#include <string>

struct Detection {
    uint64_t sample;   /* end of the winning 80 ms block */
    uint64_t emitted;  /* end of the audio heard before deciding */
    const char *path;  /* "spatial" for discovery, "source" for the extra stream */
    int source_id;     /* zero without exactly one matching tracked source */
    int angle;         /* degrees */
    int growth_rank;   /* 1..3 if the bearing matches a rising direction, else 0 */
    bool held;         /* micd accepted the five-second hold on source_id */
    float confidence;  /* winning model score, uncalibrated */
};

/* One complete JSON line for stdout. */
std::string detection_json(const Detection &wake);

/* Model blocks scored per stream, cold starts of the extra stream and
 * blocks it gave up under load. */
struct Work { uint64_t discovery, extra, starts, guarded; };

struct ScoreWindow {
    int id;
    float score, peak;
    int speech, support, calls, skipped, hold;
};

struct DetectorTrace {
    uint64_t sample, decide, lockout;
    bool priority, guarded, conversation, scored;
    ScoreWindow discovery;
    std::optional<ScoreWindow> source, second;
    int calls, skipped, hold, count;
    CandidateTrace candidates[SOURCES];
};

/* The hybrid Alexa listener. Between conversations it scores micd's discovery beam and
 * adds one isolated source by default or up to two with Priority. */
class Detector {
public:
    /* Ask micd to keep an ID through pauses. True if it accepted. */
    using Hold = std::function<bool(int id, unsigned ms)>;

    explicit Detector(Model &model, Hold hold = nullptr, bool priority = false);
    DetectorTrace trace() const;
    bool uses_priority() const { return bool(priority); }
    /* Report the packets still queued after a read so the extra stream can yield. */
    void backlog(unsigned queued_hops);
    /* Consume one packet. Reports at most one wake per hop. */
    std::optional<Detection> feed(const Listener &p);
    // Request a source hold only once the caller has accepted the result.
    void retain(Detection &wake) const {
        wake.held = wake.source_id && hold && hold(wake.source_id,5000);
    }
    // An in-flight wake discarded at a call boundary must not start cooldown.
    void cancel_wake() { lockout = 0; }
    Work work() const { return counts; }
private:
    struct Hit {
        float score;
        int speech, id, angle;
        uint64_t sample;
    };
    /* Wake evidence for one stream: its speech gate and last three blocks.
     * Model history is kept apart, by whichever thread scores the stream. */
    struct Evidence {
        int id, speech_run, hang;
        uint64_t noise;
        Hit last[3];
    };
    static int voice(Evidence &e, const int16_t pcm[BLOCK]);
    void consider(Evidence &e, const int16_t pcm[BLOCK], uint64_t end, int angle,
                  float score, uint64_t now, Hit &best);
    Detection decide(const Listener &p, uint64_t now);

    Model &model;
    std::unique_ptr<Priority> priority;
    Evidence tracks[SOURCES] = {};
    std::unique_ptr<Hybrid> hybrid;
    Hold hold;
    History history = {};      /* discovery only */
    int16_t block[BLOCK] = {}; /* discovery audio up to the next block boundary */
    Evidence discovery = {}, source = {};
    Hit discovered = {}, isolated = {}; /* best accepted hit per stream since the last wake */
    uint64_t deadline = 0, lockout = 0;
    uint8_t growth[3] = {};
    bool pending = false, guarded = false, conversation = false;
    uint64_t sample = 0;
    Work counts = {};
};
#endif
