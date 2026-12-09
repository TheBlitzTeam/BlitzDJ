#include "TrackAnalysis.hpp"

#include "miniaudio.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>

namespace blitzdj
{
    namespace
    {
        constexpr ma_uint32 ANALYSIS_CHANNELS = 2;
        constexpr ma_uint64 CHUNK_FRAMES = 4096;
        constexpr int SUBBLOCK_MS = 100;
        constexpr std::size_t BLOCK_SUBBLOCKS = 4;
        constexpr double ABSOLUTE_GATE_LUFS = -70.0;
        constexpr double RELATIVE_GATE_LU = -10.0;
        constexpr double LOUDNESS_OFFSET = -0.691;
        constexpr int INTERPOLATION_TAPS = 8;
        constexpr int INTERPOLATION_PHASES = 3;
        constexpr int LANCZOS_LOBES = 4;
        constexpr double CANDIDATE_RATIO = 0.5;
        constexpr double PI = 3.14159265358979323846;

        struct Decoder
        {
            ma_decoder decoder{};
            bool open = false;

            explicit Decoder(const std::string& path)
            {
                ma_decoder_config config = ma_decoder_config_init(ma_format_f32, ANALYSIS_CHANNELS, 0);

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

            int sampleRate() const
            {
                return static_cast<int>(decoder.outputSampleRate);
            }

            std::vector<float> read(ma_uint64 startFrame, ma_uint64 frames)
            {
                std::vector<float> samples;

                if (!open || ma_decoder_seek_to_pcm_frame(&decoder, startFrame) != MA_SUCCESS)
                {
                    return samples;
                }

                samples.resize(static_cast<std::size_t>(frames * ANALYSIS_CHANNELS));
                ma_uint64 read = 0;
                ma_decoder_read_pcm_frames(&decoder, samples.data(), frames, &read);
                samples.resize(static_cast<std::size_t>(read * ANALYSIS_CHANNELS));
                return samples;
            }
        };

        ma_uint64 framesFor(int milliseconds, int sampleRate)
        {
            return static_cast<ma_uint64>(std::max(0, milliseconds)) * static_cast<ma_uint64>(std::max(1, sampleRate)) / 1000;
        }

        int millisecondsFor(ma_uint64 frames, int sampleRate)
        {
            return static_cast<int>(frames * 1000 / static_cast<ma_uint64>(std::max(1, sampleRate)));
        }

        struct Biquad
        {
            double b0 = 1.0;
            double b1 = 0.0;
            double b2 = 0.0;
            double a1 = 0.0;
            double a2 = 0.0;
            double z1 = 0.0;
            double z2 = 0.0;

            double process(double input)
            {
                const double output = b0 * input + z1;
                z1 = b1 * input - a1 * output + z2;
                z2 = b2 * input - a2 * output;
                return output;
            }

            void reset()
            {
                z1 = 0.0;
                z2 = 0.0;
            }
        };

        Biquad highShelf(int sampleRate)
        {
            const double k = std::tan(PI * 1681.974450955533 / sampleRate);
            const double q = 0.7071752369554196;
            const double high = std::pow(10.0, 3.999843853973347 / 20.0);
            const double band = std::pow(high, 0.4996667741545416);
            const double a0 = 1.0 + k / q + k * k;

            Biquad filter;
            filter.b0 = (high + band * k / q + k * k) / a0;
            filter.b1 = 2.0 * (k * k - high) / a0;
            filter.b2 = (high - band * k / q + k * k) / a0;
            filter.a1 = 2.0 * (k * k - 1.0) / a0;
            filter.a2 = (1.0 - k / q + k * k) / a0;
            return filter;
        }

        Biquad highPass(int sampleRate)
        {
            const double k = std::tan(PI * 38.13547087602444 / sampleRate);
            const double q = 0.5003270373238773;
            const double a0 = 1.0 + k / q + k * k;

            Biquad filter;
            filter.b0 = 1.0;
            filter.b1 = -2.0;
            filter.b2 = 1.0;
            filter.a1 = 2.0 * (k * k - 1.0) / a0;
            filter.a2 = (1.0 - k / q + k * k) / a0;
            return filter;
        }

