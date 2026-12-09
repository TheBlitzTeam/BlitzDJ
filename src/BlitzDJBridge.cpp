#include "BlitzDJBridge.h"
#include "BlitzDJ.hpp"
#include "LocalLibrary.hpp"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>

using blitzdj::BlitzDJ;
using blitzdj::BlitzDJConfig;
using blitzdj::PlaybackSource;
using blitzdj::Json;
using blitzdj::SpotifyTrack;

struct blitzdj_handle
{
    std::unique_ptr<BlitzDJ> dj;
};

namespace
{
    std::string safe(const char* value)
    {
        return value ? std::string(value) : std::string();
    }

    char* duplicate(const std::string& value)
    {
        auto* output = static_cast<char*>(std::malloc(value.size() + 1));

        if (output)
        {
            std::memcpy(output, value.c_str(), value.size() + 1);
        }

        return output;
    }

    Json trackJson(const SpotifyTrack& track)
    {
        return {
            {"id", track.id},
            {"uri", track.uri},
            {"name", track.name},
            {"artist", track.artist},
            {"album", track.album},
            {"image_url", track.imageUrl},
            {"duration_ms", track.durationMs},
            {"explicit", track.explicitContent}
        };
    }

    Json tracksJson(const std::vector<SpotifyTrack>& tracks)
    {
        Json array = Json::array();

        for (const auto& track : tracks)
        {
            array.push_back(trackJson(track));
        }

        return array;
    }

    template <typename Function>
    auto guarded(blitzdj_handle* handle, Function function, decltype(function(*handle->dj)) fallback)
    {
        if (!handle || !handle->dj)
        {
            return fallback;
        }

        try
        {
            return function(*handle->dj);
        }
        catch (...)
        {
            return fallback;
        }
    }
}

