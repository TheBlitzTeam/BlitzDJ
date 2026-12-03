#pragma once

#include "BlitzAI.hpp"
#include "BlitzSpotify.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace blitzdj
{
    struct LocalDJConfig
    {
        int crossfadeMs = 6000;
        int skipFadeMs = 350;
        int volume = 100;

        std::string profilePath;

        bool autoDJ = true;
        bool noDevice = false;

        std::uint32_t sampleRate = 48000;
        std::uint32_t channels = 2;
    };

    class LocalDJ
    {
    public:
        explicit LocalDJ(LocalDJConfig config = LocalDJConfig{});
        ~LocalDJ();

        LocalDJ(const LocalDJ&) = delete;
        LocalDJ& operator=(const LocalDJ&) = delete;

        bool initialize();
        void shutdown();
        bool isInitialized() const;

        std::size_t scanFolder(const std::string& folder, bool recursive = true);
        void setLibrary(std::vector<SpotifyTrack> tracks);
        void addTracks(const std::vector<SpotifyTrack>& tracks);
        std::vector<SpotifyTrack> getLibrary() const;
        std::size_t librarySize() const;
        std::string getFolder() const;

        bool play();
        bool pause();
        bool stop();
        bool next();
        bool previous();

        bool playTrack(const std::string& uriOrId);
        bool queueTrack(const std::string& uriOrId);

        bool seek(int positionMs);
        bool setVolume(int volume);
        int getVolume() const;

        bool setShuffle(bool enabled);
        bool setRepeat(const std::string& mode);

        void setCrossfade(int milliseconds);
        int getCrossfade() const;

        void setAutoDJ(bool enabled);
        bool isAutoDJEnabled() const;

        void setFilter(const std::string& filter);
        std::string getFilter() const;

        std::vector<SpotifyTrack> search(const std::string& query, int limit) const;
        std::vector<SpotifyTrack> recommend(const std::string& query, std::size_t count);
        bool queueRecommended(std::size_t count);

        std::vector<SpotifyTrack> getQueue(std::size_t limit = 20) const;
        std::optional<SpotifyPlayback> getPlayback() const;
        bool isPlaying() const;
        bool hasTrack() const;

        void renderOffline(int milliseconds);

        BlitzAI& ai();

        bool loadProfile();
        bool saveProfile();

        std::string getLastError() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
}
