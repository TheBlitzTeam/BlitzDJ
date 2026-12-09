#include "BlitzAI.hpp"
#include "BlitzDJ.hpp"
#include "BlitzDJBridge.h"
#include "BlitzSpotify.hpp"
#include "Crypto.hpp"
#include "LocalDJ.hpp"
#include "LocalLibrary.hpp"
#include "TrackAnalysis.hpp"
#include "Announcer.hpp"
#include "VoiceEngine.hpp"
#include "voice/Archive.hpp"

#include <bzlib.h>
#include "OAuthCallbackServer.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iterator>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace blitzdj;

namespace
{
    int failures = 0;

    void check(bool condition, const std::string& name)
    {
        if (!condition)
        {
            ++failures;
            std::cerr << "FAILED: " << name << "\n";
        }
    }

    std::string hex(const std::array<std::uint8_t, 32>& digest)
    {
        std::ostringstream out;

        for (auto byte : digest)
        {
            char buffer[3];
            std::snprintf(buffer, sizeof(buffer), "%02x", byte);
            out << buffer;
        }

        return out.str();
    }

    class FakeHttpClient final : public HttpClient
    {
    public:
        using Handler = std::function<HttpResponse(const HttpRequest&)>;

        explicit FakeHttpClient(std::vector<HttpRequest>& log, Handler handler)
            : log_(log),
              handler_(std::move(handler))
        {
        }

        HttpResponse send(const HttpRequest& request) override
        {
            log_.push_back(request);
            return handler_(request);
        }

    private:
        std::vector<HttpRequest>& log_;
        Handler handler_;
    };

    std::string queryValue(const std::string& url, const std::string& key)
    {
        const auto start = url.find(key + "=");

        if (start == std::string::npos)
        {
            return {};
        }

        const auto valueStart = start + key.size() + 1;
        const auto end = url.find('&', valueStart);
        return BlitzSpotify::urlDecode(url.substr(valueStart, end == std::string::npos ? std::string::npos : end - valueStart));
    }

    void connect(BlitzSpotify& spotify, std::vector<HttpRequest>& log, FakeHttpClient::Handler handler, const std::string& scope)
    {
        spotify.setHttpClient(std::make_unique<FakeHttpClient>(log, std::move(handler)));
        spotify.initialize();

        SpotifyTokens tokens;
        tokens.accessToken = "access";
        tokens.refreshToken = "refresh";
        tokens.scope = scope;
        tokens.expiresAt = std::chrono::system_clock::now() + std::chrono::hours(1);
        spotify.setTokens(tokens);
    }

