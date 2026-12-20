// Exercise actual Zipformer streams with the same PCM and different turn starts.
#include "stt_engine.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

int main(int argc, char **argv) {
    assert(argc == 2);
    auto engine = stt_engine_init(argv[1], 2);
    assert(engine);
    std::vector<int16_t> wav(16000 * 5);
    size_t n = fread(wav.data(), sizeof(int16_t), wav.size(), stdin);
    assert(n > 3 * 16000 && n < wav.size());
    struct Trial { int start_ms; size_t delay_ms; };
    const Trial trials[] = {{1400, 0}, {1600, 0}, {1800, 0},
                            {1400, 5000}, {1600, 5000}, {1800, 5000}, {-1, 0}};
    for (const auto &trial : trials) {
        int start_ms = trial.start_ms;
        auto stream = stt_engine_stream_create(engine);
        assert(stream);
        char text[1024] = {};
        size_t delay = trial.delay_ms * 16;
        int rc = 0;
        for (size_t offset = 0; !rc && offset < 20 * 16000; offset += 1600) {
            int16_t frame[1600] = {};
            if (start_ms >= 0 && offset >= delay) {
                size_t pos = start_ms * 16 + offset - delay;
                for (size_t j = 0; j < 1600 && pos + j < n; j++)
                    frame[j] = wav[pos + j];
            }
            rc = stt_engine_stream_accept(stream, frame, 1600, text, sizeof(text));
            assert(rc >= 0);
        }
        assert(stt_engine_stream_finish(stream, text, sizeof(text)) == 0);
        fprintf(stderr, "start=%d delay_samples=%zu endpoint=%d result=%s\n",
                start_ms, delay, rc, text);
        if (start_ms < 0)
            assert(!rc && !text[0]);
        else
            assert(rc == 1 && !strcmp(text, "WHAT TIME IS IT"));
        stt_engine_stream_destroy(stream);
    }
    stt_engine_destroy(engine);
}