        double lanczos(double x)
        {
            if (std::abs(x) < 1e-9)
            {
                return 1.0;
            }

            if (std::abs(x) >= LANCZOS_LOBES)
            {
                return 0.0;
            }

            const double angle = PI * x;
            return LANCZOS_LOBES * std::sin(angle) * std::sin(angle / LANCZOS_LOBES) / (angle * angle);
        }

        using InterpolationTable = std::array<std::array<double, INTERPOLATION_TAPS>, INTERPOLATION_PHASES>;

        const InterpolationTable& interpolationTable()
        {
            static const InterpolationTable table = []
            {
                InterpolationTable values{};

                for (int phase = 0; phase < INTERPOLATION_PHASES; ++phase)
                {
                    const double offset = static_cast<double>(phase + 1) / (INTERPOLATION_PHASES + 1);
                    double sum = 0.0;

                    for (int tap = 0; tap < INTERPOLATION_TAPS; ++tap)
                    {
                        values[phase][tap] = lanczos(tap - (INTERPOLATION_TAPS / 2 - 1) - offset);
                        sum += values[phase][tap];
                    }

                    for (auto& value : values[phase])
                    {
                        value /= sum;
                    }
                }

                return values;
            }();

            return table;
        }

        struct ChannelState
        {
            Biquad shelf;
            Biquad pass;
            std::array<float, INTERPOLATION_TAPS> history{};
            std::size_t count = 0;
        };

        class LoudnessMeter
        {
        public:
            LoudnessMeter(int sampleRate, int channels)
                : channels_(static_cast<std::size_t>(std::max(1, channels))),
                  subblockFrames_(std::max<std::size_t>(1, static_cast<std::size_t>(sampleRate) * SUBBLOCK_MS / 1000)),
                  weighted_(sampleRate >= 8000),
                  states_(channels_)
            {
                for (auto& state : states_)
                {
                    if (weighted_)
                    {
                        state.shelf = highShelf(sampleRate);
                        state.pass = highPass(sampleRate);
                    }
                }
            }

            void beginSegment()
            {
                flush();

                for (auto& state : states_)
                {
                    state.shelf.reset();
                    state.pass.reset();
                    state.history.fill(0.0f);
                    state.count = 0;
                }

                segments_.emplace_back();
            }

            void feed(const float* samples, std::size_t frames)
            {
                if (segments_.empty())
                {
                    beginSegment();
                }

                const auto& table = interpolationTable();

                for (std::size_t frame = 0; frame < frames; ++frame)
                {
                    for (std::size_t channel = 0; channel < channels_; ++channel)
                    {
                        const float value = samples[frame * channels_ + channel];
                        auto& state = states_[channel];
                        const double magnitude = std::abs(value);

                        samplePeak_ = std::max(samplePeak_, magnitude);
                        truePeak_ = std::max(truePeak_, magnitude);

                        state.history[state.count % INTERPOLATION_TAPS] = value;
                        ++state.count;

                        if (state.count >= INTERPOLATION_TAPS)
                        {
                            const auto at = [&state](int tap)
                            {
                                return static_cast<double>(state.history[(state.count + static_cast<std::size_t>(tap)) % INTERPOLATION_TAPS]);
                            };

                            const double left = std::abs(at(INTERPOLATION_TAPS / 2 - 1));
                            const double right = std::abs(at(INTERPOLATION_TAPS / 2));

                            if (std::max(left, right) >= truePeak_ * CANDIDATE_RATIO)
                            {
                                for (const auto& weights : table)
                                {
                                    double interpolated = 0.0;

                                    for (int tap = 0; tap < INTERPOLATION_TAPS; ++tap)
                                    {
                                        interpolated += weights[tap] * at(tap);
                                    }

                                    truePeak_ = std::max(truePeak_, std::abs(interpolated));
                                }
                            }
                        }

                        const double heard = state.pass.process(state.shelf.process(value));
                        sum_ += heard * heard;
                    }

                    if (++frames_ == subblockFrames_)
                    {
                        segments_.back().push_back(sum_ / static_cast<double>(frames_));
                        sum_ = 0.0;
                        frames_ = 0;
                    }
                }
            }

