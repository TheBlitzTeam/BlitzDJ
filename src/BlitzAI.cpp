#include "BlitzAI.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <iterator>
#include <limits>
#include <utility>

namespace blitzdj
{
    namespace
    {
        using Lock = std::lock_guard<std::mutex>;
        using Weights = std::unordered_map<std::string, double>;

        constexpr double MIN_WEIGHT = -4.0;
        constexpr double MAX_WEIGHT = 3.0;
        constexpr std::size_t PROFILE_LIMIT = 3000;
        constexpr std::size_t QUEUED_COOLDOWN_LIMIT = 3;

        void decayWeights(Weights& weights, double decay)
        {
            for (auto it = weights.begin(); it != weights.end();)
            {
                it->second *= decay;
                it = std::abs(it->second) < 0.05 ? weights.erase(it) : std::next(it);
            }
        }

        void addWeight(Weights& weights, const std::string& key, double delta)
        {
            auto& value = weights[key];
            value = std::clamp(value + delta, MIN_WEIGHT, MAX_WEIGHT);
        }

        double weightOf(const Weights& weights, const std::string& key)
        {
            const auto found = weights.find(key);
            return found == weights.end() ? 0.0 : found->second;
        }

        template <typename Map>
        void pruneSmallest(Map& map)
        {
            while (map.size() > PROFILE_LIMIT)
            {
                map.erase(std::min_element(map.begin(), map.end(),
                    [](const auto& a, const auto& b)
                    {
                        return std::abs(static_cast<double>(a.second)) < std::abs(static_cast<double>(b.second));
                    }));
            }
        }

        Json weightsToJson(const Weights& weights)
        {
            Json result = Json::object();

            for (const auto& [key, value] : weights)
            {
                result[key] = value;
            }

            return result;
        }

        Weights weightsFromJson(const Json& object)
        {
            Weights result;

            if (!object.is_object())
            {
                return result;
            }

            for (const auto& [key, value] : object.items())
            {
                if (!key.empty() && value.is_number())
                {
                    result[key] = std::clamp(value.get<double>(), MIN_WEIGHT, MAX_WEIGHT);
                }
            }

            pruneSmallest(result);
            return result;
        }
    }

    BlitzAI::BlitzAI(BlitzAIConfig config)
        : config_(std::move(config)),
          random_(std::random_device{}())
    {
    }

    void BlitzAI::setConfig(const BlitzAIConfig& config)
    {
        Lock lock(mutex_);
        config_ = config;
        trimHistoryUnlocked();
    }

    BlitzAIConfig BlitzAI::getConfig() const
    {
        Lock lock(mutex_);
        return config_;
    }

