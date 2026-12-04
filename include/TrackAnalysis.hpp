#pragma once

#include <string>
#include <vector>

namespace blitzdj
{
    struct TrackAnalysis
    {
        bool valid = false;

        double loudnessDb = -100.0;
        double peak = 0.0;
        double gainDb = 0.0;

        int lengthMs = 0;
        int startMs = 0;
        int endMs = 0;
    };

    struct AnalysisOptions
    {
        double targetDb = -17.0;
        double maxBoostDb = 8.0;
        double maxCutDb = 12.0;
        double silenceDb = -50.0;
        int headWindowMs = 12000;
        int tailWindowMs = 20000;
        int bodyWindowMs = 30000;
    };

    TrackAnalysis analyzeTrack(
        const std::string& path,
        const AnalysisOptions& options = AnalysisOptions{}
    );

    TrackAnalysis analyzeSamples(
        const std::vector<float>& samples,
        int sampleRate,
        const AnalysisOptions& options = AnalysisOptions{}
    );

    double decibelsToGain(double decibels);
    double gainToDecibels(double gain);
}
