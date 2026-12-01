#include "BlitzDJ.hpp"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <random>

namespace blitzdj
{
    namespace
    {
        using Lock = std::lock_guard<std::mutex>;
    }

    BlitzDJ::BlitzDJ(const BlitzDJConfig& config)
        : config_(config),
          spotify_(config.clientId, config.redirectUri),
          random_(std::random_device{}())
    {
        BlitzAIConfig aiConfig;
        aiConfig.avoidExplicit = config.avoidExplicit;
        aiConfig.avoidRepeats = true;

        ai_.setConfig(aiConfig);

        autoDJEnabled_.store(config.autoDJ);
        spotify_.enableAutoDJ(config.autoDJ);
        spotify_.setSessionPath(config.sessionPath);
    }

    BlitzDJ::~BlitzDJ()
    {
        stop();
    }

    bool BlitzDJ::initialize()
    {
        if (!spotify_.initialize())
        {
            return false;
        }

        spotify_.loadSession();
        return true;
    }

    std::string BlitzDJ::getAuthorizationUrl()
    {
        return spotify_.generateAuthorizationUrl();
    }

    bool BlitzDJ::authenticate(const std::string& authorizationCode, const std::string& state)
    {
        return spotify_.authenticate(authorizationCode, state);
    }

    bool BlitzDJ::handleRedirect(const std::string& redirectUrl)
    {
        return spotify_.handleRedirect(redirectUrl);
    }

    bool BlitzDJ::isAuthenticated() const
    {
        return spotify_.isAuthenticated();
    }

    void BlitzDJ::logout()
    {
        stop();
        spotify_.logout();
        ai_.clearHistory();
        ai_.setSeedArtists({});
        seeded_.store(false);

        Lock lock(stateMutex_);
        lastQueuedTrackId_.clear();
        lastObservedTrackId_.clear();
        currentArtist_.clear();
        pools_.clear();
        nextAttemptAt_ = {};
    }

    bool BlitzDJ::start()
    {
        if (running_.load())
        {
            return true;
        }

        if (!spotify_.isAuthenticated())
        {
            setError("Spotify is not connected.");
            return false;
        }

        if (config_.autoPlay && !spotify_.play())
        {
            setError(spotify_.getLastError());
            return false;
        }

        seedFromAccount();

        if (autoDJEnabled_.load() && config_.initialQueueSize > 0)
        {
            queueRecommendedTracks(config_.initialQueueSize);
        }

        if (worker_.joinable())
        {
            worker_.join();
        }

        running_.store(true);

        try
        {
            worker_ = std::thread(&BlitzDJ::runLoop, this);
        }
        catch (...)
        {
            running_.store(false);
            setError("Could not start the AutoDJ worker.");
            return false;
        }

        return true;
    }

