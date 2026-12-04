#include "TrackAnalysis.hpp"

#include "miniaudio.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace blitzdj
{
    namespace
    {
        constexpr ma_uint32 ANALYSIS_RATE = 22050;
        constexpr int WINDOW_MS = 50;

        struct Decoder
        {
            ma_decoder decoder{};
            bool open = false;

            explicit Decoder(const std::string& path)
            {
                ma_decoder_config config = ma_decoder_config_init(ma_format_f32, 1, ANALYSIS_RATE);

#ifdef _WIN32
                const auto widePath = std::filesystem::u8path(path).wstring();
                open = ma_decoder_init_file_w(widePath.c_str(), &config, &decoder) == MA_SUCCESS;
#else
                open = ma_decoder_init_file(path.c_str(), &config, &decoder) == MA_SUCCESS;
#endif
            }

            ~Decoder()
            {
                if (open)
                {
                    ma_decoder_uninit(&decoder);
                }
            }

            Decoder(const Decoder&) = delete;
            Decoder& operator=(const Decoder&) = delete;

            std::vector<float> read(ma_uint64 startFrame, ma_uint64 frames)
            {
                std::vector<float> samples;

                if (!open || ma_decoder_seek_to_pcm_frame(&decoder, startFrame) != MA_SUCCESS)
                {
                    return samples;
                }

                samples.resize(static_cast<std::size_t>(frames));
                ma_uint64 read = 0;
                ma_decoder_read_pcm_frames(&decoder, samples.data(), frames, &read);
                samples.resize(static_cast<std::size_t>(read));
                return samples;
            }
        };

        ma_uint64 framesFor(int milliseconds)
        {
            return static_cast<ma_uint64>(std::max(0, milliseconds)) * ANALYSIS_RATE / 1000;
        }

        int millisecondsFor(ma_uint64 frames, int sampleRate)
        {
            return static_cast<int>(frames * 1000 / static_cast<ma_uint64>(std::max(1, sampleRate)));
        }

        std::size_t firstAudible(const std::vector<float>& samples, float threshold)
        {
            for (std::size_t i = 0; i < samples.size(); ++i)
            {
                if (std::abs(samples[i]) > threshold)
                {
                    return i;
                }
            }

            return samples.size();
        }

        std::size_t lastAudible(const std::vector<float>& samples, float threshold)
        {
            for (std::size_t i = samples.size(); i > 0; --i)
            {
                if (std::abs(samples[i - 1]) > threshold)
                {
                    return i;
                }
            }

            return 0;
        }

        void measureLoudness(const std::vector<float>& samples, int sampleRate, const AnalysisOptions& options, TrackAnalysis& result)
        {
            const std::size_t window = static_cast<std::size_t>(std::max(1, sampleRate * WINDOW_MS / 1000));
            std::vector<double> powers;
            double peak = 0.0;

            for (std::size_t start = 0; start + window <= samples.size(); start += window)
            {
                double sum = 0.0;

                for (std::size_t i = start; i < start + window; ++i)
                {
                    const double value = samples[i];
                    sum += value * value;
                    peak = std::max(peak, std::abs(value));
                }

                powers.push_back(sum / static_cast<double>(window));
            }

            result.peak = peak;

            const double absoluteGate = std::pow(10.0, -60.0 / 10.0);
            double total = 0.0;
            std::size_t count = 0;

            for (double power : powers)
            {
                if (power > absoluteGate)
                {
                    total += power;
                    ++count;
                }
            }

            if (count == 0)
            {
                result.loudnessDb = -100.0;
                result.gainDb = 0.0;
                return;
            }

            const double relativeGate = (total / static_cast<double>(count)) * std::pow(10.0, -20.0 / 10.0);
            total = 0.0;
            count = 0;

            for (double power : powers)
            {
                if (power > absoluteGate && power > relativeGate)
                {
                    total += power;
                    ++count;
                }
            }

            result.loudnessDb = 10.0 * std::log10(total / static_cast<double>(std::max<std::size_t>(1, count)));

            double gain = std::clamp(options.targetDb - result.loudnessDb, -options.maxCutDb, options.maxBoostDb);

            if (peak > 0.0)
            {
                gain = std::min(gain, gainToDecibels(1.0 / peak) + 3.0);
            }

            result.gainDb = gain;
        }
    }

    double decibelsToGain(double decibels)
    {
        return std::pow(10.0, decibels / 20.0);
    }

    double gainToDecibels(double gain)
    {
        return gain <= 0.0 ? -100.0 : 20.0 * std::log10(gain);
    }

    TrackAnalysis analyzeSamples(const std::vector<float>& samples, int sampleRate, const AnalysisOptions& options)
    {
        TrackAnalysis result;

        if (samples.empty() || sampleRate <= 0)
        {
            return result;
        }

        const auto threshold = static_cast<float>(decibelsToGain(options.silenceDb));
        const auto lengthFrames = static_cast<ma_uint64>(samples.size());

        result.lengthMs = millisecondsFor(lengthFrames, sampleRate);

        const auto first = firstAudible(samples, threshold);
        const auto last = lastAudible(samples, threshold);

        if (first >= samples.size() || last == 0)
        {
            result.endMs = result.lengthMs;
            result.valid = true;
            return result;
        }

        result.startMs = std::min(millisecondsFor(first, sampleRate), options.headWindowMs);
        result.endMs = std::max(result.startMs, std::max(result.lengthMs - options.tailWindowMs, millisecondsFor(last, sampleRate)));

        measureLoudness(samples, sampleRate, options, result);
        result.valid = true;
        return result;
    }

    TrackAnalysis analyzeTrack(const std::string& path, const AnalysisOptions& options)
    {
        TrackAnalysis result;
        Decoder decoder(path);

        if (!decoder.open)
        {
            return result;
        }

        ma_uint64 length = 0;
        ma_decoder_get_length_in_pcm_frames(&decoder.decoder, &length);

        if (length == 0)
        {
            return result;
        }

        result.lengthMs = millisecondsFor(length, ANALYSIS_RATE);

        const auto threshold = static_cast<float>(decibelsToGain(options.silenceDb));
        const auto head = decoder.read(0, std::min(length, framesFor(options.headWindowMs)));
        const auto first = firstAudible(head, threshold);

        result.startMs = first >= head.size() ? 0 : millisecondsFor(first, ANALYSIS_RATE);

        const auto tailFrames = std::min(length, framesFor(options.tailWindowMs));
        const auto tailStart = length - tailFrames;
        const auto tail = decoder.read(tailStart, tailFrames);
        const auto last = lastAudible(tail, threshold);

        result.endMs = last == 0 ? millisecondsFor(tailStart, ANALYSIS_RATE) : millisecondsFor(tailStart + last, ANALYSIS_RATE);
        result.endMs = std::clamp(result.endMs, result.startMs, result.lengthMs);

        const auto bodyFrames = std::min(length, framesFor(options.bodyWindowMs));
        const auto bodyStart = length > bodyFrames ? (length - bodyFrames) / 3 : 0;
        const auto body = decoder.read(bodyStart, bodyFrames);

        measureLoudness(body, static_cast<int>(ANALYSIS_RATE), options, result);
        result.valid = true;
        return result;
    }
}