            double integrated()
            {
                flush();

                std::vector<double> blocks;

                for (const auto& segment : segments_)
                {
                    for (std::size_t i = 0; i + BLOCK_SUBBLOCKS <= segment.size(); ++i)
                    {
                        double total = 0.0;

                        for (std::size_t j = 0; j < BLOCK_SUBBLOCKS; ++j)
                        {
                            total += segment[i + j];
                        }

                        blocks.push_back(total / BLOCK_SUBBLOCKS);
                    }
                }

                if (blocks.empty())
                {
                    double total = 0.0;
                    std::size_t count = 0;

                    for (const auto& segment : segments_)
                    {
                        for (double power : segment)
                        {
                            total += power;
                            ++count;
                        }
                    }

                    if (count > 0)
                    {
                        blocks.push_back(total / static_cast<double>(count));
                    }
                }

                const double absoluteGate = std::pow(10.0, (ABSOLUTE_GATE_LUFS - LOUDNESS_OFFSET) / 10.0);
                const auto average = [&blocks](double gate)
                {
                    double total = 0.0;
                    std::size_t count = 0;

                    for (double power : blocks)
                    {
                        if (power > gate)
                        {
                            total += power;
                            ++count;
                        }
                    }

                    return count == 0 ? 0.0 : total / static_cast<double>(count);
                };

                const double ungated = average(absoluteGate);

                if (ungated <= 0.0)
                {
                    return -100.0;
                }

                const double relativeGate = std::max(absoluteGate, ungated * std::pow(10.0, RELATIVE_GATE_LU / 10.0));
                const double gated = average(relativeGate);
                return LOUDNESS_OFFSET + 10.0 * std::log10(gated > 0.0 ? gated : ungated);
            }

            double samplePeak() const
            {
                return samplePeak_;
            }

            double truePeak() const
            {
                return truePeak_;
            }

        private:
            void flush()
            {
                if (frames_ > 0 && !segments_.empty() && segments_.back().size() < BLOCK_SUBBLOCKS)
                {
                    segments_.back().push_back(sum_ / static_cast<double>(frames_));
                }

                sum_ = 0.0;
                frames_ = 0;
            }

            std::size_t channels_;
            std::size_t subblockFrames_;
            bool weighted_;
            std::vector<ChannelState> states_;
            std::vector<std::vector<double>> segments_;
            double sum_ = 0.0;
            std::size_t frames_ = 0;
            double samplePeak_ = 0.0;
            double truePeak_ = 0.0;
        };

        struct AudibleRange
        {
            bool found = false;
            ma_uint64 first = 0;
            ma_uint64 last = 0;

            void scan(const float* samples, std::size_t frames, std::size_t channels, ma_uint64 offset, float threshold)
            {
                for (std::size_t frame = 0; frame < frames; ++frame)
                {
                    float level = 0.0f;

                    for (std::size_t channel = 0; channel < channels; ++channel)
                    {
                        level = std::max(level, std::abs(samples[frame * channels + channel]));
                    }

                    if (level > threshold)
                    {
                        if (!found)
                        {
                            first = offset + frame;
                            found = true;
                        }

                        last = offset + frame + 1;
                    }
                }
            }
        };