extern "C"
{
    blitzdj_handle* blitzdj_create(const char* client_id, const char* redirect_uri, const char* session_path)
    {
        try
        {
            BlitzDJConfig config;
            config.clientId = safe(client_id);

            if (config.clientId.empty())
            {
                config.clientId = BLITZDJ_DEFAULT_CLIENT_ID;
            }
            config.sessionPath = safe(session_path);
            config.autoDJ = true;

            const auto redirect = safe(redirect_uri);

            if (!redirect.empty())
            {
                config.redirectUri = redirect;
            }

            auto* handle = new blitzdj_handle;
            handle->dj = std::make_unique<BlitzDJ>(config);
            handle->dj->initialize();
            return handle;
        }
        catch (...)
        {
            return nullptr;
        }
    }

    void blitzdj_destroy(blitzdj_handle* handle)
    {
        delete handle;
    }

    const char* blitzdj_version(void)
    {
        return BLITZDJ_VERSION;
    }

    char* blitzdj_authorization_url(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return duplicate(dj.getAuthorizationUrl()); }, nullptr);
    }

    int blitzdj_handle_redirect(blitzdj_handle* handle, const char* redirect_url)
    {
        const auto url = safe(redirect_url);
        return guarded(handle, [&](BlitzDJ& dj) { return dj.handleRedirect(url) ? 1 : 0; }, 0);
    }

    int blitzdj_is_authenticated(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.isAuthenticated() ? 1 : 0; }, 0);
    }

    void blitzdj_logout(blitzdj_handle* handle)
    {
        guarded(handle, [](BlitzDJ& dj) { dj.logout(); return 0; }, 0);
    }

    int blitzdj_play(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.play() ? 1 : 0; }, 0);
    }

    int blitzdj_pause(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.pause() ? 1 : 0; }, 0);
    }

    int blitzdj_next(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.skip() ? 1 : 0; }, 0);
    }

    int blitzdj_previous(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.previous() ? 1 : 0; }, 0);
    }

    int blitzdj_set_volume(blitzdj_handle* handle, int volume)
    {
        return guarded(handle, [=](BlitzDJ& dj) { return dj.setVolume(volume) ? 1 : 0; }, 0);
    }

    int blitzdj_seek(blitzdj_handle* handle, int position_ms)
    {
        return guarded(handle, [=](BlitzDJ& dj) { return dj.seek(position_ms) ? 1 : 0; }, 0);
    }

    int blitzdj_set_shuffle(blitzdj_handle* handle, int enabled)
    {
        return guarded(handle, [=](BlitzDJ& dj) { return dj.setShuffle(enabled != 0) ? 1 : 0; }, 0);
    }

    int blitzdj_set_repeat(blitzdj_handle* handle, const char* mode)
    {
        const auto value = safe(mode);
        return guarded(handle, [&](BlitzDJ& dj) { return dj.setRepeat(value) ? 1 : 0; }, 0);
    }

    char* blitzdj_queue_json(blitzdj_handle* handle, int limit)
    {
        return guarded(handle, [=](BlitzDJ& dj)
        {
            const auto amount = static_cast<std::size_t>(limit > 0 ? limit : 20);
            return duplicate(tracksJson(dj.getQueue(amount)).dump(-1, ' ', false, Json::error_handler_t::replace));
        }, nullptr);
    }

    char* blitzdj_playback_json(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj)
        {
            const auto playback = dj.getPlayback();

            if (!playback)
            {
                return duplicate("{\"active\":false}");
            }

            const Json data = {
                {"active", true},
                {"playing", playback->playing},
                {"shuffle", playback->shuffle},
                {"repeat", playback->repeatMode},
                {"progress_ms", playback->progressMs},
                {"duration_ms", playback->durationMs},
                {"track", trackJson(playback->track)},
                {"auto_dj", dj.isRunning()},
                {"source", dj.isLocal() ? "local" : "spotify"},
                {"device", {
                    {"id", playback->device.id},
                    {"name", playback->device.name},
                    {"type", playback->device.type},
                    {"volume", playback->device.volume}
                }}
            };

            return duplicate(data.dump(-1, ' ', false, Json::error_handler_t::replace));
        }, nullptr);
    }

    char* blitzdj_devices_json(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj)
        {
            Json array = Json::array();

            for (const auto& device : dj.getDevices())
            {
                array.push_back({
                    {"id", device.id},
                    {"name", device.name},
                    {"type", device.type},
                    {"active", device.active},
                    {"restricted", device.restricted},
                    {"volume", device.volume}
                });
            }

            return duplicate(array.dump(-1, ' ', false, Json::error_handler_t::replace));
        }, nullptr);
    }

    char* blitzdj_search_json(blitzdj_handle* handle, const char* query, int limit)
    {
        const auto text = safe(query);
        return guarded(handle, [&](BlitzDJ& dj) { return duplicate(tracksJson(dj.search(text, limit)).dump(-1, ' ', false, Json::error_handler_t::replace)); }, nullptr);
    }

    char* blitzdj_recommend_json(blitzdj_handle* handle, const char* query, int count)
    {
        const auto text = safe(query);
        const auto amount = static_cast<std::size_t>(count > 0 ? count : 10);
        return guarded(handle, [&](BlitzDJ& dj) { return duplicate(tracksJson(dj.recommend(text, amount)).dump(-1, ' ', false, Json::error_handler_t::replace)); }, nullptr);
    }

    int blitzdj_play_track(blitzdj_handle* handle, const char* track_uri)
    {
        const auto uri = safe(track_uri);
        return guarded(handle, [&](BlitzDJ& dj) { return dj.playTrack(uri) ? 1 : 0; }, 0);
    }

    int blitzdj_queue_track(blitzdj_handle* handle, const char* track_uri)
    {
        const auto uri = safe(track_uri);
        return guarded(handle, [&](BlitzDJ& dj) { return dj.queueTrack(uri) ? 1 : 0; }, 0);
    }

    int blitzdj_transfer_playback(blitzdj_handle* handle, const char* device_id)
    {
        const auto id = safe(device_id);
        return guarded(handle, [&](BlitzDJ& dj) { return dj.spotify().transferPlayback(id) ? 1 : 0; }, 0);
    }

    int blitzdj_start_auto_dj(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj)
        {
            dj.setAutoDJ(true);
            return dj.start() ? 1 : 0;
        }, 0);
    }

    void blitzdj_stop_auto_dj(blitzdj_handle* handle)
    {
        guarded(handle, [](BlitzDJ& dj) { dj.stop(); return 0; }, 0);
    }

    int blitzdj_is_auto_dj_running(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.isRunning() ? 1 : 0; }, 0);
    }

    void blitzdj_set_search_query(blitzdj_handle* handle, const char* query)
    {
        const auto text = safe(query);
        guarded(handle, [&](BlitzDJ& dj) { dj.setSearchQuery(text); return 0; }, 0);
    }

    char* blitzdj_search_query(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return duplicate(dj.getSearchQuery()); }, nullptr);
    }

    int blitzdj_queue_recommendations(blitzdj_handle* handle, int count)
    {
        const auto amount = static_cast<std::size_t>(count > 0 ? count : 1);
        return guarded(handle, [=](BlitzDJ& dj) { return dj.queueRecommendedTracks(amount) ? 1 : 0; }, 0);
    }

    void blitzdj_add_favorite_artist(blitzdj_handle* handle, const char* artist)
    {
        const auto name = safe(artist);
        guarded(handle, [&](BlitzDJ& dj) { dj.addFavoriteArtist(name); return 0; }, 0);
    }

    void blitzdj_add_favorite_track(blitzdj_handle* handle, const char* track_id)
    {
        const auto id = safe(track_id);
        guarded(handle, [&](BlitzDJ& dj) { dj.addFavoriteTrack(id); return 0; }, 0);
    }

    int blitzdj_set_source(blitzdj_handle* handle, const char* source)
    {
        const auto value = safe(source);

        return guarded(handle, [&](BlitzDJ& dj)
        {
            if (value == "local")
            {
                dj.setSource(PlaybackSource::Local);
                return 1;
            }

            if (value == "spotify")
            {
                dj.setSource(PlaybackSource::Spotify);
                return 1;
            }

            return 0;
        }, 0);
    }

    char* blitzdj_source(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return duplicate(dj.isLocal() ? "local" : "spotify"); }, nullptr);
    }

    int blitzdj_is_ready(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.isReady() ? 1 : 0; }, 0);
    }

    int blitzdj_local_scan(blitzdj_handle* handle, const char* folder)
    {
        const auto path = safe(folder);
        return guarded(handle, [&](BlitzDJ& dj) { return static_cast<int>(dj.local().scanFolder(path)); }, -1);
    }

    int blitzdj_local_set_library_json(blitzdj_handle* handle, const char* tracks_json)
    {
        const auto text = safe(tracks_json);

        return guarded(handle, [&](BlitzDJ& dj)
        {
            const Json data = Json::parse(text, nullptr, false);

            if (!data.is_array())
            {
                return -1;
            }

            std::vector<SpotifyTrack> tracks;
            tracks.reserve(data.size());

            for (const auto& item : data)
            {
                if (!item.is_object())
                {
                    continue;
                }

                const auto path = item.value("path", std::string());

                if (path.empty() || !blitzdj::isSupportedAudioFile(path))
                {
                    continue;
                }

                tracks.push_back(blitzdj::makeLocalTrack(
                    path,
                    item.value("title", std::string()),
                    item.value("artist", std::string()),
                    item.value("album", std::string()),
                    item.value("duration_ms", 0)
                ));
            }

            const auto count = static_cast<int>(tracks.size());
            dj.local().setLibrary(std::move(tracks));
            return count;
        }, -1);
    }

    char* blitzdj_local_library_json(blitzdj_handle* handle, int limit)
    {
        return guarded(handle, [=](BlitzDJ& dj)
        {
            auto tracks = dj.local().getLibrary();

            if (limit > 0 && tracks.size() > static_cast<std::size_t>(limit))
            {
                tracks.resize(static_cast<std::size_t>(limit));
            }

            return duplicate(tracksJson(tracks).dump(-1, ' ', false, Json::error_handler_t::replace));
        }, nullptr);
    }

    int blitzdj_local_track_count(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return static_cast<int>(dj.local().librarySize()); }, 0);
    }

    void blitzdj_set_crossfade(blitzdj_handle* handle, int milliseconds)
    {
        guarded(handle, [=](BlitzDJ& dj) { dj.local().setCrossfade(milliseconds); return 0; }, 0);
    }

    int blitzdj_crossfade(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.local().getCrossfade(); }, 0);
    }

    void blitzdj_set_announcements(blitzdj_handle* handle, int enabled)
    {
        guarded(handle, [=](BlitzDJ& dj) { dj.setAnnouncements(enabled != 0); return 0; }, 0);
    }

    int blitzdj_announcements_enabled(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.announcementsEnabled() ? 1 : 0; }, 0);
    }

    void blitzdj_set_announcement_frequency(blitzdj_handle* handle, int every_tracks)
    {
        guarded(handle, [=](BlitzDJ& dj) { dj.setAnnouncementFrequency(every_tracks); return 0; }, 0);
    }

    int blitzdj_announcement_frequency(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.getAnnouncementFrequency(); }, 1);
    }

    void blitzdj_set_announcement_language(blitzdj_handle* handle, const char* language)
    {
        const auto value = safe(language);
        guarded(handle, [&](BlitzDJ& dj) { dj.setAnnouncementLanguage(value); return 0; }, 0);
    }

    char* blitzdj_voice_status_json(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj)
        {
            const Json status = {
                {"state", blitzdj::voiceStateName(dj.getVoiceState())},
                {"error", dj.getVoiceError()},
                {"available", blitzdj::VoiceEngine::runtimeAvailable()},
                {"enabled", dj.announcementsEnabled()},
                {"frequency", dj.getAnnouncementFrequency()},
                {"language", dj.getAnnouncementLanguage()},
                {"normalize", dj.local().isNormalizeEnabled()},
                {"target_loudness", dj.local().getTargetLoudness()}
            };

            return duplicate(status.dump(-1, ' ', false, Json::error_handler_t::replace));
        }, nullptr);
    }

    int blitzdj_preview_voice(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.previewVoice() ? 1 : 0; }, 0);
    }

    void blitzdj_set_normalize(blitzdj_handle* handle, int enabled)
    {
        guarded(handle, [=](BlitzDJ& dj) { dj.local().setNormalize(enabled != 0); return 0; }, 0);
    }

    int blitzdj_normalize_enabled(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.local().isNormalizeEnabled() ? 1 : 0; }, 0);
    }

    void blitzdj_set_target_loudness(blitzdj_handle* handle, double lufs)
    {
        guarded(handle, [=](BlitzDJ& dj) { dj.local().setTargetLoudness(lufs); return 0; }, 0);
    }

    double blitzdj_target_loudness(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return dj.local().getTargetLoudness(); }, -14.0);
    }

    char* blitzdj_last_error(blitzdj_handle* handle)
    {
        return guarded(handle, [](BlitzDJ& dj) { return duplicate(dj.getLastError()); }, nullptr);
    }

    void blitzdj_free_string(char* value)
    {
        std::free(value);
    }
}
