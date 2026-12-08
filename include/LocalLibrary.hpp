#pragma once

#include "BlitzSpotify.hpp"

#include <string>
#include <vector>

namespace blitzdj
{
    bool isSupportedAudioFile(const std::string& path);

    std::string localTrackUri(const std::string& path);

    std::string localTrackPath(const std::string& uri);

    bool isLocalTrackUri(const std::string& uri);

    SpotifyTrack makeLocalTrack(
        const std::string& path,
        const std::string& title = {},
        const std::string& artist = {},
        const std::string& album = {},
        int durationMs = 0
    );

    SpotifyTrack readLocalTrack(const std::string& path);

    std::vector<SpotifyTrack> scanLocalFolder(
        const std::string& folder,
        bool recursive = true
    );

    std::string resolveLocalArtwork(
        const std::string& path,
        const std::string& cacheFolder,
        const std::string& key
    );

    bool matchesLocalFilter(
        const SpotifyTrack& track,
        const std::string& filter
    );
}
