#pragma once

#include "BlitzSpotify.hpp"
#include "VoiceClip.hpp"
#include "VoiceEngine.hpp"

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>

namespace blitzdj
{
    struct AnnouncementContext
    {
        bool first = false;
        int hour = 12;
        int variant = 0;
    };

    class Announcer
    {
    public:
        using Player = std::function<void(const VoiceClip& clip)>;

        explicit Announcer(VoiceEngine& voice);
        ~Announcer();

        Announcer(const Announcer&) = delete;
        Announcer& operator=(const Announcer&) = delete;

        void setEnabled(bool enabled);
        bool isEnabled() const;

        void setFrequency(int everyTracks);
        int getFrequency() const;

        void setLanguage(const std::string& language);
        std::string getLanguage() const;

        void warmUp();

        void prepare(const SpotifyTrack& track);
        std::optional<VoiceClip> take(const std::string& trackId);
        bool isPrepared(const std::string& trackId) const;
        bool hasDecided(const std::string& trackId) const;

        void announceNow(const SpotifyTrack& track, Player player);
        void preview(Player player);

        void resetSession();
        void waitIdle();

        static std::string phrase(
            const SpotifyTrack& track,
            const std::string& language,
            const AnnouncementContext& context
        );

        static int phraseCount(bool first);

    private:
        void post(std::function<void()> job);
        void run();
        std::string nextPhrase(const SpotifyTrack& track);
        bool shouldAnnounce();

        VoiceEngine& voice_;

        mutable std::mutex mutex_;
        std::condition_variable wake_;
        std::condition_variable idle_;
        std::deque<std::function<void()>> jobs_;
        std::thread worker_;
        bool stopping_ = false;
        bool working_ = false;

        bool enabled_ = false;
        int frequency_ = 1;
        int counter_ = 0;
        int lastVariant_ = -1;
        bool greeted_ = false;
        std::string language_ = "en";

        std::unordered_map<std::string, VoiceClip> clips_;
        std::unordered_map<std::string, bool> decided_;
        std::mt19937 random_{std::random_device{}()};
    };
}
