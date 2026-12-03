#include "LocalDJ.hpp"
#include "LocalLibrary.hpp"

#include "miniaudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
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
        constexpr int RESTART_THRESHOLD_MS = 3000;
        constexpr int MONITOR_INTERVAL_MS = 100;
        constexpr int MAX_LOAD_ATTEMPTS = 5;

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
            bool transitionTried = false;
        };

        enum class Transition
        {
            Start,
            Crossfade,
            End,
            Skip,
            Direct
        };

        std::string fileError(const std::string& path, ma_result result)
        {
            return "Could not open " + std::filesystem::u8path(path).filename().u8string() + " (" + ma_result_description(result) + ").";
        }
    }

    struct LocalDJ::Impl
    {
        LocalDJConfig config;

        BlitzAI ai;

        mutable std::recursive_mutex mutex;

        std::unique_ptr<ma_engine> engine;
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

        std::string sequenceAnchor;

        bool paused = false;
        bool shuffle = false;
        std::string repeat = "off";
        bool autoDJ = true;
        int volume = 100;
        int crossfadeMs = 6000;

        std::string lastError;

        std::mt19937 random{std::random_device{}()};

        std::thread monitor;
        std::atomic<bool> running{false};
        std::mutex monitorMutex;
        std::condition_variable wakeup;

        explicit Impl(LocalDJConfig value)
            : config(std::move(value))
        {
            autoDJ = config.autoDJ;
            volume = std::clamp(config.volume, 0, 100);
            crossfadeMs = std::max(0, config.crossfadeMs);
        }

        void setError(const std::string& message)
        {
            lastError = message;
        }

        void rebuildIndex()
        {
            index.clear();

            for (std::size_t i = 0; i < library.size(); ++i)
            {
                index[library[i].uri] = i;
                index[library[i].id] = i;
            }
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

        std::optional<Deck> load(const SpotifyTrack& track)
        {
            const auto path = localTrackPath(track.uri);

            SoundPtr sound(new ma_sound);
            const ma_uint32 flags = MA_SOUND_FLAG_NO_SPATIALIZATION |
                (config.noDevice ? MA_SOUND_FLAG_DECODE : MA_SOUND_FLAG_STREAM);

#ifdef _WIN32
            const auto widePath = std::filesystem::u8path(path).wstring();
            const ma_result result = ma_sound_init_from_file_w(engine.get(), widePath.c_str(), flags, nullptr, nullptr, sound.get());
#else
            const ma_result result = ma_sound_init_from_file(engine.get(), path.c_str(), flags, nullptr, nullptr, sound.get());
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
            const bool knownLength = track.durationMs > 0;

            if (!knownLength && ma_sound_get_length_in_seconds(deck.sound.get(), &seconds) == MA_SUCCESS && seconds > 0.0f)
            {
                deck.lengthMs = static_cast<int>(seconds * 1000.0f);
            }
            else
            {
                deck.lengthMs = track.durationMs;
            }

            deck.track.durationMs = deck.lengthMs;
            ma_sound_set_looping(deck.sound.get(), repeat == "track" ? MA_TRUE : MA_FALSE);
            return deck;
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
                    ai.recordSkip(deck.track);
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

                file << ai.exportProfile().dump();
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
                ma_sound_set_fade_in_milliseconds(deck.sound.get(), -1.0f, 0.0f, static_cast<ma_uint64>(fadeMs));
                fading.push_back(std::move(deck));
            }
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

            if (current)
            {
                learn(*current, transition);
                retire(std::move(*current), fadeMs);
                current.reset();
            }

            if (fadeMs > 0)
            {
                ma_sound_set_fade_in_milliseconds(next->sound.get(), 0.0f, 1.0f, static_cast<ma_uint64>(fadeMs));
            }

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
            return true;
        }

        void tick()
        {
            Lock lock(mutex);

            if (!initialized)
            {
                return;
            }

            fading.erase(std::remove_if(fading.begin(), fading.end(), [](const Deck& deck)
            {
                return !ma_sound_is_playing(deck.sound.get()) ||
                    ma_sound_at_end(deck.sound.get()) ||
                    ma_sound_get_current_fade_volume(deck.sound.get()) <= 0.001f;
            }), fading.end());

            if (!current || paused)
            {
                return;
            }

            if (repeat == "track")
            {
                return;
            }

            const int length = current->lengthMs;
            const int position = cursorMs(*current);

            if (!current->transitionTried && crossfadeMs > 0 && length > crossfadeMs * 2 && length - position <= crossfadeMs)
            {
                advance(Transition::Crossfade);
                return;
            }

            if (ma_sound_at_end(current->sound.get()) || !ma_sound_is_playing(current->sound.get()))
            {
                advance(Transition::End);
            }
        }

        void monitorLoop()
        {
            while (running.load())
            {
                tick();

                std::unique_lock<std::mutex> lock(monitorMutex);
                wakeup.wait_for(lock, std::chrono::milliseconds(MONITOR_INTERVAL_MS), [this]
                {
                    return !running.load();
                });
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

        auto engine = std::make_unique<ma_engine>();
        const ma_result result = ma_engine_init(&engineConfig, engine.get());

        if (result != MA_SUCCESS)
        {
            impl_->setError(std::string("Could not open the audio output (") + ma_result_description(result) + ").");
            return false;
        }

        impl_->engine = std::move(engine);
        ma_engine_set_volume(impl_->engine.get(), static_cast<float>(impl_->volume) / 100.0f);
        impl_->initialized = true;
        impl_->lastError.clear();

        if (!impl_->config.noDevice)
        {
            impl_->running.store(true);
            impl_->monitor = std::thread([this] { impl_->monitorLoop(); });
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
            impl_->running.store(false);
        }

        impl_->wakeup.notify_all();

        if (impl_->monitor.joinable())
        {
            impl_->monitor.join();
        }

        Lock lock(impl_->mutex);

        impl_->current.reset();
        impl_->fading.clear();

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
        Lock lock(impl_->mutex);

        if (!initialize())
        {
            return false;
        }

        if (impl_->current && impl_->paused)
        {
            ma_sound_start(impl_->current->sound.get());
            impl_->paused = false;
            return true;
        }

        if (impl_->current)
        {
            return true;
        }

        return impl_->advance(Transition::Start);
    }

    bool LocalDJ::pause()
    {
        Lock lock(impl_->mutex);

        if (!impl_->current)
        {
            impl_->setError("Nothing is playing.");
            return false;
        }

        ma_sound_stop(impl_->current->sound.get());
        impl_->fading.clear();
        impl_->paused = true;
        return true;
    }

    bool LocalDJ::stop()
    {
        Lock lock(impl_->mutex);
        impl_->current.reset();
        impl_->fading.clear();
        impl_->paused = false;
        return true;
    }

    bool LocalDJ::next()
    {
        Lock lock(impl_->mutex);

        if (!initialize())
        {
            return false;
        }

        return impl_->advance(impl_->current ? Transition::Skip : Transition::Start);
    }

    bool LocalDJ::previous()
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

        return impl_->advance(Transition::Direct, track);
    }

    bool LocalDJ::playTrack(const std::string& uriOrId)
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

        return impl_->advance(impl_->current ? Transition::Direct : Transition::Start, track);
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
        return ma_sound_seek_to_second(impl_->current->sound.get(), seconds) == MA_SUCCESS;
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
            ma_engine_set_volume(impl_->engine.get(), static_cast<float>(volume) / 100.0f);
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

    void LocalDJ::setAutoDJ(bool enabled)
    {
        Lock lock(impl_->mutex);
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

    void LocalDJ::renderOffline(int milliseconds)
    {
        Lock lock(impl_->mutex);

        if (!impl_->initialized || !impl_->config.noDevice)
        {
            return;
        }

        const ma_uint32 channels = std::max<ma_uint32>(1, impl_->config.channels);
        const ma_uint64 chunk = impl_->config.sampleRate / 100;
        std::vector<float> buffer(static_cast<std::size_t>(chunk * channels));

        ma_uint64 remaining = static_cast<ma_uint64>(std::max(0, milliseconds)) * impl_->config.sampleRate / 1000;

        while (remaining > 0)
        {
            const ma_uint64 frames = std::min(chunk, remaining);
            ma_engine_read_pcm_frames(impl_->engine.get(), buffer.data(), frames, nullptr);
            remaining -= frames;
            impl_->tick();
        }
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