    void BlitzDJ::stop()
    {
        {
            std::lock_guard<std::mutex> lock(workerMutex_);
            running_.store(false);
        }

        wakeup_.notify_all();

        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id())
        {
            worker_.join();
        }
    }

    void BlitzDJ::runLoop()
    {
        while (running_.load())
        {
            update();

            const int requested = nextDelayMs_.load();
            const int interval = std::max(250, requested > 0 ? requested : config_.updateIntervalMs);

            std::unique_lock<std::mutex> lock(workerMutex_);
            wakeup_.wait_for(lock, std::chrono::milliseconds(interval), [this]
            {
                return !running_.load();
            });
        }
    }

    void BlitzDJ::update()
    {
        if (!autoDJEnabled_.load() || !spotify_.isAuthenticated())
        {
            nextDelayMs_.store(0);
            return;
        }

        if (spotify_.isRateLimited())
        {
            nextDelayMs_.store(std::max(config_.updateIntervalMs, config_.maxIdleIntervalMs));
            return;
        }

        if (!seeded_.load())
        {
            seedFromAccount();
        }

        updateAutoDJ();
    }

    void BlitzDJ::seedFromAccount()
    {
        if (seeded_.exchange(true) || !config_.useListeningHistory || !spotify_.isAuthenticated())
        {
            return;
        }

        const auto artists = spotify_.getTopArtistNames(20);

        if (!artists.empty())
        {
            ai_.setSeedArtists(artists);
        }

        const auto recent = spotify_.getRecentlyPlayed(30);

        for (auto it = recent.rbegin(); it != recent.rend(); ++it)
        {
            ai_.recordPlayed(*it);
        }
    }

    bool BlitzDJ::updateAutoDJ()
    {
        const int baseInterval = std::max(250, config_.updateIntervalMs);
        nextDelayMs_.store(baseInterval);

        const auto playback = spotify_.getPlayback();

        if (!playback)
        {
            return false;
        }

        observePlayback(*playback);

        if (!playback->playing || playback->track.id.empty())
        {
            return false;
        }

        const int remainingMs = std::max(0, playback->durationMs - playback->progressMs);

        if (remainingMs > config_.queueThresholdMs)
        {
            const int untilThreshold = remainingMs - config_.queueThresholdMs;
            const int maxInterval = std::max(baseInterval, config_.maxIdleIntervalMs);
            nextDelayMs_.store(std::clamp(untilThreshold, baseInterval, maxInterval));
            return true;
        }

        {
            Lock lock(stateMutex_);

            if (lastQueuedTrackId_ == playback->track.id)
            {
                return true;
            }

            if (std::chrono::steady_clock::now() < nextAttemptAt_)
            {
                return false;
            }
        }

        if (!queueNextRecommendedTrack())
        {
            Lock lock(stateMutex_);
            nextAttemptAt_ = std::chrono::steady_clock::now() +
                std::chrono::milliseconds(std::max(0, config_.failureBackoffMs));
            return false;
        }

        Lock lock(stateMutex_);
        lastQueuedTrackId_ = playback->track.id;
        nextAttemptAt_ = {};
        return true;
    }

    void BlitzDJ::observePlayback(const SpotifyPlayback& playback)
    {
        if (playback.track.id.empty())
        {
            return;
        }

        {
            Lock lock(stateMutex_);

            if (lastObservedTrackId_ == playback.track.id)
            {
                return;
            }

            lastObservedTrackId_ = playback.track.id;
            lastQueuedTrackId_.clear();
            nextAttemptAt_ = {};

            if (!playback.track.artists.empty())
            {
                currentArtist_ = playback.track.artists.front();
            }
            else
            {
                currentArtist_ = playback.track.artist.substr(0, playback.track.artist.find(", "));
            }
        }

        ai_.recordPlayed(playback.track);
    }

    std::vector<SpotifyTrack> BlitzDJ::fetchCandidates(const std::string& query, int limit)
    {
        std::vector<SpotifyTrack> candidates;

        if (query.empty())
        {
            return candidates;
        }

        const int pageSize = BlitzSpotify::SEARCH_PAGE_LIMIT;
        const int pages = std::clamp((limit + pageSize - 1) / pageSize, 1, 5);
        const int range = std::clamp(config_.searchOffsetRange, 0, BlitzSpotify::SEARCH_MAX_OFFSET - pages * pageSize);

        int offset = 0;

        if (range > 0)
        {
            Lock lock(stateMutex_);
            std::uniform_int_distribution<int> distribution(0, range / pageSize);
            offset = distribution(random_) * pageSize;
        }

        for (int page = 0; page < pages; ++page)
        {
            auto tracks = spotify_.searchTracks(query, pageSize, offset + page * pageSize);

            if (tracks.empty())
            {
                break;
            }

            candidates.insert(candidates.end(), tracks.begin(), tracks.end());

            if (static_cast<int>(tracks.size()) < pageSize)
            {
                break;
            }
        }

        if (candidates.empty() && offset > 0)
        {
            for (int page = 0; page < pages; ++page)
            {
                auto tracks = spotify_.searchTracks(query, pageSize, page * pageSize);

                if (tracks.empty())
                {
                    break;
                }

                candidates.insert(candidates.end(), tracks.begin(), tracks.end());
            }
        }

        return candidates;
    }

    std::string BlitzDJ::artistQuery(const std::string& artist)
    {
        std::string name;

        for (char c : artist)
        {
            if (c != '"')
            {
                name.push_back(c);
            }
        }

        return "artist:\"" + name + "\"";
    }

    std::string BlitzDJ::pickQuery()
    {
        const auto favorites = ai_.getFavoriteArtists();
        const auto seeds = ai_.getSeedArtists();

        Lock lock(stateMutex_);

        const std::string base = config_.searchQuery;
        const std::string current = config_.followCurrentArtist ? currentArtist_ : std::string();

        if (current.empty() && favorites.empty() && seeds.empty())
        {
            return base;
        }

        std::bernoulli_distribution useArtist(std::clamp(config_.artistMix, 0.0, 1.0));

        if (!useArtist(random_))
        {
            return base;
        }

        std::vector<std::pair<double, const std::vector<std::string>*>> sources;
        const std::vector<std::string> currentList = current.empty() ? std::vector<std::string>() : std::vector<std::string>{current};

        if (!currentList.empty())
        {
            sources.emplace_back(0.6, &currentList);
        }

        if (!favorites.empty())
        {
            sources.emplace_back(0.25, &favorites);
        }

        if (!seeds.empty())
        {
            sources.emplace_back(0.15, &seeds);
        }

        std::vector<double> weights;

        for (const auto& source : sources)
        {
            weights.push_back(source.first);
        }

        std::discrete_distribution<std::size_t> pickSource(weights.begin(), weights.end());
        const auto& list = *sources[pickSource(random_)].second;

        std::uniform_int_distribution<std::size_t> pickArtist(0, list.size() - 1);
        return artistQuery(list[pickArtist(random_)]);
    }

    std::vector<SpotifyTrack> BlitzDJ::candidatesFor(const std::string& query, int limit, bool fresh, bool& fetched)
    {
        const auto now = std::chrono::steady_clock::now();
        fetched = false;

        if (!fresh)
        {
            Lock lock(stateMutex_);
            const auto found = pools_.find(query);

            if (found != pools_.end() && now < found->second.expiresAt && !found->second.tracks.empty())
            {
                return found->second.tracks;
            }
        }

        auto tracks = fetchCandidates(query, limit);
        fetched = true;

        Lock lock(stateMutex_);

        for (auto it = pools_.begin(); it != pools_.end();)
        {
            it = now >= it->second.expiresAt ? pools_.erase(it) : std::next(it);
        }

        if (pools_.size() >= 16)
        {
            pools_.clear();
        }

        if (!tracks.empty())
        {
            auto& pool = pools_[query];
            pool.tracks = tracks;
            pool.expiresAt = now + std::chrono::milliseconds(std::max(0, config_.candidateCacheMs));
        }

        return tracks;
    }

    void BlitzDJ::syncSpotifyQueue()
    {
        for (const auto& track : spotify_.getQueueTracks())
        {
            ai_.markQueued(track);
        }
    }

    std::vector<SpotifyTrack> BlitzDJ::selectFromQueries(std::size_t count, int limit)
    {
        syncSpotifyQueue();

        const auto base = getSearchQuery();
        const auto first = pickQuery();

        std::vector<std::string> queries{first};

        if (first != base)
        {
            queries.push_back(base);
        }

        for (const auto& query : queries)
        {
            bool fetched = false;
            auto selected = ai_.selectTracks(candidatesFor(query, limit, false, fetched), count);

            if (selected.empty() && !fetched)
            {
                selected = ai_.selectTracks(candidatesFor(query, limit, true, fetched), count);
            }

            if (!selected.empty())
            {
                return selected;
            }

            if (spotify_.isRateLimited())
            {
                break;
            }
        }

        return {};
    }

    bool BlitzDJ::queueNextRecommendedTrack()
    {
        const auto selected = selectFromQueries(1, config_.searchLimit);

        if (selected.empty())
        {
            const auto spotifyError = spotify_.getLastError();
            setError(spotifyError.empty() ? "No new tracks were found for the AutoDJ search." : spotifyError);
            return false;
        }

        if (!spotify_.queueAutomaticTrack(selected.front()))
        {
            setError(spotify_.getLastError());
            return false;
        }

        ai_.markQueued(selected.front());
        return true;
    }

    bool BlitzDJ::queueRecommendedTracks(std::size_t count)
    {
        if (!spotify_.isAuthenticated() || count == 0)
        {
            setError("Spotify is not connected.");
            return false;
        }

        const int limit = std::max(config_.searchLimit, static_cast<int>(count) * 3);
        const auto selected = selectFromQueries(count, limit);

        if (selected.empty())
        {
            setError("No new tracks are available to queue.");
            return false;
        }

        for (const auto& track : selected)
        {
            if (!spotify_.addToQueue(track.uri))
            {
                setError(spotify_.getLastError());
                return false;
            }

            ai_.markQueued(track);
        }

        return true;
    }

    bool BlitzDJ::play()
    {
        return spotify_.play();
    }

    bool BlitzDJ::pause()
    {
        return spotify_.pause();
    }

    bool BlitzDJ::resume()
    {
        return spotify_.resume();
    }

    bool BlitzDJ::skip()
    {
        return spotify_.nextTrack();
    }

    bool BlitzDJ::previous()
    {
        return spotify_.previousTrack();
    }

    bool BlitzDJ::playTrack(const std::string& trackUri)
    {
        {
            Lock lock(stateMutex_);
            lastQueuedTrackId_.clear();
        }

        return spotify_.playTrack(trackUri);
    }

    bool BlitzDJ::searchAndPlay(const std::string& query)
    {
        const auto selected = ai_.selectTracks(fetchCandidates(query, BlitzSpotify::SEARCH_PAGE_LIMIT * 2), 1);

        if (selected.empty())
        {
            setError("No tracks were found.");
            return false;
        }

        return playTrack(selected.front().uri);
    }

    bool BlitzDJ::queueTrack(const std::string& trackUri)
    {
        return spotify_.addToQueue(trackUri);
    }

    void BlitzDJ::setSearchQuery(const std::string& query)
    {
        if (query.empty())
        {
            return;
        }

        Lock lock(stateMutex_);
        config_.searchQuery = query;
        lastQueuedTrackId_.clear();
        nextAttemptAt_ = {};
    }

    std::string BlitzDJ::getSearchQuery() const
    {
        Lock lock(stateMutex_);
        return config_.searchQuery;
    }

    void BlitzDJ::setAutoDJ(bool enabled)
    {
        autoDJEnabled_.store(enabled);
        spotify_.enableAutoDJ(enabled);
    }

    bool BlitzDJ::isAutoDJEnabled() const
    {
        return autoDJEnabled_.load();
    }

    bool BlitzDJ::isRunning() const
    {
        return running_.load();
    }

    std::vector<SpotifyTrack> BlitzDJ::search(const std::string& query, int limit)
    {
        return spotify_.searchTracks(query, limit);
    }

    std::vector<SpotifyTrack> BlitzDJ::recommend(const std::string& query, std::size_t count)
    {
        const int limit = std::max(config_.searchLimit, static_cast<int>(count) * 3);
        bool fetched = false;
        return ai_.selectTracks(candidatesFor(query, limit, false, fetched), count);
    }

    std::optional<SpotifyPlayback> BlitzDJ::getPlayback()
    {
        return spotify_.getPlayback();
    }

    std::string BlitzDJ::getLastError() const
    {
        const auto spotifyError = spotify_.getLastError();

        if (!spotifyError.empty())
        {
            return spotifyError;
        }

        Lock lock(stateMutex_);
        return lastError_;
    }

    void BlitzDJ::setError(const std::string& message)
    {
        Lock lock(stateMutex_);
        lastError_ = message;
    }

    BlitzSpotify& BlitzDJ::spotify()
    {
        return spotify_;
    }

    BlitzAI& BlitzDJ::ai()
    {
        return ai_;
    }

    BlitzDJConfig BlitzDJ::getConfig() const
    {
        Lock lock(stateMutex_);
        return config_;
    }
}