    void testPlayerRecovery()
    {
        std::vector<HttpRequest> log;
        bool transferred = false;

        auto handler = [&](const HttpRequest& request)
        {
            HttpResponse response;

            if (request.url.find("device_id=old") != std::string::npos)
            {
                response.statusCode = 404;
                response.body = R"({"error":{"status":404,"message":"Device not found"}})";
            }
            else if (request.url.find("/me/player/next") != std::string::npos)
            {
                response.statusCode = 204;
            }
            else if (request.url.find("/me/player/devices") != std::string::npos)
            {
                response.statusCode = 200;
                response.body = R"({"devices":[
                    {"id":"tv","name":"TV","type":"TV","is_active":false,"is_restricted":true},
                    {"id":"speaker","name":"Speaker","type":"Speaker","is_active":false},
                    {"id":"phone","name":"Phone","type":"Smartphone","is_active":false}
                ]})";
            }
            else if (request.method == "PUT" && request.url.find("/me/player/play") != std::string::npos)
            {
                response.statusCode = transferred ? 204 : 404;

                if (!transferred)
                {
                    response.body = R"({"error":{"status":404,"message":"Player command failed: No active device found","reason":"NO_ACTIVE_DEVICE"}})";
                }
            }
            else if (request.method == "PUT" && request.url.size() >= 10 && request.url.compare(request.url.size() - 10, 10, "/me/player") == 0)
            {
                transferred = request.body.find("\"phone\"") != std::string::npos;
                response.statusCode = 204;
            }
            else if (request.url.find("/search") != std::string::npos)
            {
                response.statusCode = 200;
                response.body = R"({"tracks":{"items":[]}})";
            }
            else
            {
                response.statusCode = 500;
            }

            return response;
        };

        BlitzSpotify spotify("client", "blitzdj://callback");
        connect(spotify, log, handler, "user-read-private user-top-read");

        check(spotify.hasScope("user-top-read"), "scope granted");
        check(!spotify.hasScope("user-read-recently-played"), "scope missing");
        check(spotify.getRecentlyPlayed().empty() && log.empty(), "missing scope skips request");

        spotify.setDevice("old");
        check(spotify.nextTrack(), "stale device falls back");
        check(spotify.getDevice().empty(), "stale device cleared");

        check(spotify.play(), "inactive device activated");
        check(transferred, "smartphone preferred over speaker and restricted tv");
        check(spotify.getDevice() == "phone", "activated device stored");

        spotify.searchTracks("abc");
        check(log.back().url.find("market=from_token") != std::string::npos, "search uses user market");
    }

    void testRateLimit()
    {
        std::vector<HttpRequest> log;

        auto handler = [](const HttpRequest&)
        {
            HttpResponse response;
            response.statusCode = 429;
            response.retryAfterSeconds = 120;
            return response;
        };

        BlitzSpotify spotify("client", "blitzdj://callback");
        connect(spotify, log, handler, "");

        check(spotify.getDevices().empty(), "rate limited request fails");
        check(log.size() == 1, "long retry-after is not retried inline");
        check(spotify.isRateLimited(), "rate limit remembered");
        check(spotify.getLastError().find("120 seconds") != std::string::npos, "rate limit message has wait");

        spotify.getDevices();
        check(log.size() == 1, "requests blocked while rate limited");
        check(spotify.getLastStatusCode() == 429, "blocked request reports 429");
    }

    void testSongDedupe()
    {
        BlitzAI ai;
        ai.setRandomSeed(7);

        auto make = [](const std::string& id, const std::string& name, const std::string& artist)
        {
            SpotifyTrack track;
            track.id = id;
            track.uri = "spotify:track:" + id;
            track.name = name;
            track.artist = artist;
            track.artists = {artist};
            return track;
        };

        const std::vector<SpotifyTrack> candidates{
            make("a", "Midnight City", "M83"),
            make("b", "Midnight City - Remastered 2021", "M83"),
            make("c", "Midnight City (Live)", "Other"),
            make("d", "Wait", "M83")
        };

        check(BlitzAI::songKey(candidates[0]) == BlitzAI::songKey(candidates[1]), "versions share song key");
        check(ai.rankTracks(candidates).size() == 3, "versions deduplicated");

        ai.recordPlayed(candidates[1]);
        const auto ranked = ai.rankTracks(candidates);
        check(ranked.size() == 2, "played song excludes other versions");

        ai.setSeedArtists({"other"});
        check(ai.scoreTrack(candidates[2]) > ai.scoreTrack(candidates[3]), "seed artist boosted");
    }

    void testCrypto()
    {
        check(hex(crypto::sha256("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 empty");
        check(hex(crypto::sha256("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 abc");
        check(hex(crypto::sha256(std::string(1000000, 'a'))) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "sha256 million");
        check(hex(crypto::sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "sha256 two blocks");

        const std::string text = "BlitzDJ?";
        check(crypto::base64Url(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()) == "QmxpdHpESj8", "base64url");
        check(crypto::randomBytes(32).size() == 32, "random bytes");
    }

    void testAuthenticationFlow()
    {
        const auto sessionPath = (std::filesystem::temp_directory_path() / "blitzdj-test" / "session.json").string();
        std::filesystem::remove_all(std::filesystem::path(sessionPath).parent_path());

        std::vector<HttpRequest> log;
        int playbackCalls = 0;

        auto handler = [&](const HttpRequest& request)
        {
            HttpResponse response;

            if (request.url.find("/api/token") != std::string::npos)
            {
                response.statusCode = 200;
                response.body = R"({"access_token":"access","refresh_token":"refresh","token_type":"Bearer","expires_in":3600})";
            }
            else if (request.url.find("/me/player/next") != std::string::npos)
            {
                ++playbackCalls;
                response.statusCode = playbackCalls == 1 ? 401 : 204;
            }
            else if (request.url.find("/me/player/pause") != std::string::npos)
            {
                response.statusCode = 404;
                response.body = R"({"error":{"status":404,"message":"Player command failed: No active device found","reason":"NO_ACTIVE_DEVICE"}})";
            }
            else if (request.url.find("/me/player/next") == std::string::npos && request.url.find("/me/player/shuffle") != std::string::npos)
            {
                response.statusCode = 403;
                response.body = "Check settings on developer.spotify.com/dashboard, the user may not be registered.";
            }
            else if (request.url.find("/me/player/volume") != std::string::npos)
            {
                response.statusCode = 502;
                response.body = "<html>Bad Gateway</html>";
            }
            else if (request.url.find("/search") != std::string::npos)
            {
                response.statusCode = 200;
                response.body = R"({"tracks":{"items":[
                    {"id":"a","uri":"spotify:track:a","name":"Song A","duration_ms":1000,"artists":[{"name":"Artist One"}],"album":{"name":"X","images":[{"url":"img"}]}},
                    {"id":"b","uri":"spotify:track:b","name":"Song B","duration_ms":2000,"artists":[{"name":"Artist Two"},{"name":"Artist Three"}],"album":{"name":"Y"}}
                ]}})";
            }
            else
            {
                response.statusCode = 404;
                response.body = R"({"error":{"status":404,"message":"Not found"}})";
            }

            return response;
        };

        BlitzSpotify spotify("client", "blitzdj://callback");
        spotify.setHttpClient(std::make_unique<FakeHttpClient>(log, handler));
        spotify.setSessionPath(sessionPath);

        check(spotify.initialize(), "initialize");
        check(!spotify.isAuthenticated(), "not authenticated before login");

        const auto url = spotify.generateAuthorizationUrl();
        check(url.find("code_challenge_method=S256") != std::string::npos, "pkce in url");
        check(url.find("redirect_uri=blitzdj%3A%2F%2Fcallback") != std::string::npos, "redirect encoded");

        const auto state = queryValue(url, "state");
        check(!state.empty(), "state present");

        check(!spotify.handleRedirect("blitzdj://callback?code=abc&state=wrong"), "wrong state rejected");
        check(!spotify.handleRedirect("blitzdj://callback?error=access_denied&state=" + state), "denied rejected");

        BlitzSpotify restored("client", "blitzdj://callback");
        restored.setHttpClient(std::make_unique<FakeHttpClient>(log, handler));
        restored.setSessionPath(sessionPath);
        restored.initialize();
        restored.loadSession();

        check(restored.handleRedirect("blitzdj://callback?code=abc&state=" + BlitzSpotify::urlEncode(state)), "pending login survives restart");
        check(restored.isAuthenticated(), "authenticated after redirect");
        check(log.back().body.find("code_verifier=") != std::string::npos, "verifier sent");

        check(restored.nextTrack(), "401 triggers refresh and retry");
        check(playbackCalls == 2, "request retried once");

        const auto tracks = restored.searchTracks("test query", 50, 20);
        check(tracks.size() == 2, "search parsed");
        check(log.back().url.find("limit=10") != std::string::npos, "search limit clamped");
        check(log.back().url.find("offset=20") != std::string::npos, "search offset sent");
        check(tracks.size() == 2 && tracks[1].artist == "Artist Two, Artist Three", "artists joined");
        check(tracks.size() == 2 && tracks[0].imageUrl == "img", "image parsed");

        BlitzSpotify loaded("client", "blitzdj://callback");
        loaded.setSessionPath(sessionPath);
        check(loaded.loadSession(), "session reload");
        check(loaded.getTokens().refreshToken == "refresh", "refresh token persisted");

        BlitzSpotify otherClient("other", "blitzdj://callback");
        otherClient.setSessionPath(sessionPath);
        check(!otherClient.loadSession(), "session ignored for other client");

        check(!restored.getTrack("missing").has_value(), "404 handled");
        check(restored.getLastError() == "Not found (HTTP 404, GET /tracks/missing)", "api error message");

        std::vector<std::string> logged;
        restored.setErrorLogger([&logged](const std::string& entry) { logged.push_back(entry); });

        check(!restored.pause(), "pause without device fails");
        check(restored.getLastError().rfind("No active Spotify device.", 0) == 0, "no device message");
        check(restored.getLastError().find("PUT /me/player/pause") != std::string::npos, "error has endpoint");

        check(!restored.setShuffle(true), "unregistered user fails");
        check(restored.getLastError().find("User Management") != std::string::npos, "unregistered user message");

        check(!restored.setVolume(40), "volume gateway error fails");
        check(restored.getLastError().find("HTTP 502") != std::string::npos, "error has status");
        check(!logged.empty() && logged.back().find("Bad Gateway") != std::string::npos, "error body logged");

        restored.logout();
        check(!std::filesystem::exists(sessionPath), "logout removes session");
    }

    void testAI()
    {
        BlitzAI ai;
        ai.setRandomSeed(42);
        ai.addFavoriteArtist("  Artist Three ");

        std::vector<SpotifyTrack> candidates;

        for (int i = 0; i < 6; ++i)
        {
            SpotifyTrack track;
            track.id = "t" + std::to_string(i);
            track.uri = "spotify:track:" + track.id;
            track.artist = i == 3 ? "Artist Two, Artist Three" : "Artist " + std::to_string(i % 2);
            candidates.push_back(track);
        }

        candidates.push_back(candidates.front());

        const auto ranked = ai.rankTracks(candidates);
        check(ranked.size() == 6, "duplicates removed");
        check(!ranked.empty() && ranked.front().id == "t3", "favorite featured artist ranked first");

        const auto selected = ai.selectTracks(candidates, 3);
        check(selected.size() == 3, "selected count");

        ai.markQueued(candidates[0]);
        check(ai.isQueued("t0"), "queued tracked");
        check(ai.rankTracks(candidates).size() == 5, "queued excluded");

        ai.recordPlayed(candidates[0]);
        check(!ai.isQueued("t0") && ai.hasPlayed("t0"), "played moves from queue to history");
    }

    void testDJCandidates()
    {
        std::vector<HttpRequest> log;
        int searches = 0;
        std::vector<std::string> queued;

        auto handler = [&](const HttpRequest& request)
        {
            HttpResponse response;
            response.statusCode = 200;

            if (request.url.find("/search") != std::string::npos)
            {
                ++searches;
                Json items = Json::array();

                for (int i = 0; i < 10; ++i)
                {
                    items.push_back({
                        {"id", "t" + std::to_string(i)},
                        {"uri", "spotify:track:t" + std::to_string(i)},
                        {"name", "Song " + std::to_string(i)},
                        {"artists", Json::array({Json{{"name", "Artist " + std::to_string(i)}}})}
                    });
                }

                response.body = Json{{"tracks", {{"items", items}}}}.dump();
            }
            else if (request.method == "GET" && request.url.find("/me/player/queue") != std::string::npos)
            {
                response.body = R"({"queue":[{"type":"track","id":"t0","uri":"spotify:track:t0","name":"Song 0","artists":[{"name":"Artist 0"}]}]})";
            }
            else if (request.method == "POST" && request.url.find("/me/player/queue") != std::string::npos)
            {
                queued.push_back(request.url);
                response.statusCode = 204;
            }
            else
            {
                response.statusCode = 404;
            }

            return response;
        };

        BlitzDJConfig config;
        config.clientId = "client";
        config.searchQuery = "lofi";
        config.artistMix = 0.0;
        config.useListeningHistory = false;

        BlitzDJ dj(config);
        connect(dj.spotify(), log, handler, "");

        check(dj.queueRecommendedTracks(2), "dj queues tracks");
        const int firstSearches = searches;
        check(dj.queueRecommendedTracks(2), "dj queues again");
        check(searches == firstSearches, "candidate pool reused");
        check(queued.size() == 4, "four tracks queued");

        bool queuedExisting = false;

        for (const auto& url : queued)
        {
            if (url.find("t0") != std::string::npos && url.find("t0") + 2 == url.size())
            {
                queuedExisting = true;
            }
        }

        check(!queuedExisting, "tracks already in spotify queue skipped");
    }

    void testLearning()
    {
        BlitzAI ai;

        SpotifyTrack loved;
        loved.id = "l";
        loved.uri = "spotify:track:l";
        loved.name = "Loved";
        loved.artists = {"Loved Artist"};
        loved.artist = "Loved Artist";

        SpotifyTrack skipped = loved;
        skipped.id = "s";
        skipped.uri = "spotify:track:s";
        skipped.name = "Skipped";
        skipped.artists = {"Skipped Artist"};
        skipped.artist = "Skipped Artist";

        const double before = ai.scoreTrack(skipped);

        ai.recordSkip(skipped);
        ai.recordSkip(skipped);
        ai.recordCompleted(loved);

        check(ai.scoreTrack(skipped) < before, "skips lower artist score");
        check(ai.scoreTrack(loved) > ai.scoreTrack(skipped), "completed artist beats skipped artist");
        check(ai.getArtistAffinity("SKIPPED ARTIST") < 0.0, "affinity lookup normalized");

        BlitzAI restored;
        restored.importProfile(ai.exportProfile());
        check(restored.getArtistAffinity("loved artist") > 0.0, "profile round trip");

        restored.importProfile(Json::array());
        check(restored.getArtistAffinity("loved artist") == 0.0, "invalid profile clears affinity");
    }

    void testAdvancedLearning()
    {
        auto make = [](const std::string& id, const std::string& artist)
        {
            SpotifyTrack track;
            track.id = id;
            track.uri = "spotify:track:" + id;
            track.name = "Song " + id;
            track.artist = artist;
            track.artists = {artist};
            return track;
        };

        BlitzAIConfig config;
        config.hourOverride = 8;
        config.explorationWeight = 0.0;

        BlitzAI ai(config);

        ai.recordPlayed(make("a1", "Alpha"));
        const auto next = ai.selectTracks({make("a2", "Alpha"), make("b1", "Bravo")}, 1);
        check(next.size() == 1 && next.front().id == "b1", "same artist not picked back to back");

        ai.clearHistory();
        ai.recordCompleted(make("a1", "Alpha"));
        ai.recordCompleted(make("c1", "Charlie"));
        check(ai.getFollowUpArtists("ALPHA") == std::vector<std::string>{"charlie"}, "transition learned");
        check(ai.getFollowUpArtists("charlie").empty(), "transition has direction");

        const double morning = ai.scoreTrack(make("c2", "Charlie"));
        config.hourOverride = 23;
        ai.setConfig(config);
        check(morning > ai.scoreTrack(make("c2", "Charlie")), "time of day preference");

        ai.recordSkip(make("d1", "Delta"), 0.0);
        check(ai.scoreTrack(make("d1", "Delta")) < ai.scoreTrack(make("d2", "Delta")), "skipped song ranks below same artist");

        BlitzAI early(config);
        BlitzAI late(config);
        early.recordSkip(make("e1", "Echo"), 0.0);
        late.recordSkip(make("e1", "Echo"), 0.45);
        check(early.getArtistAffinity("Echo") < late.getArtistAffinity("Echo"), "earlier skip weighs more");

        BlitzAI restored(config);
        restored.importProfile(ai.exportProfile());
        check(restored.exportProfile() == ai.exportProfile(), "full profile round trip");

        restored.importProfile(Json{{"version", 1}, {"affinity", {{"alpha", 1.0}}}});
        check(restored.getArtistAffinity("alpha") == 1.0, "version 1 profile still loads");

        restored.importProfile(Json{{"songs", 3}, {"periods", "x"}, {"transitions", {{"a", 1}}}, {"observations", {{"a", -1}}}});
        check(restored.getFollowUpArtists("a").empty(), "malformed profile ignored");
    }

    void testDJPrefetchAndLearning()
    {
        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-dj-test";
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);

        std::vector<HttpRequest> log;
        int searches = 0;
        int queued = 0;
        std::string trackId = "now";
        int progress = 0;

        auto handler = [&](const HttpRequest& request)
        {
            HttpResponse response;
            response.statusCode = 200;

            if (request.url.find("/search") != std::string::npos)
            {
                ++searches;
                Json items = Json::array();

                for (int i = 0; i < 10; ++i)
                {
                    items.push_back({
                        {"id", "c" + std::to_string(i)},
                        {"uri", "spotify:track:c" + std::to_string(i)},
                        {"name", "Candidate " + std::to_string(i)},
                        {"artists", Json::array({Json{{"name", "Band " + std::to_string(i)}}})}
                    });
                }

                response.body = Json{{"tracks", {{"items", items}}}}.dump();
            }
            else if (request.method == "GET" && request.url.find("/me/player/queue") != std::string::npos)
            {
                response.body = R"({"queue":[]})";
            }
            else if (request.method == "POST" && request.url.find("/me/player/queue") != std::string::npos)
            {
                ++queued;
                response.statusCode = 204;
            }
            else if (request.method == "GET" && request.url.find("/me/player?") != std::string::npos)
            {
                response.body = Json{
                    {"is_playing", true},
                    {"progress_ms", progress},
                    {"item", {
                        {"type", "track"},
                        {"id", trackId},
                        {"uri", "spotify:track:" + trackId},
                        {"name", "Now " + trackId},
                        {"duration_ms", 200000},
                        {"artists", Json::array({Json{{"name", "Current Artist"}}})}
                    }}
                }.dump();
            }
            else
            {
                response.statusCode = 404;
            }

            return response;
        };

        BlitzDJConfig config;
        config.clientId = "client";
        config.sessionPath = (directory / "session.json").string();
        config.artistMix = 0.0;
        config.useListeningHistory = false;

        BlitzDJ dj(config);
        connect(dj.spotify(), log, handler, "");

        dj.update();
        check(dj.getUpNext().has_value(), "next track prepared early");
        const int searchesAfterPrepare = searches;
        check(searchesAfterPrepare > 0 && queued == 0, "prepare searches without queueing");

        progress = 180000;
        dj.update();
        check(queued == 1, "prepared track queued at threshold");
        check(searches == searchesAfterPrepare, "queueing reuses prepared pick");

        trackId = "next";
        progress = 1000;
        dj.update();
        check(dj.ai().getArtistAffinity("Current Artist") > 0.0, "completed track rewards artist");
        check(std::filesystem::exists(directory / "session.profile.json"), "profile saved");

        trackId = "after";
        progress = 0;
        dj.update();
        check(dj.ai().getArtistAffinity("Current Artist") < 0.0, "early track change counts as skip");

        BlitzDJ reloaded(config);
        reloaded.spotify().setHttpClient(std::make_unique<FakeHttpClient>(log, handler));
        reloaded.initialize();
        check(reloaded.ai().getArtistAffinity("Current Artist") != 0.0, "profile loaded on start");

        std::filesystem::remove_all(directory);
    }

    void testConcurrentRequests()
    {
        std::vector<HttpRequest> log;

        auto handler = [](const HttpRequest& request)
        {
            HttpResponse response;
            response.statusCode = request.url.find("/me/player/next") != std::string::npos ? 204 : 200;
            response.body = request.url.find("/search") != std::string::npos ? R"({"tracks":{"items":[]}})" : "";
            return response;
        };

        BlitzSpotify spotify("client", "blitzdj://callback");
        connect(spotify, log, handler, "");

        std::vector<std::thread> threads;
        std::atomic<int> successes{0};

        for (int i = 0; i < 8; ++i)
        {
            threads.emplace_back([&spotify, &successes, i]
            {
                if (i % 2 == 0 ? spotify.nextTrack() : (spotify.searchTracks("x"), true))
                {
                    ++successes;
                }
            });
        }

        for (auto& thread : threads)
        {
            thread.join();
        }

        check(successes.load() == 8, "concurrent requests complete");
        check(log.size() == 8, "each concurrent request sent once");
    }

    void writeLittle(std::ofstream& file, std::uint32_t value, int bytes)
    {
        for (int i = 0; i < bytes; ++i)
        {
            file.put(static_cast<char>((value >> (8 * i)) & 0xFF));
        }
    }

    void writeWav(const std::filesystem::path& path, int milliseconds, double frequency, const std::string& title, const std::string& artist)
    {
        const std::uint32_t sampleRate = 48000;
        const std::uint32_t samples = sampleRate * static_cast<std::uint32_t>(milliseconds) / 1000;
        const std::uint32_t dataSize = samples * 2;

        std::string info = "INFO";

        auto addInfo = [&info](const std::string& key, std::string value)
        {
            value.push_back('\0');

            if (value.size() % 2 != 0)
            {
                value.push_back('\0');
            }

            info += key;

            for (int i = 0; i < 4; ++i)
            {
                info.push_back(static_cast<char>((value.size() >> (8 * i)) & 0xFF));
            }

            info += value;
        };

        addInfo("INAM", title);
        addInfo("IART", artist);

        std::ofstream file(path, std::ios::binary);
        file.write("RIFF", 4);
        writeLittle(file, static_cast<std::uint32_t>(4 + 8 + 16 + 8 + info.size() + 8 + dataSize), 4);
        file.write("WAVE", 4);
        file.write("fmt ", 4);
        writeLittle(file, 16, 4);
        writeLittle(file, 1, 2);
        writeLittle(file, 1, 2);
        writeLittle(file, sampleRate, 4);
        writeLittle(file, sampleRate * 2, 4);
        writeLittle(file, 2, 2);
        writeLittle(file, 16, 2);
        file.write("LIST", 4);
        writeLittle(file, static_cast<std::uint32_t>(info.size()), 4);
        file.write(info.data(), static_cast<std::streamsize>(info.size()));
        file.write("data", 4);
        writeLittle(file, dataSize, 4);

        for (std::uint32_t i = 0; i < samples; ++i)
        {
            const auto value = static_cast<std::int16_t>(std::sin(2.0 * 3.14159265358979 * frequency * i / sampleRate) * 8000.0);
            writeLittle(file, static_cast<std::uint16_t>(value), 2);
        }
    }

    void testLocalLibrary()
    {
        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-library-test";
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory / "Album");

        writeWav(directory / "Album" / "01 - intro.wav", 500, 440.0, "Intro Song", "Wave Band");

        {
            std::ofstream mp3(directory / "tagged.mp3", std::ios::binary);
            std::string frames;

            auto frame = [&frames](const std::string& id, const std::string& text)
            {
                const std::string body = std::string(1, '\x03') + text;
                frames += id;
                frames.push_back(0);
                frames.push_back(0);
                frames.push_back(0);
                frames.push_back(static_cast<char>(body.size()));
                frames.push_back(0);
                frames.push_back(0);
                frames += body;
            };

            frame("TIT2", "Canção Teste");
            frame("TPE1", std::string("Artista Um") + '\0' + "Artista Dois");
            frame("TALB", "Disco");

            const auto size = static_cast<std::uint32_t>(frames.size());
            mp3.write("ID3\x04\x00\x00", 6);
            mp3.put(static_cast<char>((size >> 21) & 0x7F));
            mp3.put(static_cast<char>((size >> 14) & 0x7F));
            mp3.put(static_cast<char>((size >> 7) & 0x7F));
            mp3.put(static_cast<char>(size & 0x7F));
            mp3 << frames << "not audio";
        }

        {
            std::ofstream flac(directory / "Someone - Flac Song.flac", std::ios::binary);
            flac.write("fLaC", 4);

            const unsigned char streamInfo[18] = {0, 16, 0, 16, 0, 0, 0, 0, 0, 0, 0x0B, 0xB8, 0x00, 0x00, 0x00, 0x15, 0xF9, 0x00};
            flac.put(0);
            flac.put(0);
            flac.put(0);
            flac.put(18);
            flac.write(reinterpret_cast<const char*>(streamInfo), 18);

            std::string comments;
            auto little = [&comments](std::uint32_t value)
            {
                for (int i = 0; i < 4; ++i)
                {
                    comments.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
                }
            };

            little(6);
            comments += "vendor";
            little(1);
            little(14);
            comments += "ALBUM=FlacDisc";

            flac.put(static_cast<char>(0x84));
            flac.put(0);
            flac.put(0);
            flac.put(static_cast<char>(comments.size()));
            flac << comments;
        }

        std::ofstream(directory / "notes.txt") << "skip";

        const auto tracks = scanLocalFolder(directory.string());
        check(tracks.size() == 3, "scan finds supported audio files only");

        const SpotifyTrack* wav = nullptr;
        const SpotifyTrack* mp3 = nullptr;
        const SpotifyTrack* flac = nullptr;

        for (const auto& track : tracks)
        {
            const auto path = localTrackPath(track.uri);

            if (path.find(".wav") != std::string::npos) wav = &track;
            if (path.find(".mp3") != std::string::npos) mp3 = &track;
            if (path.find(".flac") != std::string::npos) flac = &track;
        }

        check(wav && wav->name == "Intro Song" && wav->artist == "Wave Band", "wav info tags read");
        check(wav && std::abs(wav->durationMs - 500) <= 1, "wav duration read");
        check(mp3 && mp3->name == "Canção Teste", "id3 utf8 title read");
        check(mp3 && mp3->artists.size() == 2 && mp3->artist == "Artista Um, Artista Dois", "id3 multiple artists read");
        check(mp3 && mp3->album == "Disco", "id3 album read");
        check(flac && flac->name == "Flac Song" && flac->artist == "Someone", "filename fallback for title and artist");
        check(flac && flac->album == "FlacDisc", "flac vorbis comment read");
        check(flac && flac->durationMs == 30000, "flac duration from stream info");
        check(wav && isLocalTrackUri(wav->uri) && wav->id.rfind("local-", 0) == 0, "local ids and uris");
        check(mp3 && matchesLocalFilter(*mp3, "artista disco") && !matchesLocalFilter(*mp3, "rock"), "local filter");

        std::filesystem::remove_all(directory);
    }

    float peakOf(const std::vector<float>& samples);

    void testLocalPlayback()
    {
        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-playback-test";
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);

        writeWav(directory / "a.wav", 2000, 440.0, "Alpha", "Artist A");
        writeWav(directory / "b.wav", 2000, 550.0, "Bravo", "Artist B");
        writeWav(directory / "c.wav", 2000, 660.0, "Charlie", "Artist C");
        std::ofstream(directory / "broken.mp3") << "not audio";
        std::ofstream(directory / "folder.jpg") << "art";

        LocalDJConfig config;
        config.noDevice = true;
        config.crossfadeMs = 500;
        config.autoDJ = false;
        config.profilePath = (directory / "profile.json").string();

        LocalDJ dj(config);
        check(dj.initialize(), "local engine starts without device");
        check(dj.scanFolder(directory.string()) == 4, "local library scanned");

        check(dj.playTrack(localTrackUri((directory / "a.wav").string())), "local play track");
        check(dj.getPlayback() && dj.getPlayback()->track.name == "Alpha", "local playback track");
        check(dj.getPlayback() && std::abs(dj.getPlayback()->durationMs - 2000) <= 5, "local duration from decoder");
        check(dj.getPlayback() && dj.getPlayback()->track.imageUrl == localTrackUri((directory / "folder.jpg").string()), "local playback has folder art");

        dj.renderOffline(500);
        auto playback = dj.getPlayback();
        check(playback && std::abs(playback->progressMs - 500) <= 30, "local progress advances");

        check(dj.pause(), "local pause");
        const auto tail = dj.renderOffline(120);
        check(peakOf(tail) > 0.001f, "pause fades instead of cutting");
        const auto held = dj.getPlayback();
        check(held && !dj.isPlaying() && held->progressMs - playback->progressMs <= 100, "pause stops after a short fade");
        const auto silence = dj.renderOffline(400);
        check(dj.getPlayback() && held && std::abs(dj.getPlayback()->progressMs - held->progressMs) <= 1, "paused progress holds");
        check(!silence.empty() && peakOf(silence) < 0.001f, "paused output is silent");
        check(dj.play(), "local resume");
        check(peakOf(dj.renderOffline(200)) > 0.05f, "sound is back after resume");
        check(dj.pause() && dj.play() && peakOf(dj.renderOffline(200)) > 0.05f, "quick pause and resume keeps sound");

        check(dj.seek(1000), "local seek");
        check(dj.getPlayback() && std::abs(dj.getPlayback()->progressMs - 1000) <= 30, "seek position");

        dj.renderOffline(600);
        check(dj.getPlayback() && dj.getPlayback()->track.name == "Bravo", "crossfade starts next track in order");
        check(dj.ai().getArtistAffinity("Artist A") > 0.0, "completed local track rewards artist");

        dj.renderOffline(200);
        check(dj.next(), "local next");
        check(dj.getPlayback() && dj.getPlayback()->track.name != "Bravo", "next switches track");
        check(dj.ai().getArtistAffinity("Artist B") < 0.0, "early local skip penalizes artist");
        check(std::filesystem::exists(directory / "profile.json"), "local profile saved");

        check(dj.previous(), "local previous");
        check(dj.getPlayback() && dj.getPlayback()->track.name == "Bravo", "previous returns to last track");

        check(dj.queueTrack(localTrackUri((directory / "c.wav").string())), "local queue");
        check(dj.getQueue().size() == 1, "local queue listed");
        check(dj.next() && dj.getPlayback()->track.name == "Charlie", "queued track plays next");
        check(dj.getQueue().empty(), "queue consumed");

        check(!dj.playTrack(localTrackUri((directory / "broken.mp3").string())), "broken file rejected");
        check(!dj.getLastError().empty(), "broken file error");
        check(dj.getPlayback() && dj.getPlayback()->track.name == "Charlie", "broken file keeps current track");

        dj.setCrossfade(0);
        check(dj.setRepeat("off"), "repeat off");
        dj.setLibrary({});
        dj.renderOffline(2500);
        check(!dj.hasTrack(), "playback stops at the end of the list");

        dj.scanFolder(directory.string());
        dj.setAutoDJ(true);
        check(dj.play(), "autodj local start");
        check(dj.getPlayback() && dj.getPlayback()->track.name != "broken", "autodj skips unreadable picks");
        check(dj.queueRecommended(2), "local recommendations queued");
        check(dj.getQueue().size() == 2, "two recommendations in queue");

        check(dj.setVolume(40) && dj.getVolume() == 40, "local volume");
        check(!dj.setVolume(140), "local volume range");

        dj.shutdown();

        BlitzDJConfig djConfig;
        djConfig.clientId = "client";
        djConfig.local.noDevice = true;

        BlitzDJ blitz(djConfig);
        check(!blitz.isReady(), "spotify source needs login");

        blitz.setSource(PlaybackSource::Local);
        check(blitz.isLocal() && blitz.isReady(), "local source works without login");
        check(blitz.local().initialize(), "local engine through dj");
        blitz.local().scanFolder(directory.string());

        check(blitz.play(), "dj routes play to local");
        check(blitz.getPlayback() && blitz.getPlayback()->device.id == "local", "dj playback is local");
        check(blitz.getDevices().size() == 1 && blitz.getDevices().front().type == "Local", "local device listed");
        check(blitz.start() && blitz.isRunning(), "local autodj through dj");
        blitz.stop();
        check(!blitz.isRunning(), "local autodj stops");
        check(blitz.search("charlie", 5).size() == 1, "dj routes search to local library");

        blitz.setSource(PlaybackSource::Spotify);
        check(!blitz.isLocal() && !blitz.local().isPlaying(), "switching to spotify pauses local music");

        auto* handle = blitzdj_create("client", "blitzdj://callback", "");
        check(blitzdj_set_source(handle, "local") == 1 && blitzdj_is_ready(handle) == 1, "bridge local source");
        check(blitzdj_set_source(handle, "vinyl") == 0, "bridge rejects unknown source");

        const auto library = R"([{"path":")" + (directory / "a.wav").generic_string() + R"(","title":"Phone Song","artist":"Phone Artist","duration_ms":2000},{"path":"/x/readme.txt"}])";
        check(blitzdj_local_set_library_json(handle, library.c_str()) == 1, "bridge library from json");
        check(blitzdj_local_track_count(handle) == 1, "bridge library count");

        char* json = blitzdj_local_library_json(handle, 0);
        check(json && std::string(json).find("Phone Artist") != std::string::npos, "bridge library json");
        blitzdj_free_string(json);

        char* source = blitzdj_source(handle);
        check(source && std::string(source) == "local", "bridge source name");
        blitzdj_free_string(source);

        blitzdj_set_crossfade(handle, 3000);
        check(blitzdj_crossfade(handle) == 3000, "bridge crossfade");
        blitzdj_destroy(handle);

        std::filesystem::remove_all(directory);
    }

    struct ToneSegment
    {
        int milliseconds = 0;
        double frequency = 440.0;
        double amplitude = 0.0;
    };

    void writeWavSegments(const std::filesystem::path& path, const std::vector<ToneSegment>& segments)
    {
        const std::uint32_t sampleRate = 48000;
        std::vector<std::int16_t> samples;

        for (const auto& segment : segments)
        {
            const auto count = sampleRate * static_cast<std::uint32_t>(segment.milliseconds) / 1000;

            for (std::uint32_t i = 0; i < count; ++i)
            {
                const double value = std::sin(2.0 * 3.14159265358979 * segment.frequency * i / sampleRate) * segment.amplitude;
                samples.push_back(static_cast<std::int16_t>(std::clamp(value, -1.0, 1.0) * 32767.0));
            }
        }

        const auto dataSize = static_cast<std::uint32_t>(samples.size() * 2);
        std::ofstream file(path, std::ios::binary);
        file.write("RIFF", 4);
        writeLittle(file, 36 + dataSize, 4);
        file.write("WAVEfmt ", 8);
        writeLittle(file, 16, 4);
        writeLittle(file, 1, 2);
        writeLittle(file, 1, 2);
        writeLittle(file, sampleRate, 4);
        writeLittle(file, sampleRate * 2, 4);
        writeLittle(file, 2, 2);
        writeLittle(file, 16, 2);
        file.write("data", 4);
        writeLittle(file, dataSize, 4);

        for (auto sample : samples)
        {
            writeLittle(file, static_cast<std::uint16_t>(sample), 2);
        }
    }

    double rms(const std::vector<float>& samples, std::size_t start, std::size_t count)
    {
        double sum = 0.0;
        const auto end = std::min(samples.size(), start + count);

        for (std::size_t i = start; i < end; ++i)
        {
            sum += static_cast<double>(samples[i]) * samples[i];
        }

        return end > start ? std::sqrt(sum / static_cast<double>(end - start)) : 0.0;
    }

    float peakOf(const std::vector<float>& samples)
    {
        float peak = 0.0f;

        for (float value : samples)
        {
            peak = std::max(peak, std::abs(value));
        }

        return peak;
    }

    void testAudioEngine()
    {
        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-audio-test";
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);

        writeWavSegments(directory / "alpha loud.wav", {{4000, 330.0, 0.9}});
        writeWavSegments(directory / "bravo quiet.wav", {{1000, 0.0, 0.0}, {3000, 523.0, 0.08}, {1500, 0.0, 0.0}});
        writeWavSegments(directory / "charlie loud.wav", {{4000, 392.0, 0.9}});

        const auto loud = analyzeTrack((directory / "alpha loud.wav").string());
        const auto quiet = analyzeTrack((directory / "bravo quiet.wav").string());

        check(loud.valid && quiet.valid, "tracks analyzed");
        check(std::abs(quiet.startMs - 1000) <= 60, "leading silence detected");
        check(std::abs(quiet.endMs - 4000) <= 60, "trailing silence detected");
        check(loud.gainDb < 0.0 && quiet.gainDb > 0.0, "loud tracks cut and quiet tracks boosted");
        check(std::abs((loud.loudnessDb + loud.gainDb) - (quiet.loudnessDb + quiet.gainDb)) < 1.5, "normalized loudness matches");

        LocalDJConfig config;
        config.noDevice = true;
        config.autoDJ = false;
        config.crossfadeMs = 1000;
        config.channels = 1;

        LocalDJ dj(config);
        check(dj.initialize(), "audio engine starts");
        dj.scanFolder(directory.string());

        std::vector<std::pair<std::string, std::string>> events;

        dj.setTrackListener([&events](const SpotifyTrack& track, const std::optional<SpotifyTrack>& upNext)
        {
            events.emplace_back(track.name, upNext ? upNext->name : std::string());
        });

        check(dj.play(), "audio engine plays");
        check(!events.empty() && events.back().first == "alpha loud" && events.back().second == "bravo quiet", "listener gets track and up next");
        check(dj.getUpNext() && dj.getUpNext()->name == "bravo quiet", "up next is planned");

        const auto first = dj.renderOffline(2500);
        check(peakOf(first) <= 0.95f, "limiter and gain keep loud track below full scale");

        const auto overlap = dj.renderOffline(1000);
        check(dj.getPlayback() && dj.getPlayback()->track.name == "bravo quiet", "crossfade starts up next");
        check(dj.getPlayback() && dj.getPlayback()->progressMs >= 1000, "leading silence skipped");

        const double before = rms(first, 2000 * 48, 400 * 48);
        const double middle = rms(overlap, 400 * 48, 200 * 48);
        check(middle > before * 0.85 && middle < before * 1.25, "equal power crossfade keeps level");

        dj.renderOffline(1500);
        const auto beforeVoice = dj.getMusicLevel();

        VoiceClip clip;
        clip.sampleRate = 22050;

        for (int i = 0; i < 22050; ++i)
        {
            clip.samples.push_back(static_cast<float>(std::sin(2.0 * 3.14159265358979 * 200.0 * i / 22050.0) * 0.8));
        }

        check(dj.playVoice(clip) && dj.isVoicePlaying(), "voice starts");
        const auto withVoice = dj.renderOffline(600);
        check(beforeVoice > 0.99f && dj.getMusicLevel() < 0.4f, "music ducks under the voice");
        check(peakOf(withVoice) <= 0.95f, "limiter keeps voice and music below full scale");
        check(peakOf(withVoice) <= 0.9f && dj.getLimiterReduction() <= 1.0f, "lookahead limiter holds the -1 db ceiling");

        dj.renderOffline(1800);
        check(!dj.isVoicePlaying() && dj.getMusicLevel() > 0.99f, "music level restores after the voice");

        const auto atTarget = dj.renderOffline(300);
        dj.setTargetLoudness(-20.0);
        dj.renderOffline(500);
        const auto quieter = dj.renderOffline(300);
        check(std::abs(gainToDecibels(rms(quieter, 0, quieter.size()) / rms(atTarget, 0, atTarget.size())) + 6.0) < 1.0, "music follows the target loudness");
        dj.setTargetLoudness(-14.0);
        dj.renderOffline(500);

        check(dj.getPlayback() && dj.getPlayback()->track.name == "charlie loud", "trailing silence starts next track early");

        dj.shutdown();
        std::filesystem::remove_all(directory);
    }

    void tarEntry(std::string& tar, const std::string& name, char type, const std::string& data)
    {
        std::string header(512, '\0');
        std::copy(name.begin(), name.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(name.size(), 100)), header.begin());

        char octal[16];
        std::snprintf(octal, sizeof(octal), "%011o", static_cast<unsigned>(data.size()));
        std::copy(octal, octal + 11, header.begin() + 124);
        std::copy(octal, octal + 7, header.begin() + 100);
        header[156] = type;
        const std::string magic = "ustar";
        std::copy(magic.begin(), magic.end(), header.begin() + 257);

        tar += header;
        tar += data;
        tar.append((512 - data.size() % 512) % 512, '\0');
    }

    std::string compressBz2(const std::string& data)
    {
        std::string output(data.size() + data.size() / 50 + 1024, '\0');
        auto length = static_cast<unsigned int>(output.size());
        BZ2_bzBuffToBuffCompress(&output[0], &length, const_cast<char*>(data.data()), static_cast<unsigned int>(data.size()), 9, 0, 0);
        output.resize(length);
        return output;
    }

    void testArchive()
    {
        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-archive-test";
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);

        const std::string longName = "voice/" + std::string(120, 'x') + ".txt";

        std::string tar;
        tarEntry(tar, "./voice/", '5', "");
        tarEntry(tar, "voice/model.onnx", '0', "model-bytes");
        tarEntry(tar, "././@LongLink", 'L', longName + std::string(1, '\0'));
        tarEntry(tar, longName.substr(0, 100), '0', "long");
        tar.append(1024, '\0');

        std::string error;
        check(extractTarBz2(compressBz2(tar), directory.string(), error), "tar.bz2 extracts");
        check(error.empty(), "no extraction error");

        std::string content;

        {
            std::ifstream model(directory / "voice" / "model.onnx");
            std::getline(model, content);
        }

        check(content == "model-bytes", "file content extracted");
        check(std::filesystem::exists(directory / longName), "gnu long names extracted");

        std::string evil;
        tarEntry(evil, "../evil.txt", '0', "x");
        evil.append(1024, '\0');
        check(!extractTarBz2(compressBz2(evil), directory.string(), error), "unsafe paths rejected");
        check(!std::filesystem::exists(directory.parent_path() / "evil.txt"), "unsafe file not written");

        check(!extractTarBz2("not bzip2", directory.string(), error), "damaged archive rejected");

        std::filesystem::remove_all(directory);
    }

    void testVoiceInstall()
    {
        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-voice-test";
        std::filesystem::remove_all(directory);

        const auto model = VoiceEngine::modelFor("pt-BR");
        check(model.id == "pt_BR-faber-medium", "portuguese uses the faber voice");
        check(VoiceEngine::modelFor("en").id == "en_US-ryan-medium", "english uses the ryan voice");
        check(model.archiveUrl.find("vits-piper-pt_BR-faber-medium.tar.bz2") != std::string::npos, "voice url");

        std::string tar;
        tarEntry(tar, model.folder + "/" + model.model, '0', "onnx");
        tarEntry(tar, model.folder + "/tokens.txt", '0', "a 1");
        tar.append(1024, '\0');
        const auto archive = compressBz2(tar);

        std::vector<HttpRequest> log;
        int calls = 0;

        VoiceEngine voice(directory.string());
        voice.setLanguage("pt");
        voice.setHttpClient(std::make_unique<FakeHttpClient>(log, [&](const HttpRequest& request)
        {
            ++calls;
            HttpResponse response;
            response.statusCode = calls == 1 ? 500 : 200;
            response.body = calls == 1 ? std::string() : archive;
            check(request.followRedirects && request.timeoutSeconds >= 600, "voice download follows redirects with a long timeout");
            return response;
        }));

        check(!voice.isInstalled(), "voice starts missing");
        check(!voice.install(), "failed download reported");
        check(voice.getState() == VoiceState::Error && voice.getError().find("500") != std::string::npos, "download error message");
        check(voice.install(), "voice installs");
        check(voice.isInstalled() && voice.getState() == VoiceState::Installed, "voice installed state");
        check(voice.install() && calls == 2, "installed voice is not downloaded again");

        VoiceEngine reopened(directory.string());
        reopened.setLanguage("pt");
        check(reopened.isInstalled(), "installed voice found again");

        if (!VoiceEngine::runtimeAvailable())
        {
            check(reopened.getState() == VoiceState::Unavailable && !reopened.load(), "missing runtime reported");
        }

        std::filesystem::remove_all(directory);
    }

    void writeVoiceWav(const std::string& path, const VoiceClip& clip)
    {
        std::ofstream file(path, std::ios::binary);
        const auto dataSize = static_cast<std::uint32_t>(clip.samples.size() * 2);
        file.write("RIFF", 4);
        writeLittle(file, 36 + dataSize, 4);
        file.write("WAVEfmt ", 8);
        writeLittle(file, 16, 4);
        writeLittle(file, 1, 2);
        writeLittle(file, 1, 2);
        writeLittle(file, static_cast<std::uint32_t>(clip.sampleRate), 4);
        writeLittle(file, static_cast<std::uint32_t>(clip.sampleRate * 2), 4);
        writeLittle(file, 2, 2);
        writeLittle(file, 16, 2);
        file.write("data", 4);
        writeLittle(file, dataSize, 4);

        for (float sample : clip.samples)
        {
            writeLittle(file, static_cast<std::uint16_t>(static_cast<std::int16_t>(std::clamp(sample, -1.0f, 1.0f) * 32767.0f)), 2);
        }
    }

    void testRealVoice()
    {
        const char* archive = std::getenv("BLITZDJ_TEST_VOICE_ARCHIVE");

        if (!archive || !*archive || !VoiceEngine::runtimeAvailable())
        {
            return;
        }

        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-real-voice";
        std::filesystem::remove_all(directory);

        VoiceEngine voice(directory.string());
        voice.setLanguage("pt");
        voice.setArchiveUrl(std::string("file://") + archive);

        check(voice.ensureReady(), "real voice installs and loads");
        check(voice.getState() == VoiceState::Ready, "real voice ready");

        const auto clip = voice.synthesize("Boa noite! Aqui é o BlitzDJ. Agora vem Garota de Ipanema, com Tom Jobim.");
        check(clip && clip->durationMs() > 2000 && clip->durationMs() < 15000, "real voice speaks the sentence");

        if (clip)
        {
            float peak = 0.0f;

            for (float sample : clip->samples)
            {
                peak = std::max(peak, std::abs(sample));
            }

            check(peak > 0.8f && peak <= 0.9f, "voice normalized");

            if (const char* output = std::getenv("BLITZDJ_TEST_VOICE_OUTPUT"); output && *output)
            {
                writeVoiceWav(output, *clip);
            }
        }
    }

    void testAnnouncerPhrases()
    {
        SpotifyTrack track;
        track.id = "t1";
        track.name = "Garota de Ipanema (feat. Someone) - Remastered 2011";
        track.artists = {"Tom Jobim", "Vinicius de Moraes", "Astrud"};

        AnnouncementContext first;
        first.first = true;
        first.hour = 21;

        const auto greeting = Announcer::phrase(track, "pt-BR", first);
        check(greeting.rfind("Boa noite! Aqui é o BlitzDJ.", 0) == 0, "portuguese evening greeting");
        check(greeting.find("Garota de Ipanema, de Tom Jobim e Vinicius de Moraes.") != std::string::npos, "title cleaned and two artists joined");

        first.hour = 9;
        check(Announcer::phrase(track, "en", first).rfind("Good morning! This is BlitzDJ.", 0) == 0, "english morning greeting");

        AnnouncementContext regular;

        for (int variant = 0; variant < Announcer::phraseCount(false); ++variant)
        {
            regular.variant = variant;
            const auto text = Announcer::phrase(track, "pt", regular);
            check(text.find("Garota de Ipanema") != std::string::npos && text.find("{") == std::string::npos, "every phrase filled");
        }

        SpotifyTrack untitled;
        untitled.id = "t2";
        untitled.name = "Instrumental";
        check(Announcer::phrase(untitled, "en", regular).find("by") == std::string::npos, "phrase without artist");

        SpotifyTrack empty;
        empty.id = "t3";
        check(Announcer::phrase(empty, "en", regular).empty(), "no phrase without title");

        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-announcer-test";
        std::filesystem::remove_all(directory);

        VoiceEngine voice(directory.string());
        voice.setArchiveUrl("file:///blitzdj-missing-voice.tar.bz2");

        Announcer announcer(voice);
        announcer.setFrequency(3);
        announcer.setEnabled(true);

        std::vector<bool> decisions;

        for (int i = 0; i < 6; ++i)
        {
            SpotifyTrack item;
            item.id = "track-" + std::to_string(i);
            item.name = "Song " + std::to_string(i);
            announcer.prepare(item);
            announcer.prepare(item);
            decisions.push_back(announcer.hasDecided(item.id));
        }

        announcer.waitIdle();
        check(std::all_of(decisions.begin(), decisions.end(), [](bool value) { return value; }), "every prepared track decided once");
        check(!announcer.isPrepared("track-0"), "no clip without a voice");
        check(announcer.getFrequency() == 3, "frequency stored");

        announcer.setEnabled(false);
        SpotifyTrack late;
        late.id = "late";
        late.name = "Late";
        announcer.prepare(late);
        check(!announcer.hasDecided("late"), "disabled announcer ignores tracks");

        std::filesystem::remove_all(directory);
    }

    void testRealAnnouncements()
    {
        const char* archive = std::getenv("BLITZDJ_TEST_VOICE_ARCHIVE");

        if (!archive || !*archive || !VoiceEngine::runtimeAvailable())
        {
            return;
        }

        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-real-announce";
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory / "music");

        writeWavSegments(directory / "music" / "Banda Azul - Noite Clara.wav", {{9000, 220.0, 0.25}});
        writeWavSegments(directory / "music" / "Banda Verde - Dia Quente.wav", {{9000, 261.6, 0.25}});

        BlitzDJConfig config;
        config.clientId = "client";
        config.dataPath = (directory / "data").string();
        config.announcementLanguage = "pt";
        config.local.noDevice = true;
        config.local.crossfadeMs = 2000;
        config.local.channels = 1;

        BlitzDJ dj(config);
        dj.voice().setArchiveUrl(std::string("file://") + archive);
        dj.setSource(PlaybackSource::Local);
        dj.local().initialize();
        dj.local().scanFolder((directory / "music").string());
        dj.setAnnouncements(true);
        dj.announcer().waitIdle();
        check(dj.getVoiceState() == VoiceState::Ready, "voice ready for announcements");

        check(dj.play(), "local music starts with announcements");
        dj.announcer().waitIdle();

        std::vector<float> mix = dj.local().renderOffline(500);
        check(dj.local().isVoicePlaying(), "first track is announced");
        check(dj.local().getMusicLevel() < 0.5f, "music ducks under the announcement");

        const auto upNext = dj.local().getUpNext();
        check(upNext && dj.announcer().isPrepared(upNext->id), "next announcement prepared ahead");

        const auto rest = dj.local().renderOffline(8500);
        mix.insert(mix.end(), rest.begin(), rest.end());

        check(dj.local().getPlayback() && upNext && dj.local().getPlayback()->track.id == upNext->id, "next track playing");
        check(dj.local().isVoicePlaying() || dj.local().getMusicLevel() < 0.99f, "next track announced during the crossfade");

        const auto tail = dj.local().renderOffline(4000);
        mix.insert(mix.end(), tail.begin(), tail.end());

        if (const char* output = std::getenv("BLITZDJ_TEST_MIX_OUTPUT"); output && *output)
        {
            VoiceClip clip;
            clip.sampleRate = 48000;
            clip.samples = mix;
            writeVoiceWav(output, clip);
        }

        std::filesystem::remove_all(directory);
    }

    void testLoginHandling()
    {
        std::vector<HttpRequest> log;

        auto handler = [](const HttpRequest&)
        {
            HttpResponse response;
            response.statusCode = 200;
            response.body = R"({"access_token":"access","refresh_token":"refresh","expires_in":3600})";
            return response;
        };

        BlitzDJConfig config;
        config.clientId = "client";
        config.autoDJ = true;

        BlitzDJ dj(config);
        dj.spotify().setHttpClient(std::make_unique<FakeHttpClient>(log, handler));
        dj.initialize();

        const auto state = queryValue(dj.getAuthorizationUrl(), "state");

        check(!dj.completeLogin("http://127.0.0.1:8888/callback?code=abc&state=other"), "foreign state ignored");
        check(!dj.completeLogin("http://127.0.0.1:8888/callback?state=" + state), "redirect without code ignored");

        const auto result = dj.completeLogin("http://127.0.0.1:8888/callback?code=abc&state=" + state);
        check(result && result->empty() && dj.isAuthenticated(), "login completed");

        dj.logout();
        check(!dj.isAuthenticated() && dj.spotify().isAutoDJEnabled(), "autodj still works after logout");

        const auto second = queryValue(dj.getAuthorizationUrl(), "state");
        const auto denied = dj.completeLogin("http://127.0.0.1:8888/callback?error=access_denied&state=" + second);
        check(denied && denied->find("cancelled") != std::string::npos, "denied login explained");
    }

    void testLoudnessWeighting()
    {
        auto tone = [](double frequency)
        {
            std::vector<float> samples;

            for (int i = 0; i < 22050 * 2; ++i)
            {
                samples.push_back(static_cast<float>(std::sin(2.0 * 3.14159265358979 * frequency * i / 22050.0) * 0.2));
            }

            return samples;
        };

        const auto bass = analyzeSamples(tone(40.0), 22050);
        const auto presence = analyzeSamples(tone(3000.0), 22050);

        check(presence.loudnessDb - bass.loudnessDb > 5.0, "loudness follows hearing, not raw level");
    }

    std::vector<float> stereoTone(double frequency, double amplitude, double seconds, int rate, double phase = 0.0)
    {
        std::vector<float> samples;
        const auto frames = static_cast<std::size_t>(seconds * rate);

        for (std::size_t i = 0; i < frames; ++i)
        {
            const auto value = static_cast<float>(std::sin(2.0 * 3.14159265358979 * frequency * static_cast<double>(i) / rate + phase) * amplitude);
            samples.push_back(value);
            samples.push_back(value);
        }

        return samples;
    }

    void testLoudnessCalibration()
    {
        const double reference = std::pow(10.0, -23.0 / 20.0);
        const auto stereo = analyzeInterleaved(stereoTone(1000.0, reference, 6.0, 48000), 2, 48000);
        check(std::abs(stereo.loudnessDb + 23.0) < 0.15, "ebu reference tone reads -23 lufs");

        std::vector<float> mono;

        for (std::size_t i = 0; i < 48000 * 6; ++i)
        {
            mono.push_back(static_cast<float>(std::sin(2.0 * 3.14159265358979 * 1000.0 * static_cast<double>(i) / 48000.0) * reference));
        }

        check(std::abs(analyzeSamples(mono, 48000).loudnessDb + 26.01) < 0.15, "mono channel counts once");
        check(std::abs(analyzeInterleaved(stereoTone(1000.0, reference, 6.0, 44100), 2, 44100).loudnessDb + 23.0) < 0.15, "calibration holds at 44.1 khz");

        auto withSilence = stereoTone(1000.0, std::pow(10.0, -20.0 / 20.0), 8.0, 48000);
        withSilence.resize(withSilence.size() * 2, 0.0f);
        check(std::abs(analyzeInterleaved(withSilence, 2, 48000).loudnessDb + 20.0) < 0.2, "silence is gated out");

        auto withQuiet = stereoTone(1000.0, std::pow(10.0, -20.0 / 20.0), 8.0, 48000);
        const auto quiet = stereoTone(1000.0, std::pow(10.0, -40.0 / 20.0), 8.0, 48000);
        withQuiet.insert(withQuiet.end(), quiet.begin(), quiet.end());
        check(std::abs(analyzeInterleaved(withQuiet, 2, 48000).loudnessDb + 20.0) < 0.3, "relative gate ignores quiet passages");

        const auto intersample = analyzeInterleaved(stereoTone(12000.0, 1.0, 2.0, 48000, 3.14159265358979 / 4.0), 2, 48000);
        check(intersample.peak < 0.72 && intersample.truePeakDb > -0.6, "true peak sees inter-sample overs");

        TrackAnalysis loud;
        loud.loudnessDb = -6.0;
        loud.truePeakDb = 0.0;
        AnalysisOptions options;
        check(std::abs(normalizationGainDb(loud, options) + 8.0) < 0.01, "loud master is cut to target");

        TrackAnalysis dynamic;
        dynamic.loudnessDb = -24.0;
        dynamic.truePeakDb = -4.0;
        check(std::abs(normalizationGainDb(dynamic, options) - 6.0) < 0.01, "boost stops at the true peak ceiling");

        TrackAnalysis silent;
        check(normalizationGainDb(silent, options) == 0.0, "silence is never boosted");
    }

    void testVoiceCalibration()
    {
        LocalDJConfig config;
        config.noDevice = true;
        config.autoDJ = false;
        config.channels = 2;

        auto clip = [](double amplitude)
        {
            VoiceClip value;
            value.sampleRate = 22050;

            for (int i = 0; i < 22050; ++i)
            {
                value.samples.push_back(static_cast<float>(std::sin(2.0 * 3.14159265358979 * 220.0 * i / 22050.0) * amplitude));
            }

            return value;
        };

        LocalDJ dj(config);
        check(dj.initialize(), "voice calibration engine starts");
        check(dj.playVoice(clip(0.8)), "loud voice plays");
        const auto loud = dj.renderOffline(800);
        dj.renderOffline(600);
        check(dj.playVoice(clip(0.1)), "soft voice plays");
        const auto soft = dj.renderOffline(800);

        const double loudLevel = rms(loud, 48000 * 2 / 10, 48000);
        const double softLevel = rms(soft, 48000 * 2 / 10, 48000);
        check(softLevel > 0.0 && std::abs(gainToDecibels(loudLevel / softLevel)) < 1.0, "voice clips share one loudness");
        check(peakOf(loud) <= 0.9f, "voice stays under the ceiling");

        const double before = rms(soft, 48000 * 2 / 10, 48000);
        dj.setTargetLoudness(-20.0);
        check(std::abs(dj.getTargetLoudness() + 20.0) < 0.01, "target loudness stored");
        dj.renderOffline(600);
        check(dj.playVoice(clip(0.1)), "voice plays at new target");
        const auto lower = dj.renderOffline(800);
        check(std::abs(gainToDecibels(rms(lower, 48000 * 2 / 10, 48000) / before) + 6.0) < 1.0, "voice follows the target loudness");

        dj.setTargetLoudness(5.0);
        check(dj.getTargetLoudness() <= -8.0, "target loudness clamped");
        dj.shutdown();
    }

    void testCallbackHandler()
    {
        OAuthCallbackServer server("http://127.0.0.1:18925/callback");

        if (!server.start())
        {
            std::cerr << "Skipping callback handler test: " << server.getLastError() << "\n";
            return;
        }

        HttpResponse bare;
        HttpResponse foreign;
        HttpResponse failed;

        std::thread client([&]
        {
            auto http = createDefaultHttpClient();

            HttpRequest request;
            request.timeoutSeconds = 5;
            request.url = "http://127.0.0.1:18925/callback";
            bare = http->send(request);

            request.url = "http://127.0.0.1:18925/callback?code=x&state=foreign";
            foreign = http->send(request);

            request.url = "http://127.0.0.1:18925/callback?code=x&state=mine";
            failed = http->send(request);
        });

        const auto redirect = server.waitForRedirect(std::chrono::seconds(10), nullptr, [](const std::string& url) -> std::optional<std::string>
        {
            if (url.find("state=mine") == std::string::npos)
            {
                return std::nullopt;
            }

            return std::string("Token <rejected>");
        });

        client.join();

        check(bare.statusCode == 400 && foreign.statusCode == 400, "stray callbacks do not end the login");
        check(redirect && redirect->find("state=mine") != std::string::npos, "own callback accepted");
        check(failed.body.find("Login failed") != std::string::npos && failed.body.find("Token &lt;rejected&gt;") != std::string::npos, "browser shows the real result");
    }

    void testCallbackServer()
    {
        check(OAuthCallbackServer::supports("http://127.0.0.1:8888/callback"), "loopback supported");
        check(!OAuthCallbackServer::supports("blitzdj://callback"), "custom scheme not served");
        check(!OAuthCallbackServer::supports("http://example.com:8888/callback"), "remote host rejected");

        OAuthCallbackServer server("http://127.0.0.1:18923/callback");

        if (!server.start())
        {
            std::cerr << "Skipping callback server test: " << server.getLastError() << "\n";
            return;
        }

        HttpResponse missing;
        HttpResponse callback;

        std::thread client([&]
        {
            auto http = createDefaultHttpClient();

            HttpRequest request;
            request.url = "http://127.0.0.1:18923/favicon.ico";
            request.timeoutSeconds = 5;
            missing = http->send(request);

            request.url = "http://127.0.0.1:18923/callback?code=abc&state=xyz";
            callback = http->send(request);
        });

        const auto redirect = server.waitForRedirect(std::chrono::seconds(10));
        client.join();

        check(missing.statusCode == 404, "unknown path returns 404");
        check(callback.statusCode == 200, "callback returns 200");
        check(callback.body.find("Spotify authorized") != std::string::npos, "callback page");
        check(redirect && *redirect == "http://127.0.0.1:18923/callback?code=abc&state=xyz", "redirect captured");

        OAuthCallbackServer busy("http://127.0.0.1:18923/callback");
        check(!busy.start(), "port in use detected");

        server.stop();

        OAuthCallbackServer timeout("http://127.0.0.1:18924/callback");
        check(!timeout.waitForRedirect(std::chrono::seconds(1)).has_value(), "timeout returns nothing");
    }

    void testEqualizer()
    {
        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-equalizer-test";
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);

        writeWavSegments(directory / "low.wav", {{3000, 60.0, 0.1}});

        auto level = [&directory](const Equalizer& equalizer)
        {
            LocalDJConfig config;
            config.noDevice = true;
            config.autoDJ = false;
            config.channels = 1;
            config.normalize = false;
            config.limiter = false;
            config.equalizer = equalizer;

            LocalDJ dj(config);
            dj.initialize();
            dj.scanFolder(directory.string());
            dj.play();

            const auto samples = dj.renderOffline(1500);
            return rms(samples, 700 * 48, 700 * 48);
        };

        const double flat = level(Equalizer{});
        check(flat > 0.0, "equalizer test tone plays");
        check(level(Equalizer{12.0f, 0.0f, 0.0f}) > flat * 2.5, "bass boost raises low tones");
        check(level(Equalizer{-12.0f, 0.0f, 0.0f}) < flat * 0.45, "bass cut lowers low tones");

        const double treble = level(Equalizer{0.0f, 0.0f, 12.0f});
        check(treble > flat * 0.95 && treble < flat * 1.05, "treble leaves low tones alone");

        LocalDJ limited;
        limited.setEqualizer(Equalizer{40.0f, -40.0f, 3.0f});
        const auto applied = limited.getEqualizer();
        check(applied.bassDb == 12.0f && applied.midDb == -12.0f && applied.trebleDb == 3.0f, "equalizer range limited");

        std::filesystem::remove_all(directory);
    }

    void testFavoritesPersist()
    {
        const auto directory = std::filesystem::temp_directory_path() / std::filesystem::u8path("blitzdj-JoÃ£o-test");
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);

        BlitzDJConfig config;
        config.clientId = "client";
        config.sessionPath = (directory / "session.json").string();

        std::vector<HttpRequest> log;
        auto handler = [](const HttpRequest&)
        {
            return HttpResponse{};
        };

        {
            BlitzDJ dj(config);
            dj.spotify().setHttpClient(std::make_unique<FakeHttpClient>(log, handler));
            dj.initialize();
            dj.addFavoriteArtist("Daft Punk");
            dj.addFavoriteTrack("song1");
        }

        {
            BlitzDJ dj(config);
            dj.spotify().setHttpClient(std::make_unique<FakeHttpClient>(log, handler));
            dj.initialize();
            check(dj.ai().getFavoriteArtists().size() == 1 && dj.ai().getFavoriteTracks().size() == 1, "favorites survive restart");
            check(dj.local().ai().getFavoriteArtists().size() == 1, "favorites shared with local player");
            dj.removeFavoriteArtist("Daft Punk");
        }

        BlitzDJ dj(config);
        dj.spotify().setHttpClient(std::make_unique<FakeHttpClient>(log, handler));
        dj.initialize();
        check(dj.ai().getFavoriteArtists().empty(), "removed favorite stays removed");

        std::filesystem::remove_all(directory);
    }

    void testAutoDJRunsOut()
    {
        std::vector<HttpRequest> log;
        bool playing = true;
        int progress = 185000;
        std::string started;

        auto handler = [&](const HttpRequest& request)
        {
            HttpResponse response;
            response.statusCode = 200;

            if (request.url.find("/search") != std::string::npos)
            {
                response.body = R"({"tracks":{"items":[{"id":"fresh","uri":"spotify:track:fresh","name":"Fresh","artists":[{"name":"Band"}]}]}})";
            }
            else if (request.method == "GET" && request.url.find("/me/player/queue") != std::string::npos)
            {
                response.body = R"({"queue":[]})";
            }
            else if (request.method == "POST")
            {
                response.statusCode = 500;
            }
            else if (request.method == "PUT" && request.url.find("/me/player/play") != std::string::npos)
            {
                started = request.body;
                response.statusCode = 204;
            }
            else if (request.url.find("/me/player?") != std::string::npos)
            {
                response.body = Json{
                    {"is_playing", playing},
                    {"progress_ms", progress},
                    {"device", {{"id", "kitchen"}, {"name", "Kitchen"}, {"is_active", true}}},
                    {"item", {{"type", "track"}, {"id", "only"}, {"uri", "spotify:track:only"}, {"name", "Only"}, {"duration_ms", 200000}}}
                }.dump();
            }
            else
            {
                response.statusCode = 404;
            }

            return response;
        };

        BlitzDJConfig config;
        config.clientId = "client";
        config.artistMix = 0.0;
        config.useListeningHistory = false;

        BlitzDJ dj(config);
        connect(dj.spotify(), log, handler, "");
        dj.spotify().setDevice("office");

        dj.update();
        check(dj.spotify().getDevice() == "kitchen", "commands follow the device that is playing");
        check(started.empty(), "nothing forced while the song plays");

        playing = false;
        progress = 0;
        dj.update();
        check(started.find("spotify:track:fresh") != std::string::npos, "autodj restarts after running out");

        started.clear();
        dj.update();
        check(started.empty(), "autodj restarts only once");
    }

    void testTagRepair()
    {
        const auto directory = std::filesystem::temp_directory_path() / "blitzdj-tag-test";
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);

        auto write = [&directory](const std::string& name, const std::string& data)
        {
            std::ofstream file(directory / name, std::ios::binary);
            file.write(data.data(), static_cast<std::streamsize>(data.size()));
            file.close();
            return readLocalTrack((directory / name).string());
        };

        const std::string latin = std::string("ID3\x04\x00\x00\x00\x00\x00\x0F", 10) +
            std::string("TIT2\x00\x00\x00\x05\x00\x00", 10) + std::string("\x03" "Caf\xE9", 5);
        check(write("a.mp3", latin).name == "Caf\xC3\xA9", "latin-1 tag repaired");

        const std::string slash = std::string("ID3\x04\x00\x00\x00\x00\x00\x10", 10) +
            std::string("TPE1\x00\x00\x00\x06\x00\x00", 10) + std::string("\x03" "AC/DC", 6);
        const auto band = write("b.mp3", slash);
        check(band.artists.size() == 1 && band.artist == "AC/DC", "slash kept in artist name");

        const auto numbered = write("01 - Queen - Song.mp3", "x");
        check(numbered.artist == "Queen" && numbered.name == "Song", "track number removed from file name");
        check(makeLocalTrack("/m/99 Luftballons.mp3").name == "99 Luftballons", "number in title kept");

        const auto song = makeLocalTrack("/home/users/music/Jazz/take.mp3", "\xC3\x81guas de Mar\xC3\xA7o");
        check(matchesLocalFilter(song, "\xC3\xA1guas") && matchesLocalFilter(song, "jazz"), "accented search matches");
        check(!matchesLocalFilter(song, "users"), "search ignores outer folders");

        const std::string jpeg("\xFF\xD8\xFF\xE0jpegdata", 10);
        const std::string png("\x89PNG\r\n\x1a\npngdata", 15);
        const auto cache = (directory / "art").string();

        auto synchsafe = [](std::size_t size)
        {
            std::string bytes;
            bytes.push_back(static_cast<char>((size >> 21) & 0x7F));
            bytes.push_back(static_cast<char>((size >> 14) & 0x7F));
            bytes.push_back(static_cast<char>((size >> 7) & 0x7F));
            bytes.push_back(static_cast<char>(size & 0x7F));
            return bytes;
        };

        auto readFile = [](const std::string& path)
        {
            std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        };

        const std::string other = std::string("\x00image/png\x00\x04", 12) + std::string("\x00", 1) + png;
        const std::string front = std::string("\x00image/jpeg\x00\x03", 13) + std::string("cover\x00", 6) + jpeg;
        const std::string frames = "APIC" + synchsafe(other.size()) + std::string(2, '\0') + other +
            "APIC" + synchsafe(front.size()) + std::string(2, '\0') + front;
        write("art.mp3", std::string("ID3\x04\x00\x00", 6) + synchsafe(frames.size()) + frames);

        const auto mp3Art = resolveLocalArtwork((directory / "art.mp3").string(), cache, "mp3");
        check(!mp3Art.empty() && mp3Art.size() > 4 && mp3Art.substr(mp3Art.size() - 4) == ".jpg", "id3 front cover extracted");
        check(readFile(mp3Art) == jpeg, "id3 cover bytes cached");
        check(resolveLocalArtwork((directory / "art.mp3").string(), cache, "mp3") == mp3Art, "cached cover reused");

        std::string picture;
        auto big = [&picture](std::uint32_t value)
        {
            for (int shift = 24; shift >= 0; shift -= 8)
            {
                picture.push_back(static_cast<char>((value >> shift) & 0xFF));
            }
        };

        big(3);
        big(9);
        picture += "image/png";
        big(0);
        big(1);
        big(1);
        big(32);
        big(0);
        big(static_cast<std::uint32_t>(png.size()));
        picture += png;

        std::string flac = "fLaC";
        flac.push_back(static_cast<char>(0x86));
        flac.push_back(0);
        flac.push_back(static_cast<char>((picture.size() >> 8) & 0xFF));
        flac.push_back(static_cast<char>(picture.size() & 0xFF));
        write("art.flac", flac + picture);

        const auto flacArt = resolveLocalArtwork((directory / "art.flac").string(), cache, "flac");
        check(readFile(flacArt) == png, "flac picture extracted");

        std::filesystem::create_directories(directory / "Folder");
        std::ofstream(directory / "Folder" / "song.mp3") << "x";
        std::ofstream(directory / "Folder" / "Front.PNG") << "a";
        std::ofstream(directory / "Folder" / "Cover.jpg") << "b";
        const auto folderArt = resolveLocalArtwork((directory / "Folder" / "song.mp3").string(), cache, "folder");
        check(std::filesystem::u8path(folderArt).filename() == "Cover.jpg", "folder cover preferred");
        check(resolveLocalArtwork((directory / "b.mp3").string(), cache, "none").empty(), "no artwork found");

        std::filesystem::remove_all(directory);
    }

    void testBridge()
    {
        auto* handle = blitzdj_create("client", "blitzdj://callback", "");
        check(handle != nullptr, "bridge create");
        check(blitzdj_is_authenticated(handle) == 0, "bridge not authenticated");

        char* url = blitzdj_authorization_url(handle);
        check(url && std::string(url).find("accounts.spotify.com") != std::string::npos, "bridge url");
        blitzdj_free_string(url);

        blitzdj_set_search_query(handle, "lofi");
        char* query = blitzdj_search_query(handle);
        check(query && std::string(query) == "lofi", "bridge query");
        blitzdj_free_string(query);

        check(blitzdj_start_auto_dj(handle) == 0, "bridge autodj requires login");
        blitzdj_destroy(handle);
        blitzdj_destroy(nullptr);
    }
}

int main()
{
    testCrypto();
    testAuthenticationFlow();
    testAI();
    testPlayerRecovery();
    testRateLimit();
    testSongDedupe();
    testDJCandidates();
    testLearning();
    testAdvancedLearning();
    testDJPrefetchAndLearning();
    testConcurrentRequests();
    testLocalLibrary();
    testLocalPlayback();
    testAudioEngine();
    testArchive();
    testVoiceInstall();
    testRealVoice();
    testAnnouncerPhrases();
    testRealAnnouncements();
    testLoginHandling();
    testLoudnessWeighting();
    testLoudnessCalibration();
    testVoiceCalibration();
    testCallbackServer();
    testCallbackHandler();
    testEqualizer();
    testFavoritesPersist();
    testAutoDJRunsOut();
    testTagRepair();
    testBridge();

    if (failures == 0)
    {
        std::cout << "All BlitzDJ tests passed.\n";
        return 0;
    }

    std::cerr << failures << " test(s) failed.\n";
    return 1;
}
