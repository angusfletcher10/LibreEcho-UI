#pragma once

#include <algorithm>
#include <cstddef>

namespace wake_mel {
constexpr std::size_t kMelOutputFrames = 8;
constexpr std::size_t kFirstBlockFrames = 5;
constexpr std::size_t kMelBins = 32;
}

// The first window has three extra hops of padding. Match the unpadded
// ONNX window by computing the 80 dB floor only over the retained bins.
inline std::size_t wake_scale_mel(const float *mel, bool first, float *out)
{
    using namespace wake_mel;
    const auto frames = first ? kFirstBlockFrames : kMelOutputFrames;
    mel += (kMelOutputFrames - frames) * kMelBins;
    const float floor = *std::max_element(mel, mel + frames * kMelBins) - 80.0f;
    for (std::size_t i = 0; i < frames * kMelBins; ++i)
        out[i] = std::max(mel[i], floor) / 10.0f + 2.0f;
    return frames;
}