        void finishLoudness(TrackAnalysis& result, LoudnessMeter& meter, const AnalysisOptions& options)
        {
            result.loudnessDb = meter.integrated();
            result.peak = meter.samplePeak();
            result.truePeakDb = gainToDecibels(meter.truePeak());
            result.gainDb = normalizationGainDb(result, options);
            result.valid = true;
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

    double normalizationGainDb(const TrackAnalysis& analysis, const AnalysisOptions& options)
    {
        if (analysis.loudnessDb <= ABSOLUTE_GATE_LUFS)
        {
            return 0.0;
        }

        double gain = std::clamp(options.targetDb - analysis.loudnessDb, -options.maxCutDb, options.maxBoostDb);

        if (analysis.truePeakDb > -100.0)
        {
            gain = std::min(gain, options.ceilingDb + options.limiterAllowanceDb - analysis.truePeakDb);
        }

        return gain;
    }

    TrackAnalysis analyzeInterleaved(const std::vector<float>& samples, int channels, int sampleRate, const AnalysisOptions& options)
    {
        TrackAnalysis result;

        if (channels <= 0 || sampleRate <= 0 || samples.size() < static_cast<std::size_t>(channels))
        {
            return result;
        }

        const auto count = static_cast<std::size_t>(channels);
        const auto frames = samples.size() / count;
        const auto threshold = static_cast<float>(decibelsToGain(options.silenceDb));

        result.lengthMs = millisecondsFor(frames, sampleRate);

        AudibleRange range;
        range.scan(samples.data(), frames, count, 0, threshold);

        if (!range.found)
        {
            result.endMs = result.lengthMs;
            result.valid = true;
            return result;
        }

        result.startMs = std::min(millisecondsFor(range.first, sampleRate), options.headWindowMs);
        result.endMs = std::max(result.startMs, std::max(result.lengthMs - options.tailWindowMs, millisecondsFor(range.last, sampleRate)));

        LoudnessMeter meter(sampleRate, channels);
        meter.feed(samples.data(), frames);
        finishLoudness(result, meter, options);
        return result;
    }

    TrackAnalysis analyzeSamples(const std::vector<float>& samples, int sampleRate, const AnalysisOptions& options)
    {
        return analyzeInterleaved(samples, 1, sampleRate, options);
    }

    TrackAnalysis analyzeTrack(const std::string& path, const AnalysisOptions& options)
    {
        TrackAnalysis result;
        Decoder decoder(path);

        if (!decoder.open)
        {
            return result;
        }

        const int rate = decoder.sampleRate();
        ma_uint64 length = 0;
        ma_decoder_get_length_in_pcm_frames(&decoder.decoder, &length);

        if (length == 0 || rate <= 0)
        {
            return result;
        }

        const auto threshold = static_cast<float>(decibelsToGain(options.silenceDb));
        const auto headFrames = std::min(length, framesFor(options.headWindowMs, rate));
        LoudnessMeter meter(rate, static_cast<int>(ANALYSIS_CHANNELS));
        AudibleRange range;
        ma_uint64 tailStart = 0;

        if (millisecondsFor(length, rate) <= options.fullScanMs)
        {
            if (ma_decoder_seek_to_pcm_frame(&decoder.decoder, 0) != MA_SUCCESS)
            {
                return result;
            }

            std::vector<float> chunk(static_cast<std::size_t>(CHUNK_FRAMES * ANALYSIS_CHANNELS));
            ma_uint64 position = 0;
            meter.beginSegment();

            while (true)
            {
                ma_uint64 read = 0;
                ma_decoder_read_pcm_frames(&decoder.decoder, chunk.data(), CHUNK_FRAMES, &read);

                if (read == 0)
                {
                    break;
                }

                range.scan(chunk.data(), static_cast<std::size_t>(read), ANALYSIS_CHANNELS, position, threshold);
                meter.feed(chunk.data(), static_cast<std::size_t>(read));
                position += read;
            }

            if (position == 0)
            {
                return result;
            }

            length = position;
            tailStart = length - std::min(length, framesFor(options.tailWindowMs, rate));
        }
        else
        {
            const auto head = decoder.read(0, headFrames);
            range.scan(head.data(), head.size() / ANALYSIS_CHANNELS, ANALYSIS_CHANNELS, 0, threshold);

            const auto segmentFrames = std::min(length, framesFor(options.segmentMs, rate));
            const int segments = std::max(1, options.segments);

            for (int i = 0; i < segments; ++i)
            {
                const auto start = (length - segmentFrames) * static_cast<ma_uint64>(2 * i + 1) / static_cast<ma_uint64>(2 * segments);
                const auto part = decoder.read(start, segmentFrames);
                meter.beginSegment();
                meter.feed(part.data(), part.size() / ANALYSIS_CHANNELS);
            }

            tailStart = length - std::min(length, framesFor(options.tailWindowMs, rate));
            const auto tail = decoder.read(tailStart, length - tailStart);
            AudibleRange tailRange;
            tailRange.scan(tail.data(), tail.size() / ANALYSIS_CHANNELS, ANALYSIS_CHANNELS, tailStart, threshold);

            if (tailRange.found)
            {
                range.last = tailRange.last;
            }
            else
            {
                range.last = 0;
            }
        }

        result.lengthMs = millisecondsFor(length, rate);
        result.startMs = range.found && range.first < headFrames ? millisecondsFor(range.first, rate) : 0;
        result.endMs = millisecondsFor(std::max(range.last, tailStart), rate);
        result.endMs = std::clamp(result.endMs, result.startMs, result.lengthMs);

        finishLoudness(result, meter, options);
        return result;
    }
}
