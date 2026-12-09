#include "LocalDJ.hpp"
#include "LocalLibrary.hpp"

#include "miniaudio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace blitzdj
{
    namespace
    {
        using Lock = std::lock_guard<std::recursive_mutex>;

        constexpr std::size_t HISTORY_LIMIT = 100;
        constexpr std::size_t AI_SAMPLE_SIZE = 300;
        constexpr std::size_t ANALYSIS_CACHE_LIMIT = 500;
        constexpr int RESTART_THRESHOLD_MS = 3000;
        constexpr int IDLE_INTERVAL_MS = 100;
        constexpr int ACTIVE_INTERVAL_MS = 15;
        constexpr int MAX_LOAD_ATTEMPTS = 5;
        constexpr int MAX_LEADING_TRIM_MS = 8000;
        constexpr int DUCK_IN_MS = 350;
        constexpr int DUCK_OUT_MS = 900;
        constexpr int PAUSE_FADE_MS = 80;
        constexpr int SEEK_FADE_MS = 40;
        constexpr double LIMITER_CEILING_DB = -1.0;
        constexpr double LIMITER_RELEASE_SECONDS = 0.25;
        constexpr double LIMITER_LOOKAHEAD_SECONDS = 0.005;
        constexpr double MIN_TARGET_LOUDNESS = -24.0;
        constexpr double MAX_TARGET_LOUDNESS = -8.0;
        constexpr double VOICE_OFFSET_DB = 1.0;
        constexpr double VOICE_MAX_BOOST_DB = 12.0;
        constexpr double VOICE_MAX_CUT_DB = 20.0;
        constexpr double ANALYSIS_RAMP_MS = 1500.0;
        constexpr double SETTING_RAMP_MS = 400.0;
        constexpr double HALF_PI = 1.57079632679489661923;
        constexpr double PI = 2.0 * HALF_PI;
        constexpr float EQUALIZER_LIMIT_DB = 12.0f;
        constexpr float EQUALIZER_SMOOTHING = 0.25f;
        constexpr int EQUALIZER_BANDS = 3;
        constexpr ma_uint32 EQUALIZER_BLOCK = 256;

        struct SoundDeleter
        {
            void operator()(ma_sound* sound) const
            {
                if (sound)
                {
                    ma_sound_uninit(sound);
                    delete sound;
                }
            }
        };

        using SoundPtr = std::unique_ptr<ma_sound, SoundDeleter>;

        struct Deck
        {
            SoundPtr sound;
            SpotifyTrack track;

            int lengthMs = 0;
            int endMs = 0;
            bool transitionTried = false;
            bool analyzed = false;

            float gain = 1.0f;
            float gainFrom = 1.0f;
            double gainStart = 0.0;
            double gainLength = 0.0;
            float fadeFrom = 1.0f;
            float fadeTo = 1.0f;
            double fadeStart = 0.0;
            double fadeLength = 0.0;

            bool fadeDone(double now) const
            {
                return fadeLength <= 0.0 || now - fadeStart >= fadeLength;
            }

            bool gainDone(double now) const
            {
                return gainLength <= 0.0 || now - gainStart >= gainLength;
            }

            float currentGain(double now) const
            {
                if (gainDone(now))
                {
                    return gain;
                }

                const auto t = static_cast<float>(std::clamp((now - gainStart) / gainLength, 0.0, 1.0));
                return gainFrom + (gain - gainFrom) * t;
            }

            void setGain(double now, float target, double milliseconds)
            {
                gainFrom = currentGain(now);
                gain = target;
                gainStart = now;
                gainLength = std::max(0.0, milliseconds);
            }

            float fadeFactor(double now) const
            {
                if (fadeLength <= 0.0)
                {
                    return fadeTo;
                }

                const double t = std::clamp((now - fadeStart) / fadeLength, 0.0, 1.0);

                if (fadeTo >= fadeFrom)
                {
                    return fadeFrom + (fadeTo - fadeFrom) * static_cast<float>(std::sin(t * HALF_PI));
                }

                return fadeTo + (fadeFrom - fadeTo) * static_cast<float>(std::cos(t * HALF_PI));
            }

            void startFade(double now, float target, double milliseconds)
            {
                fadeFrom = fadeFactor(now);
                fadeTo = target;
                fadeStart = now;
                fadeLength = std::max(0.0, milliseconds);
            }

            void apply(double now) const
            {
                ma_sound_set_volume(sound.get(), currentGain(now) * fadeFactor(now));
            }
        };

        struct VoiceDeck
        {
            std::vector<float> samples;
            ma_audio_buffer buffer{};
            bool bufferReady = false;
            SoundPtr sound;

            ~VoiceDeck()
            {
                sound.reset();

                if (bufferReady)
                {
                    ma_audio_buffer_uninit(&buffer);
                }
            }
        };

        struct LimiterNode
        {
            ma_node_base base;
            ma_uint32 channels = 2;
            float ceiling = 0.89f;
            float release = 0.9999f;
            std::size_t lookahead = 1;
            std::vector<float> delay;
            std::vector<float> holdValues;
            std::vector<std::size_t> holdFrames;
            std::size_t holdHead = 0;
            std::size_t holdSize = 0;
            std::vector<float> window;
            double windowSum = 0.0;
            float envelope = 1.0f;
            std::size_t frame = 0;
            std::atomic<bool> enabled{true};
            std::atomic<float> reduction{1.0f};

            void prepare(ma_uint32 channelCount, std::size_t frames)
            {
                channels = std::max<ma_uint32>(1, channelCount);
                lookahead = std::max<std::size_t>(1, frames);
                delay.assign(lookahead * channels, 0.0f);
                holdValues.assign(lookahead, 1.0f);
                holdFrames.assign(lookahead, 0);
                holdHead = 0;
                holdSize = 0;
                window.assign(lookahead, 1.0f);
                windowSum = static_cast<double>(lookahead);
                envelope = 1.0f;
                frame = 0;
            }

            float hold(float required)
            {
                while (holdSize > 0 && holdFrames[holdHead] + lookahead <= frame)
                {
                    holdHead = (holdHead + 1) % lookahead;
                    --holdSize;
                }

                while (holdSize > 0 && holdValues[(holdHead + holdSize - 1) % lookahead] >= required)
                {
                    --holdSize;
                }

                holdValues[(holdHead + holdSize) % lookahead] = required;
                holdFrames[(holdHead + holdSize) % lookahead] = frame;
                ++holdSize;
                return holdValues[holdHead];
            }
        };

        void processLimiter(ma_node* node, const float** framesIn, ma_uint32* frameCountIn, float** framesOut, ma_uint32* frameCountOut)
        {
            auto* limiter = reinterpret_cast<LimiterNode*>(node);
            const ma_uint32 frames = std::min(*frameCountIn, *frameCountOut);
            const ma_uint32 channels = limiter->channels;
            const std::size_t lookahead = limiter->lookahead;
            const float* input = framesIn[0];
            float* output = framesOut[0];
            const bool enabled = limiter->enabled.load(std::memory_order_relaxed);
            float lowest = 1.0f;

            for (ma_uint32 index = 0; index < frames; ++index)
            {
                const float* in = input + index * channels;
                float* out = output + index * channels;
                const std::size_t slot = limiter->frame % lookahead;
                float peak = 0.0f;

                for (ma_uint32 channel = 0; channel < channels; ++channel)
                {
                    peak = std::max(peak, std::abs(in[channel]));
                    limiter->delay[slot * channels + channel] = in[channel];
                }

                const float required = enabled && peak > limiter->ceiling ? limiter->ceiling / peak : 1.0f;
                const float held = limiter->hold(required);

                if (held < limiter->envelope)
                {
                    limiter->envelope = held;
                }
                else
                {
                    limiter->envelope = held - (held - limiter->envelope) * limiter->release;
                }

                limiter->windowSum += static_cast<double>(limiter->envelope) - limiter->window[slot];
                limiter->window[slot] = limiter->envelope;

                const float gain = std::min(1.0f, static_cast<float>(limiter->windowSum / static_cast<double>(lookahead)));
                const std::size_t oldest = (limiter->frame + 1) % lookahead;
                lowest = std::min(lowest, gain);

                for (ma_uint32 channel = 0; channel < channels; ++channel)
                {
                    out[channel] = std::clamp(limiter->delay[oldest * channels + channel] * gain, -1.0f, 1.0f);
                }

                ++limiter->frame;
            }

            limiter->reduction.store(lowest, std::memory_order_relaxed);
            *frameCountIn = frames;
            *frameCountOut = frames;
        }

        ma_node_vtable limiterVtable = {
            processLimiter,
            nullptr,
            1,
            1,
            0
        };

        struct BandFilter
        {
            double b0 = 1.0;
            double b1 = 0.0;
            double b2 = 0.0;
            double a1 = 0.0;
            double a2 = 0.0;
            std::array<double, MA_MAX_CHANNELS> z1{};
            std::array<double, MA_MAX_CHANNELS> z2{};

            void design(int band, double gainDb, double sampleRate)
            {
                const double frequency = std::min(band == 0 ? 120.0 : (band == 1 ? 1000.0 : 6000.0), sampleRate * 0.45);
                const double a = std::pow(10.0, gainDb / 40.0);
                const double w = 2.0 * PI * frequency / sampleRate;
                const double c = std::cos(w);
                const double alpha = std::sin(w) / (band == 1 ? 1.4 : std::sqrt(2.0));
                const double root = 2.0 * std::sqrt(a) * alpha;
                double a0 = 1.0;

                if (band == 1)
                {
                    a0 = 1.0 + alpha / a;
                    b0 = 1.0 + alpha * a;
                    b1 = -2.0 * c;
                    b2 = 1.0 - alpha * a;
                    a1 = -2.0 * c;
                    a2 = 1.0 - alpha / a;
                }
                else
                {
                    const double side = band == 0 ? 1.0 : -1.0;
                    a0 = (a + 1.0) + side * (a - 1.0) * c + root;
                    b0 = a * ((a + 1.0) - side * (a - 1.0) * c + root);
                    b1 = side * 2.0 * a * ((a - 1.0) - side * (a + 1.0) * c);
                    b2 = a * ((a + 1.0) - side * (a - 1.0) * c - root);
                    a1 = side * -2.0 * ((a - 1.0) + side * (a + 1.0) * c);
                    a2 = (a + 1.0) + side * (a - 1.0) * c - root;
                }

                b0 /= a0;
                b1 /= a0;
                b2 /= a0;
                a1 /= a0;
                a2 /= a0;
            }

            double process(double input, ma_uint32 channel)
            {
                const double output = b0 * input + z1[channel];
                z1[channel] = b1 * input - a1 * output + z2[channel];
                z2[channel] = b2 * input - a2 * output;
                return output;
            }
        };

        struct EqualizerNode
        {
            ma_node_base base;
            ma_uint32 channels = 2;
            double sampleRate = 48000.0;
            std::array<std::atomic<float>, EQUALIZER_BANDS> target{};
            std::array<float, EQUALIZER_BANDS> applied{};
            std::array<BandFilter, EQUALIZER_BANDS> filters{};
        };

        void processEqualizer(ma_node* node, const float** framesIn, ma_uint32* frameCountIn, float** framesOut, ma_uint32* frameCountOut)
        {
            auto* equalizer = reinterpret_cast<EqualizerNode*>(node);
            const ma_uint32 frames = std::min(*frameCountIn, *frameCountOut);
            const ma_uint32 channels = std::min<ma_uint32>(equalizer->channels, MA_MAX_CHANNELS);
            const float* input = framesIn[0];
            float* output = framesOut[0];

            for (ma_uint32 start = 0; start < frames; start += EQUALIZER_BLOCK)
            {
                const ma_uint32 end = std::min(frames, start + EQUALIZER_BLOCK);

                for (int band = 0; band < EQUALIZER_BANDS; ++band)
                {
                    const float wanted = equalizer->target[band].load(std::memory_order_relaxed);
                    float& value = equalizer->applied[band];

                    if (value == wanted)
                    {
                        continue;
                    }

                    value = std::abs(wanted - value) < 0.05f ? wanted : value + (wanted - value) * EQUALIZER_SMOOTHING;
                    equalizer->filters[band].design(band, value, equalizer->sampleRate);
                }

                for (ma_uint32 frame = start; frame < end; ++frame)
                {
                    for (ma_uint32 channel = 0; channel < channels; ++channel)
                    {
                        double sample = input[frame * channels + channel];

                        for (auto& filter : equalizer->filters)
                        {
                            sample = filter.process(sample, channel);
                        }

                        output[frame * channels + channel] = static_cast<float>(sample);
                    }
                }
            }

            *frameCountIn = frames;
            *frameCountOut = frames;
        }

        ma_node_vtable equalizerVtable = {
            processEqualizer,
            nullptr,
            1,
            1,
            0
        };

        Equalizer clampEqualizer(const Equalizer& value)
        {
            const auto limit = [](float gain)
            {
                return std::isfinite(gain) ? std::clamp(gain, -EQUALIZER_LIMIT_DB, EQUALIZER_LIMIT_DB) : 0.0f;
            };

            return Equalizer{limit(value.bassDb), limit(value.midDb), limit(value.trebleDb)};
        }

        enum class Transition
        {
            Start,
            Crossfade,
            End,
            Skip,
            Direct
        };

        float volumeGain(int volume)
        {
            const float level = static_cast<float>(volume) / 100.0f;
            return level * level;
        }

        std::string fileError(const std::string& path, ma_result result)
        {
            return "Could not open " + std::filesystem::u8path(path).filename().u8string() + " (" + ma_result_description(result) + ").";
        }

        struct TrackEvent
        {
            SpotifyTrack track;
            std::optional<SpotifyTrack> upNext;
        };
    }

    struct LocalDJ::Impl
    {
        LocalDJConfig config;

        BlitzAI ai;

        mutable std::recursive_mutex mutex;

        std::unique_ptr<ma_engine> engine;
        std::unique_ptr<ma_sound_group> musicGroup;
        std::unique_ptr<ma_sound_group> voiceGroup;
        std::unique_ptr<LimiterNode> limiter;
        std::unique_ptr<EqualizerNode> equalizerNode;
        Equalizer equalizer;
        bool initialized = false;

        std::vector<SpotifyTrack> library;
        std::unordered_map<std::string, std::size_t> index;
        std::string folder;
        std::string filter;

        std::optional<Deck> current;
        std::vector<Deck> fading;
        std::deque<SpotifyTrack> queue;
        std::deque<SpotifyTrack> history;
        std::unordered_set<std::string> broken;
        std::optional<SpotifyTrack> planned;

        std::vector<std::unique_ptr<VoiceDeck>> voices;
        bool ducked = false;

        std::string sequenceAnchor;

        bool paused = false;
        bool shuffle = false;
        std::string repeat = "off";
        bool autoDJ = true;
        bool normalize = true;
        double targetLoudness = -14.0;
        int volume = 100;
        int crossfadeMs = 6000;

        std::string lastError;

        std::mt19937 random{std::random_device{}()};

        std::unordered_map<std::string, TrackAnalysis> analyses;
        std::deque<std::string> analysisOrder;
        std::unordered_map<std::string, std::string> artwork;
        std::deque<SpotifyTrack> analysisQueue;
        std::unordered_set<std::string> analysisPending;
        std::mutex analysisMutex;
        std::condition_variable analysisWake;
        std::thread analyzer;

        std::vector<TrackEvent> events;
        TrackListener listener;
        std::mutex listenerMutex;

        std::thread monitor;
        std::atomic<bool> running{false};
        std::mutex monitorMutex;
        std::condition_variable wakeup;

        explicit Impl(LocalDJConfig value)
            : config(std::move(value))
        {
            autoDJ = config.autoDJ;
            normalize = config.normalize;
            targetLoudness = clampTarget(config.targetLoudnessDb);
            volume = std::clamp(config.volume, 0, 100);
            crossfadeMs = std::max(0, config.crossfadeMs);
            equalizer = clampEqualizer(config.equalizer);
        }

        void applyEqualizer()
        {
            if (!equalizerNode)
            {
                return;
            }

            equalizerNode->target[0].store(equalizer.bassDb);
            equalizerNode->target[1].store(equalizer.midDb);
            equalizerNode->target[2].store(equalizer.trebleDb);
        }

        void setError(const std::string& message)
        {
            lastError = message;
        }

        double now() const
        {
            return engine ? static_cast<double>(ma_engine_get_time_in_milliseconds(engine.get())) : 0.0;
        }

        void rebuildIndex()
        {
            index.clear();

            for (std::size_t i = 0; i < library.size(); ++i)
            {
                index[library[i].uri] = i;
                index[library[i].id] = i;
            }

            broken.clear();
            planned.reset();
        }

        std::optional<SpotifyTrack> find(const std::string& key) const
        {
            const auto found = index.find(key);

            if (found != index.end())
            {
                return library[found->second];
            }

            if (isLocalTrackUri(key) || isSupportedAudioFile(key))
            {
                const auto path = localTrackPath(key);
                std::error_code error;

                if (std::filesystem::is_regular_file(std::filesystem::u8path(path), error))
                {
                    return readLocalTrack(path);
                }
            }

            return std::nullopt;
        }

        std::vector<SpotifyTrack> candidates() const
        {
            std::vector<SpotifyTrack> playable;
            std::vector<SpotifyTrack> matches;

            for (const auto& track : library)
            {
                if (broken.count(track.id) != 0)
                {
                    continue;
                }

                playable.push_back(track);

                if (!filter.empty() && matchesLocalFilter(track, filter))
                {
                    matches.push_back(track);
                }
            }

            return matches.empty() ? playable : matches;
        }

        int cursorMs(const Deck& deck) const
        {
            float seconds = 0.0f;

            if (ma_sound_get_cursor_in_seconds(deck.sound.get(), &seconds) != MA_SUCCESS)
            {
                return 0;
            }

            return static_cast<int>(seconds * 1000.0f);
        }

        static double clampTarget(double value)
        {
            return std::isfinite(value) ? std::clamp(value, MIN_TARGET_LOUDNESS, MAX_TARGET_LOUDNESS) : -14.0;
        }

        AnalysisOptions analysisOptions() const
        {
            return AnalysisOptions{};
        }

        AnalysisOptions gainOptions() const
        {
            AnalysisOptions options;
            options.targetDb = targetLoudness;
            options.ceilingDb = LIMITER_CEILING_DB;
            return options;
        }

        std::string artworkFor(const SpotifyTrack& track) const
        {
            const auto path = resolveLocalArtwork(localTrackPath(track.uri), config.artworkPath, track.id);
            return path.empty() ? std::string() : localTrackUri(path);
        }

        void storeAnalysis(const std::string& id, const TrackAnalysis& analysis, const std::string& image)
        {
            if (analyses.count(id) == 0)
            {
                analysisOrder.push_back(id);
            }

            analyses[id] = analysis;
            artwork[id] = image;

            while (analysisOrder.size() > ANALYSIS_CACHE_LIMIT)
            {
                analyses.erase(analysisOrder.front());
                artwork.erase(analysisOrder.front());
                analysisOrder.pop_front();
            }
        }

        void decorate(SpotifyTrack& track) const
        {
            if (!track.imageUrl.empty())
            {
                return;
            }

            const auto found = artwork.find(track.id);

            if (found != artwork.end())
            {
                track.imageUrl = found->second;
            }
        }

        std::optional<SpotifyTrack> decorated(std::optional<SpotifyTrack> track) const
        {
            if (track)
            {
                decorate(*track);
            }

            return track;
        }

        void requestAnalysis(const SpotifyTrack& track)
        {
            if (track.id.empty() || analyses.count(track.id) != 0)
            {
                return;
            }

            if (config.noDevice)
            {
                storeAnalysis(track.id, analyzeTrack(localTrackPath(track.uri), analysisOptions()), artworkFor(track));
                return;
            }

            {
                std::lock_guard<std::mutex> lock(analysisMutex);

                if (!analysisPending.insert(track.id).second)
                {
                    return;
                }

                analysisQueue.push_back(track);
            }

            analysisWake.notify_one();
        }

        void applyAnalysis(Deck& deck, const TrackAnalysis& analysis, double rampMs = 0.0)
        {
            deck.analyzed = true;

            if (!analysis.valid)
            {
                return;
            }

            const auto target = normalize ? static_cast<float>(decibelsToGain(normalizationGainDb(analysis, gainOptions()))) : 1.0f;
            deck.setGain(now(), target, rampMs);

            if (config.trimSilence && analysis.endMs > 0 && deck.lengthMs > 0)
            {
                deck.endMs = std::min(deck.lengthMs, analysis.endMs);
            }
        }

        void refreshGains()
        {
            const double time = now();

            auto refresh = [this, time](Deck& deck)
            {
                const auto found = analyses.find(deck.track.id);

                if (normalize && found != analyses.end())
                {
                    applyAnalysis(deck, found->second, SETTING_RAMP_MS);
                }
                else if (!normalize)
                {
                    deck.setGain(time, 1.0f, SETTING_RAMP_MS);
                }

                deck.apply(time);
            };

            if (current)
            {
                refresh(*current);
            }

            for (auto& deck : fading)
            {
                refresh(deck);
            }

            wakeup.notify_all();
        }

        float voiceGain(const TrackAnalysis& analysis) const
        {
            if (!analysis.valid || analysis.loudnessDb <= -70.0)
            {
                return 1.0f;
            }

            const ma_uint32 channels = engine ? ma_engine_get_channels(engine.get()) : config.channels;
            const double playedLoudness = analysis.loudnessDb + (channels >= 2 ? gainToDecibels(std::sqrt(2.0)) : 0.0);
            double gainDb = std::clamp(targetLoudness + VOICE_OFFSET_DB - playedLoudness, -VOICE_MAX_CUT_DB, VOICE_MAX_BOOST_DB);
            gainDb = std::min(gainDb, LIMITER_CEILING_DB + 1.0 - analysis.truePeakDb);
            return static_cast<float>(decibelsToGain(gainDb));
        }

        void analyzerLoop()
        {
            while (running.load())
            {
                SpotifyTrack track;

                {
                    std::unique_lock<std::mutex> lock(analysisMutex);
                    analysisWake.wait(lock, [this] { return !running.load() || !analysisQueue.empty(); });

                    if (!running.load())
                    {
                        return;
                    }

                    track = analysisQueue.front();
                    analysisQueue.pop_front();
                }

                const auto analysis = analyzeTrack(localTrackPath(track.uri), analysisOptions());
                const auto image = artworkFor(track);

                {
                    Lock lock(mutex);
                    storeAnalysis(track.id, analysis, image);

                    if (current && current->track.id == track.id && !current->analyzed)
                    {
                        applyAnalysis(*current, analysis, ANALYSIS_RAMP_MS);
                        current->apply(now());
                    }
                }

                std::lock_guard<std::mutex> lock(analysisMutex);
                analysisPending.erase(track.id);
            }
        }

        std::optional<Deck> load(const SpotifyTrack& track)
        {
            const auto path = localTrackPath(track.uri);

            SoundPtr sound(new ma_sound);
            const ma_uint32 flags = MA_SOUND_FLAG_NO_SPATIALIZATION |
                (config.noDevice ? MA_SOUND_FLAG_DECODE : MA_SOUND_FLAG_STREAM);

#ifdef _WIN32
            const auto widePath = std::filesystem::u8path(path).wstring();
            const ma_result result = ma_sound_init_from_file_w(engine.get(), widePath.c_str(), flags, musicGroup.get(), nullptr, sound.get());
#else
            const ma_result result = ma_sound_init_from_file(engine.get(), path.c_str(), flags, musicGroup.get(), nullptr, sound.get());
#endif

            if (result != MA_SUCCESS)
            {
                delete sound.release();
                broken.insert(track.id);
                setError(fileError(path, result));
                return std::nullopt;
            }

            Deck deck;
            deck.sound = std::move(sound);
            deck.track = track;

            float seconds = 0.0f;
            const auto known = analyses.find(track.id);

            if (known != analyses.end() && known->second.valid && known->second.lengthMs > 0)
            {
                deck.lengthMs = known->second.lengthMs;
            }
            else if (ma_sound_get_length_in_seconds(deck.sound.get(), &seconds) == MA_SUCCESS && seconds > 0.0f)
            {
                deck.lengthMs = static_cast<int>(seconds * 1000.0f);
            }
            else
            {
                deck.lengthMs = track.durationMs;
            }

            deck.endMs = deck.lengthMs;
            deck.track.durationMs = deck.lengthMs;

            const auto cached = analyses.find(track.id);

            if (cached != analyses.end())
            {
                applyAnalysis(deck, cached->second);
            }
            else
            {
                requestAnalysis(track);
                const auto computed = analyses.find(track.id);

                if (computed != analyses.end())
                {
                    applyAnalysis(deck, computed->second);
                }
            }

            ma_sound_set_looping(deck.sound.get(), repeat == "track" ? MA_TRUE : MA_FALSE);
            return deck;
        }

        int leadingTrim(const Deck& deck) const
        {
            if (!config.trimSilence)
            {
                return 0;
            }

            const auto found = analyses.find(deck.track.id);

            if (found == analyses.end() || !found->second.valid)
            {
                return 0;
            }

            return std::clamp(found->second.startMs, 0, MAX_LEADING_TRIM_MS);
        }

        std::vector<SpotifyTrack> selectSmart(std::vector<SpotifyTrack> pool, std::size_t count, const std::string& avoid)
        {
            std::shuffle(pool.begin(), pool.end(), random);

            if (pool.size() > AI_SAMPLE_SIZE)
            {
                pool.resize(AI_SAMPLE_SIZE);
            }

            pool.erase(std::remove_if(pool.begin(), pool.end(), [&avoid](const SpotifyTrack& track)
            {
                return track.id == avoid;
            }), pool.end());

            auto selected = ai.selectTracks(pool, count);

            for (const auto& track : pool)
            {
                if (selected.size() >= count)
                {
                    break;
                }

                const bool chosen = std::any_of(selected.begin(), selected.end(), [&track](const SpotifyTrack& item)
                {
                    return item.id == track.id;
                });

                if (!chosen)
                {
                    selected.push_back(track);
                }
            }

            return selected;
        }

        std::optional<SpotifyTrack> pickRandom(const std::vector<SpotifyTrack>& pool, const std::string& avoid)
        {
            std::vector<const SpotifyTrack*> options;

            for (const auto& track : pool)
            {
                if (track.id != avoid)
                {
                    options.push_back(&track);
                }
            }

            if (options.empty())
            {
                return pool.empty() ? std::nullopt : std::optional<SpotifyTrack>(pool.front());
            }

            std::uniform_int_distribution<std::size_t> pick(0, options.size() - 1);
            return *options[pick(random)];
        }

        std::optional<SpotifyTrack> chooseFromLibrary(bool userAction)
        {
            const auto pool = candidates();

            if (pool.empty())
            {
                return std::nullopt;
            }

            const std::string currentId = current ? current->track.id : std::string();

            if (autoDJ)
            {
                const auto selected = selectSmart(pool, 1, currentId);

                if (!selected.empty())
                {
                    return selected.front();
                }

                return pickRandom(pool, currentId);
            }

            if (shuffle)
            {
                return pickRandom(pool, currentId);
            }

            std::size_t position = 0;
            const std::string anchor = sequenceAnchor.empty() ? currentId : sequenceAnchor;

            for (std::size_t i = 0; i < library.size(); ++i)
            {
                if (library[i].id != anchor)
                {
                    continue;
                }

                for (std::size_t j = 0; j < pool.size(); ++j)
                {
                    if (index.at(pool[j].id) > i)
                    {
                        position = j;
                        break;
                    }

                    position = pool.size();
                }

                break;
            }

            if (position >= pool.size())
            {
                if (repeat != "context" && !userAction && !currentId.empty())
                {
                    return std::nullopt;
                }

                position = 0;
            }

            return pool[position];
        }

        bool plannedUsable() const
        {
            if (!planned || broken.count(planned->id) != 0 || index.count(planned->id) == 0)
            {
                return false;
            }

            return !current || planned->id != current->track.id;
        }

        std::optional<SpotifyTrack> pickNext(bool userAction)
        {
            while (!queue.empty())
            {
                auto track = queue.front();
                queue.pop_front();

                if (broken.count(track.id) == 0)
                {
                    return track;
                }
            }

            if (sequenceAnchor.empty() && plannedUsable())
            {
                auto track = *planned;
                planned.reset();
                return track;
            }

            planned.reset();
            return chooseFromLibrary(userAction);
        }

        std::optional<SpotifyTrack> peekNext()
        {
            for (const auto& track : queue)
            {
                if (broken.count(track.id) == 0)
                {
                    return track;
                }
            }

            if (!plannedUsable())
            {
                planned = chooseFromLibrary(false);
            }

            return planned;
        }

        void learn(const Deck& deck, Transition transition)
        {
            if (deck.track.id.empty())
            {
                return;
            }

            if (transition == Transition::Crossfade || transition == Transition::End)
            {
                ai.recordCompleted(deck.track);
            }
            else if (transition == Transition::Skip || transition == Transition::Direct)
            {
                if (deck.lengthMs > 0 && cursorMs(deck) < deck.lengthMs / 2)
                {
                    ai.recordSkip(deck.track, static_cast<double>(cursorMs(deck)) / deck.lengthMs);
                }
                else
                {
                    return;
                }
            }
            else
            {
                return;
            }

            saveProfile();
        }

        bool saveProfile()
        {
            if (config.profilePath.empty())
            {
                return false;
            }

            std::error_code error;
            const auto path = std::filesystem::u8path(config.profilePath);

            if (path.has_parent_path())
            {
                std::filesystem::create_directories(path.parent_path(), error);
            }

            const auto temporary = config.profilePath + ".tmp";

            {
                std::ofstream file(std::filesystem::u8path(temporary), std::ios::binary | std::ios::trunc);

                if (!file)
                {
                    return false;
                }

                file << ai.exportProfile().dump(-1, ' ', false, Json::error_handler_t::replace);
            }

            std::filesystem::rename(std::filesystem::u8path(temporary), path, error);

            if (error)
            {
                std::filesystem::remove(path, error);
                std::filesystem::rename(std::filesystem::u8path(temporary), path, error);
            }

            return !error;
        }

        void retire(Deck deck, int fadeMs)
        {
            if (!deck.sound)
            {
                return;
            }

            if (fadeMs > 0 && ma_sound_is_playing(deck.sound.get()))
            {
                ma_sound_set_looping(deck.sound.get(), MA_FALSE);
                deck.startFade(now(), 0.0f, fadeMs);
                fading.push_back(std::move(deck));
            }
        }

        void announce()
        {
            if (!current)
            {
                return;
            }

            const auto upNext = peekNext();

            if (upNext)
            {
                requestAnalysis(*upNext);
            }

            SpotifyTrack started = current->track;
            decorate(started);
            events.push_back(TrackEvent{started, decorated(upNext)});
        }

        bool advance(Transition transition, std::optional<SpotifyTrack> requested = std::nullopt)
        {
            if (!initialized)
            {
                setError("Local player is not initialized.");
                return false;
            }

            const bool userAction = transition == Transition::Skip || transition == Transition::Direct || transition == Transition::Start;
            std::optional<Deck> next;
            std::optional<SpotifyTrack> candidate = requested ? requested : pickNext(userAction);

            sequenceAnchor.clear();

            for (int attempt = 0; attempt < MAX_LOAD_ATTEMPTS && candidate && !next; ++attempt)
            {
                next = load(*candidate);

                if (!next)
                {
                    if (requested)
                    {
                        break;
                    }

                    sequenceAnchor = candidate->id;
                    candidate = pickNext(true);
                }
            }

            sequenceAnchor.clear();

            if (!next)
            {
                if (!candidate && library.empty())
                {
                    setError("No local music found. Choose a folder with mp3, flac, wav or ogg files.");
                }
                else if (!candidate)
                {
                    setError("Reached the end of the local music list.");
                }

                if (current && transition == Transition::Crossfade)
                {
                    current->transitionTried = true;
                }
                else if (current && transition == Transition::End)
                {
                    learn(*current, transition);
                    current.reset();
                    paused = false;
                }

                return false;
            }

            int fadeMs = 0;

            if (transition == Transition::Crossfade)
            {
                fadeMs = crossfadeMs;
            }
            else if (transition == Transition::Skip || transition == Transition::Direct)
            {
                fadeMs = paused ? 0 : std::max(0, config.skipFadeMs);
            }

            if (transition == Transition::Skip || transition == Transition::Direct)
            {
                stopVoices();
            }

            if (current)
            {
                learn(*current, transition);
                retire(std::move(*current), fadeMs);
                current.reset();
            }

            const int trim = leadingTrim(*next);

            if (trim > 0)
            {
                ma_sound_seek_to_pcm_frame(next->sound.get(), static_cast<ma_uint64>(trim) * ma_engine_get_sample_rate(engine.get()) / 1000);
            }

            const double time = now();
            next->fadeFrom = fadeMs > 0 ? 0.0f : 1.0f;
            next->fadeTo = 1.0f;
            next->fadeStart = time;
            next->fadeLength = fadeMs;
            next->apply(time);

            ma_sound_start(next->sound.get());

            history.push_back(next->track);

            while (history.size() > HISTORY_LIMIT)
            {
                history.pop_front();
            }

            ai.recordPlayed(next->track);
            current = std::move(next);
            paused = false;
            lastError.clear();
            announce();
            return true;
        }

        void stopVoices()
        {
            voices.clear();

            if (ducked && musicGroup)
            {
                ma_sound_group_set_fade_in_milliseconds(musicGroup.get(), -1.0f, 1.0f, DUCK_OUT_MS);
                ducked = false;
            }
        }

        bool fadesActive() const
        {
            const double time = now();

            if (current && (!current->fadeDone(time) || !current->gainDone(time)))
            {
                return true;
            }

            return !fading.empty() || !voices.empty() || ducked;
        }

        void tick()
        {
            Lock lock(mutex);

            if (!initialized)
            {
                return;
            }

            const double time = now();

            fading.erase(std::remove_if(fading.begin(), fading.end(), [time](Deck& deck)
            {
                const bool finished = !ma_sound_is_playing(deck.sound.get()) ||
                    ma_sound_at_end(deck.sound.get()) ||
                    (deck.fadeDone(time) && deck.fadeTo <= 0.0f);

                if (!finished)
                {
                    deck.apply(time);
                }

                return finished;
            }), fading.end());

            voices.erase(std::remove_if(voices.begin(), voices.end(), [](const std::unique_ptr<VoiceDeck>& voice)
            {
                return ma_sound_at_end(voice->sound.get()) || !ma_sound_is_playing(voice->sound.get());
            }), voices.end());

            if (voices.empty() && ducked)
            {
                ma_sound_group_set_fade_in_milliseconds(musicGroup.get(), -1.0f, 1.0f, DUCK_OUT_MS);
                ducked = false;
            }

            if (!current || paused)
            {
                return;
            }

            current->apply(time);

            if (repeat == "track")
            {
                return;
            }

            const int end = current->endMs > 0 ? current->endMs : current->lengthMs;
            const int position = cursorMs(*current);

            if (!current->transitionTried && crossfadeMs > 0 && end > crossfadeMs * 2 && end - position <= crossfadeMs)
            {
                advance(Transition::Crossfade);
                return;
            }

            const bool reachedAudibleEnd = end > 0 && end < current->lengthMs && position >= end;

            if (reachedAudibleEnd || ma_sound_at_end(current->sound.get()) || !ma_sound_is_playing(current->sound.get()))
            {
                advance(Transition::End);
            }
        }

        void dispatch()
        {
            std::vector<TrackEvent> pending;
            TrackListener callback;

            {
                Lock lock(mutex);
                pending.swap(events);
            }

            {
                std::lock_guard<std::mutex> lock(listenerMutex);
                callback = listener;
            }

            if (!callback)
            {
                return;
            }

            for (const auto& event : pending)
            {
                callback(event.track, event.upNext);
            }
        }

        void monitorLoop()
        {
            while (running.load())
            {
                tick();
                dispatch();

                bool active = false;

                {
                    Lock lock(mutex);
                    active = fadesActive();
                }

                std::unique_lock<std::mutex> lock(monitorMutex);
                wakeup.wait_for(lock, std::chrono::milliseconds(active ? ACTIVE_INTERVAL_MS : IDLE_INTERVAL_MS), [this]
                {
                    return !running.load();
                });
            }
        }

        bool setupGraph()
        {
            musicGroup = std::make_unique<ma_sound_group>();
            voiceGroup = std::make_unique<ma_sound_group>();

            if (ma_sound_group_init(engine.get(), 0, nullptr, musicGroup.get()) != MA_SUCCESS)
            {
                musicGroup.reset();
                voiceGroup.reset();
                return false;
            }

            if (ma_sound_group_init(engine.get(), 0, nullptr, voiceGroup.get()) != MA_SUCCESS)
            {
                ma_sound_group_uninit(musicGroup.get());
                musicGroup.reset();
                voiceGroup.reset();
                return false;
            }

            const ma_uint32 channels = ma_engine_get_channels(engine.get());
            limiter = std::make_unique<LimiterNode>();
            limiter->enabled.store(config.limiter);

            const double rate = ma_engine_get_sample_rate(engine.get());
            const double releaseFrames = LIMITER_RELEASE_SECONDS * rate;
            limiter->release = static_cast<float>(std::exp(-1.0 / std::max(1.0, releaseFrames)));
            limiter->ceiling = static_cast<float>(decibelsToGain(LIMITER_CEILING_DB));
            limiter->prepare(channels, static_cast<std::size_t>(LIMITER_LOOKAHEAD_SECONDS * rate));

            ma_node_config nodeConfig = ma_node_config_init();
            nodeConfig.vtable = &limiterVtable;
            nodeConfig.pInputChannels = &channels;
            nodeConfig.pOutputChannels = &channels;

            if (ma_node_init(ma_engine_get_node_graph(engine.get()), &nodeConfig, nullptr, &limiter->base) != MA_SUCCESS)
            {
                limiter.reset();
                return true;
            }

            ma_node_attach_output_bus(&limiter->base, 0, ma_engine_get_endpoint(engine.get()), 0);
            ma_node_attach_output_bus(musicGroup.get(), 0, &limiter->base, 0);
            ma_node_attach_output_bus(voiceGroup.get(), 0, &limiter->base, 0);
            setupEqualizer(channels);
            return true;
        }

        void setupEqualizer(ma_uint32 channels)
        {
            equalizerNode = std::make_unique<EqualizerNode>();
            equalizerNode->channels = channels;
            equalizerNode->sampleRate = ma_engine_get_sample_rate(engine.get());

            ma_node_config nodeConfig = ma_node_config_init();
            nodeConfig.vtable = &equalizerVtable;
            nodeConfig.pInputChannels = &channels;
            nodeConfig.pOutputChannels = &channels;

            if (ma_node_init(ma_engine_get_node_graph(engine.get()), &nodeConfig, nullptr, &equalizerNode->base) != MA_SUCCESS)
            {
                equalizerNode.reset();
                return;
            }

            applyEqualizer();
            ma_node_attach_output_bus(&equalizerNode->base, 0, &limiter->base, 0);
            ma_node_attach_output_bus(musicGroup.get(), 0, &equalizerNode->base, 0);
        }

        void teardownGraph()
        {
            current.reset();
            fading.clear();
            voices.clear();
            ducked = false;

            if (voiceGroup)
            {
                ma_sound_group_uninit(voiceGroup.get());
                voiceGroup.reset();
            }

            if (musicGroup)
            {
                ma_sound_group_uninit(musicGroup.get());
                musicGroup.reset();
            }

            if (equalizerNode)
            {
                ma_node_uninit(&equalizerNode->base, nullptr);
                equalizerNode.reset();
            }

            if (limiter)
            {
                ma_node_uninit(&limiter->base, nullptr);
                limiter.reset();
            }
        }
    };

    LocalDJ::LocalDJ(LocalDJConfig config)
        : impl_(std::make_unique<Impl>(std::move(config)))
    {
        loadProfile();
    }

    LocalDJ::~LocalDJ()
    {
        shutdown();
    }

    bool LocalDJ::initialize()
    {
        Lock lock(impl_->mutex);

        if (impl_->initialized)
        {
            return true;
        }

        ma_engine_config engineConfig = ma_engine_config_init();
        engineConfig.noDevice = impl_->config.noDevice ? MA_TRUE : MA_FALSE;
        engineConfig.channels = impl_->config.channels;
        engineConfig.sampleRate = impl_->config.sampleRate;
        engineConfig.defaultVolumeSmoothTimeInPCMFrames = impl_->config.sampleRate / 100;
        engineConfig.resourceManagerResampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

        auto engine = std::make_unique<ma_engine>();
        const ma_result result = ma_engine_init(&engineConfig, engine.get());

        if (result != MA_SUCCESS)
        {
            impl_->setError(std::string("Could not open the audio output (") + ma_result_description(result) + ").");
            return false;
        }

        impl_->engine = std::move(engine);

        if (!impl_->setupGraph())
        {
            ma_engine_uninit(impl_->engine.get());
            impl_->engine.reset();
            impl_->setError("Could not set up the audio mixer.");
            return false;
        }

        ma_engine_set_volume(impl_->engine.get(), volumeGain(impl_->volume));
        impl_->initialized = true;
        impl_->lastError.clear();

        if (!impl_->config.noDevice)
        {
            impl_->running.store(true);
            impl_->monitor = std::thread([this] { impl_->monitorLoop(); });
            impl_->analyzer = std::thread([this] { impl_->analyzerLoop(); });
        }

        return true;
    }

    void LocalDJ::shutdown()
    {
        if (!impl_)
        {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(impl_->monitorMutex);
            std::lock_guard<std::mutex> analysisLock(impl_->analysisMutex);
            impl_->running.store(false);
        }

        impl_->wakeup.notify_all();
        impl_->analysisWake.notify_all();

        if (impl_->monitor.joinable())
        {
            impl_->monitor.join();
        }

        if (impl_->analyzer.joinable())
        {
            impl_->analyzer.join();
        }

        Lock lock(impl_->mutex);

        impl_->teardownGraph();

        if (impl_->engine)
        {
            ma_engine_uninit(impl_->engine.get());
            impl_->engine.reset();
        }

        impl_->initialized = false;
    }

    bool LocalDJ::isInitialized() const
    {
        Lock lock(impl_->mutex);
        return impl_->initialized;
    }

    std::size_t LocalDJ::scanFolder(const std::string& folder, bool recursive)
    {
        auto tracks = scanLocalFolder(folder, recursive);

        Lock lock(impl_->mutex);
        impl_->folder = folder;
        impl_->library = std::move(tracks);
        impl_->rebuildIndex();

        if (impl_->library.empty())
        {
            impl_->setError("No mp3, flac, wav or ogg files were found in " + folder + ".");
        }

        return impl_->library.size();
    }

    void LocalDJ::setLibrary(std::vector<SpotifyTrack> tracks)
    {
        Lock lock(impl_->mutex);
        impl_->library = std::move(tracks);
        impl_->rebuildIndex();
    }

    void LocalDJ::addTracks(const std::vector<SpotifyTrack>& tracks)
    {
        Lock lock(impl_->mutex);

        for (const auto& track : tracks)
        {
            if (impl_->index.count(track.uri) == 0)
            {
                impl_->library.push_back(track);
            }
        }

        impl_->rebuildIndex();
    }

    std::vector<SpotifyTrack> LocalDJ::getLibrary() const
    {
        Lock lock(impl_->mutex);
        return impl_->library;
    }

    std::size_t LocalDJ::librarySize() const
    {
        Lock lock(impl_->mutex);
        return impl_->library.size();
    }

    std::string LocalDJ::getFolder() const
    {
        Lock lock(impl_->mutex);
        return impl_->folder;
    }

    bool LocalDJ::play()
    {
        bool result = false;

        {
            Lock lock(impl_->mutex);

            if (!initialize())
            {
                return false;
            }

            if (impl_->current && impl_->paused)
            {
                impl_->current->apply(impl_->now());
                ma_sound_reset_stop_time(impl_->current->sound.get());
                ma_sound_set_fade_in_milliseconds(impl_->current->sound.get(), -1.0f, 1.0f, PAUSE_FADE_MS);
                ma_sound_start(impl_->current->sound.get());
                impl_->paused = false;
                return true;
            }

            if (impl_->current)
            {
                return true;
            }

            result = impl_->advance(Transition::Start);
        }

        impl_->dispatch();
        return result;
    }

    bool LocalDJ::pause()
    {
        Lock lock(impl_->mutex);

        if (!impl_->current)
        {
            impl_->setError("Nothing is playing.");
            return false;
        }

        if (!impl_->paused)
        {
            ma_sound_stop_with_fade_in_milliseconds(impl_->current->sound.get(), PAUSE_FADE_MS);
        }

        impl_->fading.clear();
        impl_->stopVoices();
        impl_->paused = true;
        return true;
    }

    bool LocalDJ::stop()
    {
        Lock lock(impl_->mutex);
        impl_->current.reset();
        impl_->fading.clear();
        impl_->stopVoices();
        impl_->paused = false;
        return true;
    }

    bool LocalDJ::next()
    {
        bool result = false;

        {
            Lock lock(impl_->mutex);

            if (!initialize())
            {
                return false;
            }

            result = impl_->advance(impl_->current ? Transition::Skip : Transition::Start);
        }

        impl_->dispatch();
        return result;
    }

    bool LocalDJ::previous()
    {
        bool result = false;

        {
            Lock lock(impl_->mutex);

            if (!initialize())
            {
                return false;
            }

            if (impl_->current && impl_->cursorMs(*impl_->current) > RESTART_THRESHOLD_MS)
            {
                return seek(0);
            }

            if (impl_->history.size() < 2)
            {
                return impl_->current ? seek(0) : false;
            }

            impl_->history.pop_back();
            const auto track = impl_->history.back();
            impl_->history.pop_back();

            result = impl_->advance(Transition::Direct, track);
        }

        impl_->dispatch();
        return result;
    }

    bool LocalDJ::playTrack(const std::string& uriOrId)
    {
        bool result = false;

        {
            Lock lock(impl_->mutex);

            if (!initialize())
            {
                return false;
            }

            const auto track = impl_->find(uriOrId);

            if (!track)
            {
                impl_->setError("This track is not in the local music library.");
                return false;
            }

            result = impl_->advance(impl_->current ? Transition::Direct : Transition::Start, track);
        }

        impl_->dispatch();
        return result;
    }

    bool LocalDJ::queueTrack(const std::string& uriOrId)
    {
        Lock lock(impl_->mutex);

        const auto track = impl_->find(uriOrId);

        if (!track)
        {
            impl_->setError("This track is not in the local music library.");
            return false;
        }

        impl_->queue.push_back(*track);
        impl_->ai.markQueued(*track);
        return true;
    }

    bool LocalDJ::seek(int positionMs)
    {
        Lock lock(impl_->mutex);

        if (!impl_->current)
        {
            impl_->setError("Nothing is playing.");
            return false;
        }

        const float seconds = static_cast<float>(std::max(0, positionMs)) / 1000.0f;
        impl_->current->transitionTried = false;

        if (ma_sound_seek_to_second(impl_->current->sound.get(), seconds) != MA_SUCCESS)
        {
            return false;
        }

        if (!impl_->paused)
        {
            ma_sound_set_fade_in_milliseconds(impl_->current->sound.get(), 0.0f, 1.0f, SEEK_FADE_MS);
        }

        return true;
    }

    bool LocalDJ::setVolume(int volume)
    {
        Lock lock(impl_->mutex);

        if (volume < 0 || volume > 100)
        {
            impl_->setError("Volume must be between 0 and 100.");
            return false;
        }

        impl_->volume = volume;

        if (impl_->engine)
        {
            ma_engine_set_volume(impl_->engine.get(), volumeGain(volume));
        }

        return true;
    }

    int LocalDJ::getVolume() const
    {
        Lock lock(impl_->mutex);
        return impl_->volume;
    }

    bool LocalDJ::setShuffle(bool enabled)
    {
        Lock lock(impl_->mutex);
        impl_->shuffle = enabled;
        impl_->planned.reset();
        return true;
    }

    bool LocalDJ::setRepeat(const std::string& mode)
    {
        Lock lock(impl_->mutex);

        if (mode != "off" && mode != "track" && mode != "context")
        {
            impl_->setError("Repeat mode must be off, track, or context.");
            return false;
        }

        impl_->repeat = mode;

        if (impl_->current)
        {
            ma_sound_set_looping(impl_->current->sound.get(), mode == "track" ? MA_TRUE : MA_FALSE);
        }

        return true;
    }

    void LocalDJ::setCrossfade(int milliseconds)
    {
        Lock lock(impl_->mutex);
        impl_->crossfadeMs = std::clamp(milliseconds, 0, 20000);
    }

    int LocalDJ::getCrossfade() const
    {
        Lock lock(impl_->mutex);
        return impl_->crossfadeMs;
    }

    void LocalDJ::setEqualizer(const Equalizer& equalizer)
    {
        Lock lock(impl_->mutex);
        impl_->equalizer = clampEqualizer(equalizer);
        impl_->applyEqualizer();
    }

    Equalizer LocalDJ::getEqualizer() const
    {
        Lock lock(impl_->mutex);
        return impl_->equalizer;
    }

    void LocalDJ::setAutoDJ(bool enabled)
    {
        Lock lock(impl_->mutex);

        if (impl_->autoDJ != enabled)
        {
            impl_->planned.reset();
        }

        impl_->autoDJ = enabled;
    }

    bool LocalDJ::isAutoDJEnabled() const
    {
        Lock lock(impl_->mutex);
        return impl_->autoDJ;
    }

    void LocalDJ::setFilter(const std::string& filter)
    {
        Lock lock(impl_->mutex);

        if (impl_->filter != filter)
        {
            impl_->planned.reset();
        }

        impl_->filter = filter;
    }

    std::string LocalDJ::getFilter() const
    {
        Lock lock(impl_->mutex);
        return impl_->filter;
    }

    std::vector<SpotifyTrack> LocalDJ::search(const std::string& query, int limit) const
    {
        Lock lock(impl_->mutex);
        std::vector<SpotifyTrack> results;

        for (const auto& track : impl_->library)
        {
            if (limit > 0 && static_cast<int>(results.size()) >= limit)
            {
                break;
            }

            if (matchesLocalFilter(track, query))
            {
                results.push_back(track);
            }
        }

        return results;
    }

    std::vector<SpotifyTrack> LocalDJ::recommend(const std::string& query, std::size_t count)
    {
        Lock lock(impl_->mutex);

        const auto previousFilter = impl_->filter;
        impl_->filter = query;
        auto pool = impl_->candidates();
        impl_->filter = previousFilter;

        const std::string currentId = impl_->current ? impl_->current->track.id : std::string();

        for (const auto& queued : impl_->queue)
        {
            pool.erase(std::remove_if(pool.begin(), pool.end(), [&queued](const SpotifyTrack& track)
            {
                return track.id == queued.id;
            }), pool.end());
        }

        return impl_->selectSmart(std::move(pool), count, currentId);
    }

    bool LocalDJ::queueRecommended(std::size_t count)
    {
        Lock lock(impl_->mutex);

        const auto selected = recommend(impl_->filter, count);

        if (selected.empty())
        {
            impl_->setError(impl_->library.empty()
                ? "No local music found. Choose a folder with mp3, flac, wav or ogg files."
                : "No new local tracks are available to queue.");
            return false;
        }

        for (const auto& track : selected)
        {
            impl_->queue.push_back(track);
            impl_->ai.markQueued(track);
        }

        return true;
    }

    std::vector<SpotifyTrack> LocalDJ::getQueue(std::size_t limit) const
    {
        Lock lock(impl_->mutex);
        std::vector<SpotifyTrack> tracks(impl_->queue.begin(), impl_->queue.end());

        if (tracks.size() > limit)
        {
            tracks.resize(limit);
        }

        for (auto& track : tracks)
        {
            impl_->decorate(track);
        }

        return tracks;
    }

    std::optional<SpotifyPlayback> LocalDJ::getPlayback() const
    {
        Lock lock(impl_->mutex);

        if (!impl_->current)
        {
            return std::nullopt;
        }

        SpotifyPlayback playback;
        playback.track = impl_->current->track;
        impl_->decorate(playback.track);
        playback.durationMs = impl_->current->lengthMs;
        playback.progressMs = std::clamp(impl_->cursorMs(*impl_->current), 0, std::max(0, playback.durationMs));
        playback.playing = !impl_->paused;
        playback.shuffle = impl_->shuffle;
        playback.repeatMode = impl_->repeat;
        playback.device.id = "local";
        playback.device.name = "BlitzDJ";
        playback.device.type = "Local";
        playback.device.active = true;
        playback.device.volume = impl_->volume;
        return playback;
    }

    bool LocalDJ::isPlaying() const
    {
        Lock lock(impl_->mutex);
        return impl_->current && !impl_->paused;
    }

    bool LocalDJ::hasTrack() const
    {
        Lock lock(impl_->mutex);
        return impl_->current.has_value();
    }

    std::vector<float> LocalDJ::renderOffline(int milliseconds)
    {
        std::vector<float> output;

        if (!impl_->config.noDevice || !isInitialized())
        {
            return output;
        }

        const ma_uint32 channels = std::max<ma_uint32>(1, impl_->config.channels);
        const ma_uint64 chunk = impl_->config.sampleRate / 100;
        std::vector<float> buffer(static_cast<std::size_t>(chunk * channels));

        ma_uint64 remaining = static_cast<ma_uint64>(std::max(0, milliseconds)) * impl_->config.sampleRate / 1000;
        output.reserve(static_cast<std::size_t>(remaining * channels));

        while (remaining > 0)
        {
            const ma_uint64 frames = std::min(chunk, remaining);

            {
                Lock lock(impl_->mutex);
                ma_uint64 read = 0;
                ma_engine_read_pcm_frames(impl_->engine.get(), buffer.data(), frames, &read);
                output.insert(output.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(frames * channels));
            }

            remaining -= frames;
            impl_->tick();
            impl_->dispatch();
        }

        return output;
    }

    std::optional<SpotifyTrack> LocalDJ::getUpNext()
    {
        Lock lock(impl_->mutex);
        return impl_->decorated(impl_->peekNext());
    }

    void LocalDJ::setTrackListener(TrackListener listener)
    {
        std::lock_guard<std::mutex> lock(impl_->listenerMutex);
        impl_->listener = std::move(listener);
    }

    bool LocalDJ::playVoice(const VoiceClip& clip)
    {
        const auto measured = clip.sampleRate > 0 ? analyzeSamples(clip.samples, clip.sampleRate) : TrackAnalysis{};
        Lock lock(impl_->mutex);

        if (clip.samples.empty() || clip.sampleRate <= 0)
        {
            impl_->setError("The DJ voice clip is empty.");
            return false;
        }

        if (!initialize())
        {
            return false;
        }

        auto voice = std::make_unique<VoiceDeck>();
        voice->samples = clip.samples;

        ma_audio_buffer_config bufferConfig = ma_audio_buffer_config_init(
            ma_format_f32,
            1,
            static_cast<ma_uint64>(voice->samples.size()),
            voice->samples.data(),
            nullptr
        );
        bufferConfig.sampleRate = static_cast<ma_uint32>(clip.sampleRate);

        if (ma_audio_buffer_init(&bufferConfig, &voice->buffer) != MA_SUCCESS)
        {
            impl_->setError("Could not prepare the DJ voice.");
            return false;
        }

        voice->bufferReady = true;
        voice->sound.reset(new ma_sound);

        if (ma_sound_init_from_data_source(impl_->engine.get(), &voice->buffer, MA_SOUND_FLAG_NO_SPATIALIZATION, impl_->voiceGroup.get(), voice->sound.get()) != MA_SUCCESS)
        {
            delete voice->sound.release();
            impl_->setError("Could not play the DJ voice.");
            return false;
        }

        ma_sound_set_volume(voice->sound.get(), impl_->voiceGain(measured));
        impl_->voices.clear();

        if (impl_->current && !impl_->paused)
        {
            ma_sound_group_set_fade_in_milliseconds(impl_->musicGroup.get(), -1.0f, std::clamp(impl_->config.duckLevel, 0.0f, 1.0f), DUCK_IN_MS);
            impl_->ducked = true;
        }

        ma_sound_start(voice->sound.get());
        impl_->voices.push_back(std::move(voice));
        impl_->wakeup.notify_all();
        return true;
    }

    bool LocalDJ::isVoicePlaying() const
    {
        Lock lock(impl_->mutex);
        return !impl_->voices.empty();
    }

    float LocalDJ::getMusicLevel() const
    {
        Lock lock(impl_->mutex);

        if (!impl_->musicGroup)
        {
            return 1.0f;
        }

        return ma_sound_group_get_current_fade_volume(impl_->musicGroup.get());
    }

    void LocalDJ::setNormalize(bool enabled)
    {
        Lock lock(impl_->mutex);
        impl_->normalize = enabled;
        impl_->refreshGains();
    }

    void LocalDJ::setTargetLoudness(double lufs)
    {
        Lock lock(impl_->mutex);
        impl_->targetLoudness = Impl::clampTarget(lufs);
        impl_->refreshGains();
    }

    double LocalDJ::getTargetLoudness() const
    {
        Lock lock(impl_->mutex);
        return impl_->targetLoudness;
    }

    float LocalDJ::getLimiterReduction() const
    {
        Lock lock(impl_->mutex);
        return impl_->limiter ? impl_->limiter->reduction.load(std::memory_order_relaxed) : 1.0f;
    }

    bool LocalDJ::isNormalizeEnabled() const
    {
        Lock lock(impl_->mutex);
        return impl_->normalize;
    }

    std::optional<TrackAnalysis> LocalDJ::getAnalysis(const std::string& trackId) const
    {
        Lock lock(impl_->mutex);
        const auto found = impl_->analyses.find(trackId);

        if (found == impl_->analyses.end())
        {
            return std::nullopt;
        }

        return found->second;
    }

    BlitzAI& LocalDJ::ai()
    {
        return impl_->ai;
    }

    bool LocalDJ::loadProfile()
    {
        if (impl_->config.profilePath.empty())
        {
            return false;
        }

        std::ifstream file(std::filesystem::u8path(impl_->config.profilePath), std::ios::binary);

        if (!file)
        {
            return false;
        }

        const Json profile = Json::parse(file, nullptr, false);

        if (!profile.is_object())
        {
            return false;
        }

        impl_->ai.importProfile(profile);
        return true;
    }

    bool LocalDJ::saveProfile()
    {
        Lock lock(impl_->mutex);
        return impl_->saveProfile();
    }

    std::string LocalDJ::getLastError() const
    {
        Lock lock(impl_->mutex);
        return impl_->lastError;
    }
}
