#include "BlitzDJ.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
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

        LocalDJConfig localConfig = config.local;
        localConfig.autoDJ = false;

        if (!config.sessionPath.empty())
        {
            const std::filesystem::path session(config.sessionPath);
            profilePath_ = std::filesystem::path(session).replace_extension(".profile.json").string();

            if (localConfig.profilePath.empty())
            {
                localConfig.profilePath = (session.parent_path() / (session.stem().string() + ".local-profile.json")).string();
            }
        }

        std::string dataPath = config.dataPath;

        if (dataPath.empty())
        {
            dataPath = config.sessionPath.empty()
                ? (std::filesystem::temp_directory_path() / "BlitzDJ").string()
                : std::filesystem::path(config.sessionPath).parent_path().string();
        }

        if (localConfig.artworkPath.empty())
        {
            localConfig.artworkPath = dataPath + "/art";
        }

        local_ = std::make_unique<LocalDJ>(localConfig);

        voice_ = std::make_unique<VoiceEngine>(dataPath);
        voice_->setLanguage(config.announcementLanguage);

        announcer_ = std::make_unique<Announcer>(*voice_);
        announcer_->setLanguage(config.announcementLanguage);
        announcer_->setFrequency(config.announcementFrequency);

        if (config.announcements)
        {
            announcer_->setEnabled(true);
        }

        local_->setTrackListener([this](const SpotifyTrack& track, const std::optional<SpotifyTrack>& upNext)
        {
            onLocalTrack(track, upNext);
        });
    }

    BlitzDJ::~BlitzDJ()
    {
        stop();
        local_->setTrackListener(nullptr);
        local_->shutdown();
        announcer_.reset();
        restoreSpotifyVolume(true);
    }

    bool BlitzDJ::initialize()
    {
        if (!spotify_.initialize())
        {
            return false;
        }

        spotify_.loadSession();
        loadProfile();
        initialized_ = true;
        return true;
    }

    bool BlitzDJ::loadProfile()
    {
        if (profilePath_.empty())
        {
            return false;
        }

        std::ifstream file(profilePath_, std::ios::binary);

        if (!file)
        {
            return false;
        }

        const Json profile = Json::parse(file, nullptr, false);

        if (!profile.is_object())
        {
            return false;
        }

        ai_.importProfile(profile);
        return true;
    }

    bool BlitzDJ::saveProfile()
    {
        if (profilePath_.empty())
        {
            return false;
        }

        Lock lock(profileMutex_);

        std::error_code error;
        const std::filesystem::path path(profilePath_);

        if (path.has_parent_path())
        {
            std::filesystem::create_directories(path.parent_path(), error);
        }

        const auto temporary = profilePath_ + ".tmp";

        {
            std::ofstream file(temporary, std::ios::binary | std::ios::trunc);

            if (!file)
            {
                return false;
            }

            file << ai_.exportProfile().dump(-1, ' ', false, Json::error_handler_t::replace);
        }

        std::filesystem::rename(temporary, path, error);

        if (error)
        {
            std::filesystem::remove(path, error);
            std::filesystem::rename(temporary, path, error);
        }

        return !error;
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

    std::optional<std::string> BlitzDJ::completeLogin(const std::string& redirectUrl)
    {
        if (!spotify_.matchesPendingLogin(redirectUrl))
        {
            return std::nullopt;
        }

        return spotify_.handleRedirect(redirectUrl) ? std::string() : spotify_.getLastError();
    }

    bool BlitzDJ::isAuthenticated() const
    {
        return spotify_.isAuthenticated();
    }

    void BlitzDJ::logout()
    {
        stop();
        spotify_.logout();
        spotify_.enableAutoDJ(autoDJEnabled_.load());
        ai_.clearHistory();
        ai_.setSeedArtists({});
        seeded_.store(false);

        Lock lock(stateMutex_);
        lastQueuedTrackId_.clear();
        lastObservedTrackId_.clear();
        currentArtist_.clear();
        pools_.clear();
        nextAttemptAt_ = {};
        nextPick_.reset();
        nextPickFor_.clear();
        lastPlayback_.reset();
    }

    bool BlitzDJ::start()
    {
        if (isLocal())
        {
            local_->setAutoDJ(true);

            if (local_->hasTrack() || local_->play())
            {
                return true;
            }

            setError(local_->getLastError());
            return false;
        }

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

        {
            Lock lock(stateMutex_);
            lastPlayback_.reset();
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
        if (isLocal())
        {
            local_->setAutoDJ(false);
        }

        {
            std::lock_guard<std::mutex> lock(workerMutex_);
            running_.store(false);
        }

        wakeup_.notify_all();

        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id())
        {
            worker_.join();
        }

        restoreSpotifyVolume(true);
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
        restoreSpotifyVolume(false);

        if (isLocal() || !autoDJEnabled_.load() || !spotify_.isAuthenticated())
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

        Lock lock(stateMutex_);

        if (duckRestoreVolume_ >= 0)
        {
            const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(duckRestoreAt_ - std::chrono::steady_clock::now()).count();
            nextDelayMs_.store(std::clamp(static_cast<int>(wait), 100, std::max(100, nextDelayMs_.load())));
        }
    }

    void BlitzDJ::seedFromAccount()
    {
        if (!config_.useListeningHistory || !spotify_.isAuthenticated())
        {
            return;
        }

        {
            Lock lock(stateMutex_);

            if (std::chrono::steady_clock::now() < seedRetryAt_)
            {
                return;
            }
        }

        if (seeded_.exchange(true))
        {
            return;
        }

        auto topArtists = std::async(std::launch::async, [this]
        {
            return spotify_.getTopArtistNames(20);
        });

        const auto recent = spotify_.getRecentlyPlayed(30);
        const auto artists = topArtists.get();

        if (!artists.empty())
        {
            ai_.setSeedArtists(artists);
        }

        for (auto it = recent.rbegin(); it != recent.rend(); ++it)
        {
            ai_.recordPlayed(*it);
        }

        if (artists.empty() && recent.empty() && !spotify_.getLastError().empty())
        {
            Lock lock(stateMutex_);
            seedRetryAt_ = std::chrono::steady_clock::now() + std::chrono::minutes(1);
            seeded_.store(false);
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

        bool ranOut = false;

        {
            Lock lock(stateMutex_);

            if (lastPlayback_ && lastPlayback_->playing && !playback->playing && playback->progressMs == 0 &&
                !playback->track.id.empty() && lastPlayback_->track.id == playback->track.id &&
                lastQueuedTrackId_ != playback->track.id)
            {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - lastPlaybackAt_).count();

                ranOut = lastPlayback_->progressMs + elapsed >= lastPlayback_->durationMs - config_.queueThresholdMs;
            }
        }

        observePlayback(*playback);

        if (ranOut)
        {
            return playNextRecommendedTrack();
        }

        if (!playback->playing || playback->track.id.empty())
        {
            return false;
        }

        const int remainingMs = std::max(0, playback->durationMs - playback->progressMs);

        if (remainingMs > config_.queueThresholdMs)
        {
            prepareNextPick(playback->track.id);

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

    bool BlitzDJ::playNextRecommendedTrack()
    {
        std::optional<SpotifyTrack> next;

        {
            Lock lock(stateMutex_);
            next = std::move(nextPick_);
            nextPick_.reset();
            nextPickFor_.clear();
        }

        if (!next || ai_.scoreTrack(*next) <= -std::numeric_limits<double>::infinity())
        {
            const auto selected = selectFromQueries(1, config_.searchLimit);

            if (selected.empty())
            {
                return false;
            }

            next = selected.front();
        }

        if (!spotify_.playTrack(next->uri))
        {
            setError(spotify_.getLastError());
            return false;
        }

        ai_.markQueued(*next);
        return true;
    }

    void BlitzDJ::prepareNextPick(const std::string& trackId)
    {
        {
            Lock lock(stateMutex_);

            if (nextPickFor_ == trackId || std::chrono::steady_clock::now() < nextAttemptAt_)
            {
                return;
            }

            nextPickFor_ = trackId;
            nextPick_.reset();
        }

        auto selected = selectFromQueries(1, config_.searchLimit);

        std::optional<SpotifyTrack> prepared;

        {
            Lock lock(stateMutex_);

            if (nextPickFor_ == trackId && !selected.empty())
            {
                nextPick_ = std::move(selected.front());
                prepared = nextPick_;
            }
        }

        if (prepared && announcer_->isEnabled())
        {
            announcer_->prepare(*prepared);
        }
    }

    std::optional<SpotifyTrack> BlitzDJ::getUpNext() const
    {
        Lock lock(stateMutex_);
        return nextPick_;
    }

    void BlitzDJ::learnFromTransition(const SpotifyPlayback& previous, std::chrono::milliseconds elapsed)
    {
        const int duration = previous.durationMs;

        if (previous.track.id.empty() || duration <= 0)
        {
            return;
        }

        const long long played = previous.progressMs +
            (previous.playing ? static_cast<long long>(elapsed.count()) : 0LL);

        const bool completed = played >= duration - 45000 ||
            static_cast<double>(played) >= duration * 0.85;

        if (completed)
        {
            ai_.recordCompleted(previous.track);
        }
        else if (static_cast<double>(played) < duration * 0.5)
        {
            ai_.recordSkip(previous.track, static_cast<double>(played) / duration);
        }
        else
        {
            return;
        }

        saveProfile();
    }

    void BlitzDJ::observePlayback(const SpotifyPlayback& playback)
    {
        if (playback.track.id.empty())
        {
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        std::optional<SpotifyPlayback> previous;
        std::chrono::milliseconds elapsed{0};

        {
            Lock lock(stateMutex_);

            const bool changed = lastObservedTrackId_ != playback.track.id;

            if (changed && lastPlayback_)
            {
                elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastPlaybackAt_);

                if (elapsed.count() <= std::max(60000, config_.maxIdleIntervalMs * 3))
                {
                    previous = lastPlayback_;
                }
            }

            lastPlayback_ = playback;
            lastPlaybackAt_ = now;

            if (!changed)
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

        if (previous)
        {
            learnFromTransition(*previous, elapsed);
        }

        ai_.recordPlayed(playback.track);

        if (announcer_->isEnabled() && !isLocal())
        {
            if (auto clip = announcer_->take(playback.track.id))
            {
                playSpotifyVoice(*clip, playback);
            }
        }
    }

    void BlitzDJ::onLocalTrack(const SpotifyTrack& track, const std::optional<SpotifyTrack>& upNext)
    {
        if (!announcer_->isEnabled() || !isLocal())
        {
            return;
        }

        if (auto clip = announcer_->take(track.id))
        {
            local_->playVoice(*clip);
        }
        else if (!announcer_->hasDecided(track.id))
        {
            const auto id = track.id;

            announcer_->announceNow(track, [this, id](const VoiceClip& clip)
            {
                const auto playback = local_->getPlayback();

                if (playback && playback->playing && playback->track.id == id && playback->progressMs < 30000 && isLocal())
                {
                    local_->playVoice(clip);
                }
            });
        }

        if (upNext)
        {
            announcer_->prepare(*upNext);
        }
    }

    void BlitzDJ::playSpotifyVoice(const VoiceClip& clip, const SpotifyPlayback& playback)
    {
        if (!local_->playVoice(clip))
        {
            return;
        }

        const int volume = playback.device.volume;

        if (volume <= 0)
        {
            return;
        }

        const int ducked = std::max(5, volume * std::clamp(config_.duckPercent, 0, 100) / 100);

        if (ducked >= volume || !spotify_.setVolume(ducked))
        {
            return;
        }

        Lock lock(stateMutex_);

        if (duckRestoreVolume_ < 0)
        {
            duckRestoreVolume_ = volume;
        }

        duckRestoreAt_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(clip.durationMs() + 400);
        nextDelayMs_.store(std::max(250, clip.durationMs() + 450));
    }

    void BlitzDJ::restoreSpotifyVolume(bool force)
    {
        int volume = -1;

        {
            Lock lock(stateMutex_);

            if (duckRestoreVolume_ < 0 || (!force && std::chrono::steady_clock::now() < duckRestoreAt_))
            {
                return;
            }

            volume = duckRestoreVolume_;
            duckRestoreVolume_ = -1;
        }

        spotify_.setVolume(volume);
    }

    void BlitzDJ::setAnnouncements(bool enabled)
    {
        announcer_->setEnabled(enabled);

        if (enabled)
        {
            announcer_->resetSession();
        }
    }

    bool BlitzDJ::announcementsEnabled() const
    {
        return announcer_->isEnabled();
    }

    void BlitzDJ::setAnnouncementFrequency(int everyTracks)
    {
        announcer_->setFrequency(everyTracks);
    }

    int BlitzDJ::getAnnouncementFrequency() const
    {
        return announcer_->getFrequency();
    }

    void BlitzDJ::setAnnouncementLanguage(const std::string& language)
    {
        announcer_->setLanguage(language);
    }

    std::string BlitzDJ::getAnnouncementLanguage() const
    {
        return announcer_->getLanguage();
    }

    VoiceState BlitzDJ::getVoiceState() const
    {
        return voice_->getState();
    }

    std::string BlitzDJ::getVoiceError() const
    {
        return voice_->getError();
    }

    bool BlitzDJ::previewVoice()
    {
        if (!VoiceEngine::runtimeAvailable())
        {
            setError(voice_->getError());
            return false;
        }

        if (!local_->initialize())
        {
            setError(local_->getLastError());
            return false;
        }

        announcer_->preview([this](const VoiceClip& clip)
        {
            local_->playVoice(clip);
        });

        return true;
    }

    VoiceEngine& BlitzDJ::voice()
    {
        return *voice_;
    }

    Announcer& BlitzDJ::announcer()
    {
        return *announcer_;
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

        auto fetchPages = [&](int start)
        {
            std::vector<std::future<std::vector<SpotifyTrack>>> requests;
            requests.reserve(static_cast<std::size_t>(pages));

            for (int page = 0; page < pages; ++page)
            {
                const int pageOffset = start + page * pageSize;

                requests.push_back(std::async(std::launch::async, [this, &query, pageSize, pageOffset]
                {
                    return spotify_.searchTracks(query, pageSize, pageOffset);
                }));
            }

            std::vector<SpotifyTrack> tracks;

            for (auto& request : requests)
            {
                auto page = request.get();
                tracks.insert(tracks.end(), page.begin(), page.end());
            }

            return tracks;
        };

        candidates = fetchPages(offset);

        if (candidates.empty() && offset > 0 && !spotify_.isRateLimited())
        {
            candidates = fetchPages(0);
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

        std::string playing;

        {
            Lock lock(stateMutex_);
            playing = currentArtist_;
        }

        const auto followUps = ai_.getFollowUpArtists(playing);

        Lock lock(stateMutex_);

        const std::string base = config_.searchQuery;
        const std::string current = config_.followCurrentArtist ? currentArtist_ : std::string();

        if (current.empty() && followUps.empty() && favorites.empty() && seeds.empty())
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

        if (!followUps.empty())
        {
            sources.emplace_back(0.3, &followUps);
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
        auto queueSync = std::async(std::launch::async, [this]
        {
            return spotify_.getQueueTracks();
        });

        bool queueSynced = false;

        auto waitForQueue = [&]
        {
            if (queueSynced)
            {
                return;
            }

            queueSynced = true;

            for (const auto& track : queueSync.get())
            {
                ai_.markQueued(track);
            }
        };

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
            const auto candidates = candidatesFor(query, limit, false, fetched);

            waitForQueue();

            auto selected = ai_.selectTracks(candidates, count);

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

        waitForQueue();
        return {};
    }

    bool BlitzDJ::queueNextRecommendedTrack()
    {
        std::optional<SpotifyTrack> prepared;

        {
            Lock lock(stateMutex_);
            prepared = std::move(nextPick_);
            nextPick_.reset();
        }

        if (prepared && ai_.scoreTrack(*prepared) > -std::numeric_limits<double>::infinity())
        {
            if (spotify_.queueAutomaticTrack(*prepared))
            {
                ai_.markQueued(*prepared);
                return true;
            }

            if (spotify_.isRateLimited())
            {
                setError(spotify_.getLastError());
                return false;
            }
        }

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
        if (isLocal())
        {
            return local_->queueRecommended(std::max<std::size_t>(1, count));
        }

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
        return isLocal() ? local_->play() : spotify_.play();
    }

    bool BlitzDJ::pause()
    {
        return isLocal() ? local_->pause() : spotify_.pause();
    }

    bool BlitzDJ::resume()
    {
        return isLocal() ? local_->play() : spotify_.resume();
    }

    bool BlitzDJ::skip()
    {
        return isLocal() ? local_->next() : spotify_.nextTrack();
    }

    bool BlitzDJ::previous()
    {
        return isLocal() ? local_->previous() : spotify_.previousTrack();
    }

    bool BlitzDJ::playTrack(const std::string& trackUri)
    {
        if (isLocal())
        {
            return local_->playTrack(trackUri);
        }

        {
            Lock lock(stateMutex_);
            lastQueuedTrackId_.clear();
        }

        return spotify_.playTrack(trackUri);
    }

    bool BlitzDJ::searchAndPlay(const std::string& query)
    {
        if (isLocal())
        {
            const auto found = local_->recommend(query, 1);

            if (found.empty())
            {
                setError("No tracks were found.");
                return false;
            }

            return local_->playTrack(found.front().uri);
        }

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
        return isLocal() ? local_->queueTrack(trackUri) : spotify_.addToQueue(trackUri);
    }

    void BlitzDJ::setSearchQuery(const std::string& query)
    {
        if (query.empty())
        {
            return;
        }

        local_->setFilter(query);

        Lock lock(stateMutex_);
        config_.searchQuery = query;
        lastQueuedTrackId_.clear();
        nextAttemptAt_ = {};
        nextPick_.reset();
        nextPickFor_.clear();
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
        return isLocal() ? local_->isAutoDJEnabled() : running_.load();
    }

    std::vector<SpotifyTrack> BlitzDJ::search(const std::string& query, int limit)
    {
        return isLocal() ? local_->search(query, limit) : spotify_.searchTracks(query, limit);
    }

    std::vector<SpotifyTrack> BlitzDJ::recommend(const std::string& query, std::size_t count)
    {
        if (isLocal())
        {
            return local_->recommend(query, count);
        }

        const int limit = std::max(config_.searchLimit, static_cast<int>(count) * 3);
        bool fetched = false;
        return ai_.selectTracks(candidatesFor(query, limit, false, fetched), count);
    }

    std::optional<SpotifyPlayback> BlitzDJ::getPlayback()
    {
        return isLocal() ? local_->getPlayback() : spotify_.getPlayback();
    }

    void BlitzDJ::setSource(PlaybackSource source)
    {
        const auto previous = getSource();

        if (previous == source)
        {
            return;
        }

        if (source == PlaybackSource::Local)
        {
            const bool wasRunning = running_.load();
            stop();
            source_.store(static_cast<int>(source));
            local_->setFilter(getSearchQuery());

            if (wasRunning)
            {
                local_->setAutoDJ(true);
            }

            return;
        }

        const bool localAutoDJ = local_->isAutoDJEnabled();

        if (local_->isPlaying())
        {
            local_->pause();
        }

        local_->setAutoDJ(false);
        source_.store(static_cast<int>(source));

        if (localAutoDJ && spotify_.isAuthenticated())
        {
            start();
        }
    }

    PlaybackSource BlitzDJ::getSource() const
    {
        return static_cast<PlaybackSource>(source_.load());
    }

    bool BlitzDJ::isLocal() const
    {
        return getSource() == PlaybackSource::Local;
    }

    bool BlitzDJ::isReady() const
    {
        return isLocal() || spotify_.isAuthenticated();
    }

    LocalDJ& BlitzDJ::local()
    {
        return *local_;
    }

    bool BlitzDJ::setVolume(int volume)
    {
        return isLocal() ? local_->setVolume(volume) : spotify_.setVolume(volume);
    }

    bool BlitzDJ::seek(int positionMs)
    {
        return isLocal() ? local_->seek(positionMs) : spotify_.seek(positionMs);
    }

    bool BlitzDJ::setShuffle(bool enabled)
    {
        return isLocal() ? local_->setShuffle(enabled) : spotify_.setShuffle(enabled);
    }

    bool BlitzDJ::setRepeat(const std::string& mode)
    {
        return isLocal() ? local_->setRepeat(mode) : spotify_.setRepeat(mode);
    }

    std::vector<SpotifyTrack> BlitzDJ::getQueue(std::size_t limit)
    {
        if (isLocal())
        {
            return local_->getQueue(limit);
        }

        auto tracks = spotify_.getQueueTracks();

        if (tracks.size() > limit)
        {
            tracks.resize(limit);
        }

        return tracks;
    }

    std::vector<SpotifyDevice> BlitzDJ::getDevices()
    {
        if (!isLocal())
        {
            return spotify_.getDevices();
        }

        SpotifyDevice device;
        device.id = "local";
        device.name = "BlitzDJ";
        device.type = "Local";
        device.active = true;
        device.volume = local_->getVolume();
        return {device};
    }

    std::string BlitzDJ::getLastError() const
    {
        if (isLocal())
        {
            const auto localError = local_->getLastError();

            if (!localError.empty())
            {
                return localError;
            }

            Lock lock(stateMutex_);
            return lastError_;
        }

        const auto spotifyError = spotify_.getLastError();

        if (!spotifyError.empty())
        {
            return spotifyError;
        }

        Lock lock(stateMutex_);
        return lastError_;
    }

    void BlitzDJ::clearError()
    {
        spotify_.clearError();

        Lock lock(stateMutex_);
        lastError_.clear();
    }

    void BlitzDJ::addFavoriteArtist(const std::string& artist)
    {
        ai_.addFavoriteArtist(artist);
        local_->ai().addFavoriteArtist(artist);
        persistFavorites();
    }

    void BlitzDJ::addFavoriteTrack(const std::string& trackId)
    {
        ai_.addFavoriteTrack(trackId);
        local_->ai().addFavoriteTrack(trackId);
        persistFavorites();
    }

    void BlitzDJ::removeFavoriteArtist(const std::string& artist)
    {
        ai_.removeFavoriteArtist(artist);
        local_->ai().removeFavoriteArtist(artist);
        persistFavorites();
    }

    void BlitzDJ::persistFavorites()
    {
        if (!initialized_)
        {
            return;
        }

        saveProfile();
        local_->saveProfile();
    }

    void BlitzDJ::setAvoidExplicit(bool enabled)
    {
        for (BlitzAI* ai : {&ai_, &local_->ai()})
        {
            auto config = ai->getConfig();
            config.avoidExplicit = enabled;
            ai->setConfig(config);
        }

        Lock lock(stateMutex_);
        config_.avoidExplicit = enabled;
        nextPick_.reset();
        nextPickFor_.clear();
    }

    bool BlitzDJ::avoidsExplicit() const
    {
        Lock lock(stateMutex_);
        return config_.avoidExplicit;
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
        return isLocal() ? local_->ai() : ai_;
    }

    BlitzDJConfig BlitzDJ::getConfig() const
    {
        Lock lock(stateMutex_);
        return config_;
    }
}
