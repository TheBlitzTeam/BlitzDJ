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
        double truePeakDb = -100.0;
        double gainDb = 0.0;

        int lengthMs = 0;
        int startMs = 0;
        int endMs = 0;
    };

    struct AnalysisOptions
    {
        double targetDb = -14.0;
        double maxBoostDb = 10.0;
        double maxCutDb = 20.0;
        double ceilingDb = -1.0;
        double limiterAllowanceDb = 3.0;
        double silenceDb = -50.0;
        int headWindowMs = 12000;
        int tailWindowMs = 20000;
        int fullScanMs = 600000;
        int segmentMs = 10000;
        int segments = 6;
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

    TrackAnalysis analyzeInterleaved(
        const std::vector<float>& samples,
        int channels,
        int sampleRate,
        const AnalysisOptions& options = AnalysisOptions{}
    );

    double normalizationGainDb(const TrackAnalysis& analysis, const AnalysisOptions& options);

    double decibelsToGain(double decibels);
    double gainToDecibels(double gain);
}
