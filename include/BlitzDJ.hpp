#pragma once

#include "BlitzAI.hpp"
#include "BlitzSpotify.hpp"
#include "Announcer.hpp"
#include "LocalDJ.hpp"
#include "VoiceEngine.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blitzdj
{
    enum class PlaybackSource
    {
        Spotify,
        Local
    };

    struct BlitzDJConfig
    {
        std::string clientId;
        std::string redirectUri =
            "http://127.0.0.1:8888/callback";

        std::string sessionPath;

        std::string searchQuery = "electronic music";

        int searchLimit = 30;
        int searchOffsetRange = 100;
        int updateIntervalMs = 5000;
        int queueThresholdMs = 30000;
        int maxIdleIntervalMs = 15000;
        int failureBackoffMs = 20000;
        int candidateCacheMs = 600000;

        double artistMix = 0.35;

        std::size_t initialQueueSize = 0;

        bool autoDJ = true;
        bool autoPlay = false;
        bool avoidExplicit = false;
        bool followCurrentArtist = true;
        bool useListeningHistory = true;

        LocalDJConfig local;

        std::string dataPath;
        std::string announcementLanguage = "en";
        bool announcements = false;
        int announcementFrequency = 1;
        int duckPercent = 35;
    };

    class BlitzDJ
    {
    public:
        explicit BlitzDJ(const BlitzDJConfig& config);
        ~BlitzDJ();

        BlitzDJ(const BlitzDJ&) = delete;
        BlitzDJ& operator=(const BlitzDJ&) = delete;

        bool initialize();

        std::string getAuthorizationUrl();

        bool authenticate(
            const std::string& authorizationCode,
            const std::string& state
        );

        bool handleRedirect(const std::string& redirectUrl);

        std::optional<std::string> completeLogin(const std::string& redirectUrl);

        bool isAuthenticated() const;

        void logout();

        bool start();
        void stop();

        void update();

        bool play();
        bool pause();
        bool resume();
        bool skip();
        bool previous();

        bool playTrack(const std::string& trackUri);

        bool searchAndPlay(const std::string& query);

        bool queueTrack(const std::string& trackUri);

        bool queueRecommendedTracks(std::size_t count);

        void setSearchQuery(const std::string& query);
        std::string getSearchQuery() const;

        void setAutoDJ(bool enabled);
        bool isAutoDJEnabled() const;

        bool isRunning() const;

        std::vector<SpotifyTrack> search(
            const std::string& query,
            int limit = BlitzSpotify::SEARCH_PAGE_LIMIT
        );

        std::vector<SpotifyTrack> recommend(
            const std::string& query,
            std::size_t count = 10
        );

        std::optional<SpotifyPlayback> getPlayback();

        void setSource(PlaybackSource source);
        PlaybackSource getSource() const;
        bool isLocal() const;
        bool isReady() const;

        LocalDJ& local();

        bool setVolume(int volume);
        bool seek(int positionMs);
        bool setShuffle(bool enabled);
        bool setRepeat(const std::string& mode);

        std::vector<SpotifyTrack> getQueue(std::size_t limit = 20);
        std::vector<SpotifyDevice> getDevices();

        void setAnnouncements(bool enabled);
        bool announcementsEnabled() const;

        void setAnnouncementFrequency(int everyTracks);
        int getAnnouncementFrequency() const;

        void setAnnouncementLanguage(const std::string& language);
        std::string getAnnouncementLanguage() const;

        VoiceState getVoiceState() const;
        std::string getVoiceError() const;

        bool previewVoice();

        VoiceEngine& voice();
        Announcer& announcer();

        std::optional<SpotifyTrack> getUpNext() const;

        void addFavoriteArtist(const std::string& artist);
        void addFavoriteTrack(const std::string& trackId);
        void removeFavoriteArtist(const std::string& artist);

        void setAvoidExplicit(bool enabled);
        bool avoidsExplicit() const;

        bool saveProfile();

        std::string getLastError() const;
        void clearError();

        BlitzSpotify& spotify();
        BlitzAI& ai();

        BlitzDJConfig getConfig() const;

    private:
        BlitzDJConfig config_;

        BlitzSpotify spotify_;
        BlitzAI ai_;

        std::unique_ptr<LocalDJ> local_;
        std::atomic<int> source_{0};

        std::unique_ptr<VoiceEngine> voice_;
        std::unique_ptr<Announcer> announcer_;

        int duckRestoreVolume_ = -1;
        std::chrono::steady_clock::time_point duckRestoreAt_{};

        std::atomic<bool> running_{false};
        std::atomic<bool> autoDJEnabled_{false};

        std::thread worker_;
        std::mutex workerMutex_;
        std::condition_variable wakeup_;

        mutable std::mutex stateMutex_;

        std::string lastQueuedTrackId_;
        std::string lastObservedTrackId_;
        std::string lastError_;

        std::mt19937 random_;

        struct CandidatePool
        {
            std::vector<SpotifyTrack> tracks;
            std::chrono::steady_clock::time_point expiresAt{};
        };

        std::unordered_map<std::string, CandidatePool> pools_;

        std::string currentArtist_;
        std::string profilePath_;

        std::optional<SpotifyTrack> nextPick_;
        std::string nextPickFor_;

        std::optional<SpotifyPlayback> lastPlayback_;
        std::chrono::steady_clock::time_point lastPlaybackAt_{};

        std::chrono::steady_clock::time_point nextAttemptAt_{};

        std::atomic<int> nextDelayMs_{0};
        std::atomic<bool> seeded_{false};
        std::chrono::steady_clock::time_point seedRetryAt_{};

        std::mutex profileMutex_;
        std::atomic<bool> initialized_{false};

        void persistFavorites();
        bool playNextRecommendedTrack();

        void runLoop();

        void seedFromAccount();

        std::string pickQuery();

        std::vector<SpotifyTrack> candidatesFor(
            const std::string& query,
            int limit,
            bool fresh,
            bool& fetched
        );

        std::vector<SpotifyTrack> selectFromQueries(
            std::size_t count,
            int limit
        );

        void syncSpotifyQueue();

        void prepareNextPick(const std::string& trackId);

        void learnFromTransition(
            const SpotifyPlayback& previous,
            std::chrono::milliseconds elapsed
        );

        bool loadProfile();

        void onLocalTrack(const SpotifyTrack& track, const std::optional<SpotifyTrack>& upNext);
        void playSpotifyVoice(const VoiceClip& clip, const SpotifyPlayback& playback);
        void restoreSpotifyVolume(bool force);

        static std::string artistQuery(const std::string& artist);

        bool updateAutoDJ();

        std::vector<SpotifyTrack> fetchCandidates(
            const std::string& query,
            int limit
        );

        bool queueNextRecommendedTrack();

        void observePlayback(
            const SpotifyPlayback& playback
        );

        void setError(const std::string& message);
    };
}