    std::string BlitzAI::normalize(const std::string& value)
    {
        std::size_t start = 0;
        std::size_t end = value.size();

        while (start < end && std::isspace(static_cast<unsigned char>(value[start])))
        {
            ++start;
        }

        while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1])))
        {
            --end;
        }

        std::string result;
        result.reserve(end - start);

        for (std::size_t i = start; i < end; ++i)
        {
            result.push_back(static_cast<char>(
                std::tolower(static_cast<unsigned char>(value[i]))
            ));
        }

        return result;
    }

    std::vector<std::string> BlitzAI::splitArtists(const std::string& artists)
    {
        std::vector<std::string> result;
        std::size_t position = 0;

        while (position <= artists.size())
        {
            auto end = artists.find(',', position);

            if (end == std::string::npos)
            {
                end = artists.size();
            }

            auto name = normalize(artists.substr(position, end - position));

            if (!name.empty())
            {
                result.push_back(std::move(name));
            }

            position = end + 1;
        }

        return result;
    }

    std::vector<std::string> BlitzAI::trackArtists(const SpotifyTrack& track)
    {
        if (track.artists.empty())
        {
            return splitArtists(track.artist);
        }

        std::vector<std::string> result;

        for (const auto& artist : track.artists)
        {
            auto name = normalize(artist);

            if (!name.empty())
            {
                result.push_back(std::move(name));
            }
        }

        return result;
    }

    std::string BlitzAI::songKey(const SpotifyTrack& track)
    {
        std::string title = normalize(track.name);

        for (const char* marker : {" - ", " (", " [", " feat.", " ft."})
        {
            const auto found = title.find(marker);

            if (found != std::string::npos && found > 0)
            {
                title = title.substr(0, found);
            }
        }

        title = normalize(title);

        if (title.empty())
        {
            return {};
        }

        const auto artists = trackArtists(track);
        return title + "|" + (artists.empty() ? std::string() : artists.front());
    }

    void BlitzAI::addSongUnlocked(const std::string& key)
    {
        if (!key.empty())
        {
            ++recentSongCounts_[key];
        }
    }

    void BlitzAI::removeSongUnlocked(const std::string& key)
    {
        auto found = recentSongCounts_.find(key);

        if (found == recentSongCounts_.end())
        {
            return;
        }

        if (found->second <= 1)
        {
            recentSongCounts_.erase(found);
        }
        else
        {
            --found->second;
        }
    }

    void BlitzAI::setSeedArtists(const std::vector<std::string>& artists)
    {
        Lock lock(mutex_);
        seedArtists_.clear();

        for (const auto& artist : artists)
        {
            auto name = normalize(artist);

            if (!name.empty())
            {
                seedArtists_.insert(std::move(name));
            }
        }
    }

    std::vector<std::string> BlitzAI::getSeedArtists() const
    {
        Lock lock(mutex_);
        std::vector<std::string> result(seedArtists_.begin(), seedArtists_.end());
        std::sort(result.begin(), result.end());
        return result;
    }

    void BlitzAI::setFavoriteArtists(const std::vector<std::string>& artists)
    {
        Lock lock(mutex_);
        favoriteArtists_.clear();

        for (const auto& artist : artists)
        {
            auto name = normalize(artist);

            if (!name.empty())
            {
                favoriteArtists_.insert(std::move(name));
            }
        }
    }

    void BlitzAI::setFavoriteTracks(const std::vector<std::string>& trackIds)
    {
        Lock lock(mutex_);
        favoriteTracks_.clear();

        for (const auto& id : trackIds)
        {
            if (!id.empty())
            {
                favoriteTracks_.insert(id);
            }
        }
    }

    std::vector<std::string> BlitzAI::getFavoriteArtists() const
    {
        Lock lock(mutex_);
        std::vector<std::string> result(favoriteArtists_.begin(), favoriteArtists_.end());
        std::sort(result.begin(), result.end());
        return result;
    }

    std::vector<std::string> BlitzAI::getFavoriteTracks() const
    {
        Lock lock(mutex_);
        std::vector<std::string> result(favoriteTracks_.begin(), favoriteTracks_.end());
        std::sort(result.begin(), result.end());
        return result;
    }

    void BlitzAI::addFavoriteArtist(const std::string& artist)
    {
        auto name = normalize(artist);

        if (name.empty())
        {
            return;
        }

        Lock lock(mutex_);
        favoriteArtists_.insert(std::move(name));
    }

    void BlitzAI::addFavoriteTrack(const std::string& trackId)
    {
        if (trackId.empty())
        {
            return;
        }

        Lock lock(mutex_);
        favoriteTracks_.insert(trackId);
    }

    void BlitzAI::removeFavoriteArtist(const std::string& artist)
    {
        Lock lock(mutex_);
        favoriteArtists_.erase(normalize(artist));
    }

    void BlitzAI::removeFavoriteTrack(const std::string& trackId)
    {
        Lock lock(mutex_);
        favoriteTracks_.erase(trackId);
    }

    void BlitzAI::trimHistoryUnlocked()
    {
        while (history_.size() > config_.historyLimit)
        {
            removeSongUnlocked(songKey(history_.front()));

            auto found = recentTrackCounts_.find(history_.front().id);

            if (found != recentTrackCounts_.end())
            {
                if (found->second <= 1)
                {
                    recentTrackCounts_.erase(found);
                }
                else
                {
                    --found->second;
                }
            }

            history_.pop_front();
        }

        while (queuedOrder_.size() > config_.historyLimit)
        {
            auto found = queuedTracks_.find(queuedOrder_.front());

            if (found != queuedTracks_.end())
            {
                removeSongUnlocked(found->second);
                queuedTracks_.erase(found);
            }

            queuedOrder_.pop_front();
        }
    }

    void BlitzAI::recordPlayed(const SpotifyTrack& track)
    {
        if (track.id.empty())
        {
            return;
        }

        Lock lock(mutex_);

        history_.push_back(track);
        ++recentTrackCounts_[track.id];
        addSongUnlocked(songKey(track));

        auto queued = queuedTracks_.find(track.id);

        if (queued != queuedTracks_.end())
        {
            removeSongUnlocked(queued->second);
            queuedTracks_.erase(queued);

            queuedOrder_.erase(
                std::remove(queuedOrder_.begin(), queuedOrder_.end(), track.id),
                queuedOrder_.end()
            );
        }

        trimHistoryUnlocked();
    }

    std::size_t BlitzAI::currentPeriodUnlocked() const
    {
        int hour = config_.hourOverride;

        if (hour < 0)
        {
            const std::time_t now = std::time(nullptr);
            std::tm local{};
#ifdef _WIN32
            localtime_s(&local, &now);
#else
            localtime_r(&now, &local);
#endif
            hour = local.tm_hour;
        }

        if (hour >= 5 && hour < 12)
        {
            return 0;
        }

        if (hour >= 12 && hour < 18)
        {
            return 1;
        }

        return hour >= 18 && hour < 23 ? 2 : 3;
    }

    void BlitzAI::learnUnlocked(const SpotifyTrack& track, double delta)
    {
        const double decay = std::clamp(config_.affinityDecay, 0.0, 1.0);
        auto& period = periodAffinity_[currentPeriodUnlocked()];

        decayWeights(affinity_, decay);
        decayWeights(songAffinity_, decay);
        decayWeights(period, decay);

        for (auto it = transitions_.begin(); it != transitions_.end();)
        {
            decayWeights(it->second, decay);
            it = it->second.empty() ? transitions_.erase(it) : std::next(it);
        }

        const auto artists = trackArtists(track);

        for (const auto& artist : artists)
        {
            addWeight(affinity_, artist, delta);
            addWeight(period, artist, delta);
            ++observations_[artist];
        }

        const auto key = songKey(track);

        if (!key.empty())
        {
            addWeight(songAffinity_, key, delta);
        }

        if (!artists.empty())
        {
            const auto& artist = artists.front();

            if (!anchorArtist_.empty() && anchorArtist_ != artist)
            {
                addWeight(transitions_[anchorArtist_], artist, delta);
            }

            if (delta > 0.0)
            {
                anchorArtist_ = artist;
            }
        }

        skipStreak_ = delta > 0.0 ? 0 : skipStreak_ + 1;

        pruneSmallest(affinity_);
        pruneSmallest(songAffinity_);
        pruneSmallest(period);
        pruneSmallest(observations_);

        while (transitions_.size() > PROFILE_LIMIT)
        {
            transitions_.erase(transitions_.begin());
        }
    }

    void BlitzAI::recordSkip(const SpotifyTrack& track, double listenedFraction)
    {
        const double strength = std::clamp(1.25 - listenedFraction, 0.75, 1.25);

        Lock lock(mutex_);
        learnUnlocked(track, -std::abs(config_.skipPenalty) * strength);
    }

    void BlitzAI::recordCompleted(const SpotifyTrack& track)
    {
        Lock lock(mutex_);
        learnUnlocked(track, std::abs(config_.completionReward));
    }

    double BlitzAI::getArtistAffinity(const std::string& artist) const
    {
        Lock lock(mutex_);
        return weightOf(affinity_, normalize(artist));
    }

    std::vector<std::string> BlitzAI::getFollowUpArtists(const std::string& artist) const
    {
        std::vector<std::pair<double, std::string>> links;

        {
            Lock lock(mutex_);
            const auto found = transitions_.find(normalize(artist));

            if (found != transitions_.end())
            {
                for (const auto& [name, value] : found->second)
                {
                    if (value > 0.0)
                    {
                        links.emplace_back(value, name);
                    }
                }
            }
        }

        std::sort(links.rbegin(), links.rend());

        std::vector<std::string> result;

        for (std::size_t i = 0; i < links.size() && i < 5; ++i)
        {
            result.push_back(std::move(links[i].second));
        }

        return result;
    }

    Json BlitzAI::exportProfile() const
    {
        Lock lock(mutex_);

        Json periods = Json::array();

        for (const auto& period : periodAffinity_)
        {
            periods.push_back(weightsToJson(period));
        }

        Json transitions = Json::object();

        for (const auto& [artist, links] : transitions_)
        {
            transitions[artist] = weightsToJson(links);
        }

        Json observations = Json::object();

        for (const auto& [artist, count] : observations_)
        {
            observations[artist] = count;
        }

        return Json{
            {"version", 2},
            {"affinity", weightsToJson(affinity_)},
            {"songs", weightsToJson(songAffinity_)},
            {"periods", periods},
            {"transitions", transitions},
            {"observations", observations},
            {"favorite_artists", favoriteArtists_},
            {"favorite_tracks", favoriteTracks_}
        };
    }

    void BlitzAI::importProfile(const Json& profile)
    {
        Lock lock(mutex_);
        affinity_.clear();
        songAffinity_.clear();
        periodAffinity_ = {};
        transitions_.clear();
        observations_.clear();
        anchorArtist_.clear();
        skipStreak_ = 0;

        if (!profile.is_object())
        {
            return;
        }

        const auto section = [&profile](const char* name)
        {
            const auto found = profile.find(name);
            return found == profile.end() ? Json() : Json(*found);
        };

        for (const auto& [artist, value] : weightsFromJson(section("affinity")))
        {
            const auto name = normalize(artist);

            if (!name.empty())
            {
                affinity_[name] = value;
            }
        }

        songAffinity_ = weightsFromJson(section("songs"));

        const auto periods = section("periods");

        if (periods.is_array())
        {
            for (std::size_t i = 0; i < periods.size() && i < periodAffinity_.size(); ++i)
            {
                periodAffinity_[i] = weightsFromJson(periods[i]);
            }
        }

        const auto transitions = section("transitions");

        if (transitions.is_object())
        {
            for (const auto& [artist, links] : transitions.items())
            {
                auto weights = weightsFromJson(links);

                if (!weights.empty() && transitions_.size() < PROFILE_LIMIT)
                {
                    transitions_[artist] = std::move(weights);
                }
            }
        }

        const auto favoriteArtists = section("favorite_artists");

        if (favoriteArtists.is_array())
        {
            for (const auto& artist : favoriteArtists)
            {
                const auto name = artist.is_string() ? normalize(artist.get<std::string>()) : std::string();

                if (!name.empty())
                {
                    favoriteArtists_.insert(name);
                }
            }
        }

        const auto favoriteTracks = section("favorite_tracks");

        if (favoriteTracks.is_array())
        {
            for (const auto& track : favoriteTracks)
            {
                if (track.is_string() && !track.get<std::string>().empty())
                {
                    favoriteTracks_.insert(track.get<std::string>());
                }
            }
        }

        const auto observations = section("observations");

        if (observations.is_object())
        {
            for (const auto& [artist, count] : observations.items())
            {
                if (count.is_number_unsigned())
                {
                    observations_[artist] = count.get<std::size_t>();
                }
            }

            pruneSmallest(observations_);
        }
    }

    void BlitzAI::markQueuedUnlocked(const SpotifyTrack& track)
    {
        if (track.id.empty() || queuedTracks_.count(track.id) != 0)
        {
            return;
        }

        const auto key = songKey(track);

        queuedTracks_.emplace(track.id, key);
        addSongUnlocked(key);
        queuedOrder_.push_back(track.id);
        trimHistoryUnlocked();
    }

    void BlitzAI::markQueued(const SpotifyTrack& track)
    {
        Lock lock(mutex_);
        markQueuedUnlocked(track);
    }

    void BlitzAI::clearHistory()
    {
        Lock lock(mutex_);
        history_.clear();
        recentTrackCounts_.clear();
        recentSongCounts_.clear();
        queuedOrder_.clear();
        queuedTracks_.clear();
        anchorArtist_.clear();
        skipStreak_ = 0;
    }

    bool BlitzAI::hasPlayed(const std::string& trackId) const
    {
        Lock lock(mutex_);
        return recentTrackCounts_.count(trackId) != 0;
    }

    bool BlitzAI::isQueued(const std::string& trackId) const
    {
        Lock lock(mutex_);
        return queuedTracks_.count(trackId) != 0;
    }

    bool BlitzAI::isRecentUnlocked(const SpotifyTrack& track) const
    {
        if (recentTrackCounts_.count(track.id) != 0 || queuedTracks_.count(track.id) != 0)
        {
            return true;
        }

        const auto key = songKey(track);
        return !key.empty() && recentSongCounts_.count(key) != 0;
    }

    bool BlitzAI::isEligibleUnlocked(const SpotifyTrack& track) const
    {
        if (track.id.empty() || track.uri.empty() || !track.playable)
        {
            return false;
        }

        if (config_.avoidExplicit && track.explicitContent)
        {
            return false;
        }

        if (config_.avoidRepeats && isRecentUnlocked(track))
        {
            return false;
        }

        return true;
    }

    BlitzAI::ScoringContext BlitzAI::scoringContextUnlocked() const
    {
        ScoringContext context;
        context.period = currentPeriodUnlocked();

        if (!history_.empty())
        {
            context.fromArtists = trackArtists(history_.back());
        }

        const std::size_t window = config_.artistCooldownTracks;
        std::size_t distance = 0;

        const auto cool = [this, &context, &distance, window](const std::string& artist)
        {
            const double penalty = config_.artistCooldownWeight *
                static_cast<double>(window - distance) / static_cast<double>(window);
            auto& value = context.cooldown[artist];
            value = std::max(value, penalty);
        };

        for (auto it = queuedOrder_.rbegin(); it != queuedOrder_.rend() && distance < std::min(window, QUEUED_COOLDOWN_LIMIT); ++it, ++distance)
        {
            const auto found = queuedTracks_.find(*it);

            if (found != queuedTracks_.end())
            {
                const auto separator = found->second.rfind('|');

                if (separator != std::string::npos && separator + 1 < found->second.size())
                {
                    cool(found->second.substr(separator + 1));
                }
            }
        }

        for (auto it = history_.rbegin(); it != history_.rend() && distance < window; ++it, ++distance)
        {
            for (const auto& artist : trackArtists(*it))
            {
                cool(artist);
            }
        }

        return context;
    }

    double BlitzAI::calculateScoreUnlocked(
        const SpotifyTrack& track,
        const std::unordered_set<std::string>& selectedArtists,
        const ScoringContext& context
    ) const
    {
        double score = 1.0;

        if (favoriteTracks_.count(track.id) != 0)
        {
            score += config_.favoriteTrackWeight;
        }

        const auto artists = trackArtists(track);

        const bool favoriteArtist = std::any_of(artists.begin(), artists.end(),
            [this](const std::string& artist)
            {
                return favoriteArtists_.count(artist) != 0;
            });

        if (favoriteArtist)
        {
            score += config_.favoriteArtistWeight;
        }
        else
        {
            const bool seedArtist = std::any_of(artists.begin(), artists.end(),
                [this](const std::string& artist)
                {
                    return seedArtists_.count(artist) != 0;
                });

            if (seedArtist)
            {
                score += config_.seedArtistWeight;
            }
        }

        const bool repeatedArtist = std::any_of(artists.begin(), artists.end(),
            [&selectedArtists](const std::string& artist)
            {
                return selectedArtists.count(artist) != 0;
            });

        if (!repeatedArtist)
        {
            score += config_.diversityWeight;
        }

        if (config_.preferShortTracks && track.durationMs > 0)
        {
            const double minutes = static_cast<double>(track.durationMs) / 60000.0;
            score += 1.0 / (1.0 + minutes);
        }

        double affinity = 0.0;
        double periodAffinity = 0.0;
        double transition = 0.0;
        double cooldown = 0.0;

        for (const auto& artist : artists)
        {
            affinity += weightOf(affinity_, artist);
            periodAffinity += weightOf(periodAffinity_[context.period], artist);
            cooldown = std::max(cooldown, weightOf(context.cooldown, artist));

            for (const auto& from : context.fromArtists)
            {
                const auto found = transitions_.find(from);

                if (found != transitions_.end())
                {
                    transition += weightOf(found->second, artist);
                }
            }
        }

        score += config_.affinityWeight * std::clamp(affinity, MIN_WEIGHT, MAX_WEIGHT);
        score += config_.contextWeight * std::clamp(periodAffinity, MIN_WEIGHT, MAX_WEIGHT);
        score += config_.transitionWeight * std::clamp(transition, MIN_WEIGHT, MAX_WEIGHT);
        score += config_.songWeight * weightOf(songAffinity_, songKey(track));
        score -= cooldown;

        if (isRecentUnlocked(track))
        {
            score -= 4.0;
        }

        return score;
    }

    double BlitzAI::scoreTrack(const SpotifyTrack& track) const
    {
        Lock lock(mutex_);

        if (!isEligibleUnlocked(track))
        {
            return -std::numeric_limits<double>::infinity();
        }

        return calculateScoreUnlocked(track, {}, scoringContextUnlocked());
    }

    std::vector<SpotifyTrack> BlitzAI::rankTracksUnlocked(
        const std::vector<SpotifyTrack>& candidates
    ) const
    {
        std::vector<std::pair<double, SpotifyTrack>> scored;
        std::unordered_set<std::string> seen;
        std::unordered_set<std::string> seenSongs;
        const auto context = scoringContextUnlocked();

        for (const auto& track : candidates)
        {
            if (scored.size() >= config_.candidateLimit)
            {
                break;
            }

            if (!isEligibleUnlocked(track) || !seen.insert(track.id).second)
            {
                continue;
            }

            const auto key = songKey(track);

            if (!key.empty() && !seenSongs.insert(key).second)
            {
                continue;
            }

            scored.emplace_back(calculateScoreUnlocked(track, {}, context), track);
        }

        std::stable_sort(scored.begin(), scored.end(),
            [](const auto& a, const auto& b)
            {
                return a.first > b.first;
            });

        std::vector<SpotifyTrack> ranked;
        ranked.reserve(scored.size());

        for (auto& entry : scored)
        {
            ranked.push_back(std::move(entry.second));
        }

        return ranked;
    }

    std::vector<SpotifyTrack> BlitzAI::rankTracks(
        const std::vector<SpotifyTrack>& candidates
    ) const
    {
        Lock lock(mutex_);
        return rankTracksUnlocked(candidates);
    }

    std::vector<SpotifyTrack> BlitzAI::selectTracks(
        const std::vector<SpotifyTrack>& candidates,
        std::size_t count
    )
    {
        Lock lock(mutex_);

        std::vector<SpotifyTrack> pool = rankTracksUnlocked(candidates);
        std::vector<SpotifyTrack> selected;
        std::unordered_set<std::string> selectedArtists;

        count = std::min(count, pool.size());
        selected.reserve(count);

        const auto context = scoringContextUnlocked();
        const double exploration = std::max(0.0, config_.explorationWeight) *
            (1.0 + 0.5 * static_cast<double>(std::min<std::size_t>(skipStreak_, 3)));

        std::normal_distribution<double> noise(0.0, 1.0);
        std::unordered_map<std::string, double> artistDraws;
        std::vector<double> bonuses;
        bonuses.reserve(pool.size());

        for (const auto& track : pool)
        {
            const auto artists = trackArtists(track);
            const std::string artist = artists.empty() ? std::string() : artists.front();
            const auto seen = observations_.find(artist);
            const double known = seen == observations_.end() ? 0.0 : static_cast<double>(seen->second);

            auto draw = artistDraws.find(artist);

            if (draw == artistDraws.end())
            {
                draw = artistDraws.emplace(artist, noise(random_)).first;
            }

            const double artistBonus = draw->second / std::sqrt(1.0 + known);
            bonuses.push_back(exploration * (0.5 * artistBonus + 0.25 * noise(random_)));
        }

        while (!pool.empty() && selected.size() < count)
        {
            std::size_t bestIndex = 0;
            double bestScore = -std::numeric_limits<double>::infinity();

            for (std::size_t i = 0; i < pool.size(); ++i)
            {
                const double score = calculateScoreUnlocked(pool[i], selectedArtists, context) + bonuses[i];

                if (score > bestScore)
                {
                    bestScore = score;
                    bestIndex = i;
                }
            }

            bonuses.erase(bonuses.begin() + static_cast<std::ptrdiff_t>(bestIndex));

            SpotifyTrack chosen = std::move(pool[bestIndex]);
            pool.erase(pool.begin() + static_cast<std::ptrdiff_t>(bestIndex));

            for (auto& artist : trackArtists(chosen))
            {
                selectedArtists.insert(std::move(artist));
            }

            selected.push_back(std::move(chosen));
        }

        return selected;
    }

    bool BlitzAI::queueNext(
        BlitzSpotify& spotify,
        const std::vector<SpotifyTrack>& candidates
    )
    {
        if (!spotify.isAuthenticated() || !spotify.isAutoDJEnabled())
        {
            return false;
        }

        const auto selected = selectTracks(candidates, 1);

        if (selected.empty() || !spotify.queueAutomaticTrack(selected.front()))
        {
            return false;
        }

        markQueued(selected.front());
        return true;
    }

    bool BlitzAI::queueNextFromSearch(
        BlitzSpotify& spotify,
        const std::string& query
    )
    {
        if (query.empty())
        {
            return false;
        }

        return queueNext(spotify, spotify.searchTracks(query));
    }

    void BlitzAI::setRandomSeed(std::uint32_t seed)
    {
        Lock lock(mutex_);
        random_.seed(seed);
    }
}
