#pragma once

#include <vector>

namespace blitzdj
{
    struct VoiceClip
    {
        std::vector<float> samples;
        int sampleRate = 22050;

        int durationMs() const
        {
            return sampleRate > 0 ? static_cast<int>(samples.size() * 1000 / static_cast<std::size_t>(sampleRate)) : 0;
        }
    };
}
