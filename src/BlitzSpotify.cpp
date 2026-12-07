#include "BlitzSpotify.hpp"
#include "Crypto.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>

namespace blitzdj
{
    namespace
    {
        using Lock = std::lock_guard<std::recursive_mutex>;

        std::string getString(const Json& json, const char* key)
        {
            auto it = json.find(key);
            return it != json.end() && it->is_string() ? it->get<std::string>() : std::string();
        }

        int getInt(const Json& json, const char* key, int fallback = 0)
        {
            auto it = json.find(key);
            return it != json.end() && it->is_number_integer() ? it->get<int>() : fallback;
        }

        std::int64_t getInt64(const Json& json, const char* key, std::int64_t fallback = 0)
        {
            auto it = json.find(key);
            return it != json.end() && it->is_number_integer() ? it->get<std::int64_t>() : fallback;
        }

        bool getBool(const Json& json, const char* key, bool fallback = false)
        {
            auto it = json.find(key);
            return it != json.end() && it->is_boolean() ? it->get<bool>() : fallback;
        }

        const Json& objectAt(const Json& json, const char* key)
        {
            static const Json empty = Json::object();
            auto it = json.find(key);
            return it != json.end() && it->is_object() ? *it : empty;
        }

        const Json& arrayAt(const Json& json, const char* key)
        {
            static const Json empty = Json::array();
            auto it = json.find(key);
            return it != json.end() && it->is_array() ? *it : empty;
        }

        std::string errorMessage(const Json& data, const std::string& fallback)
        {
            if (!data.is_object())
            {
                return fallback;
            }

            auto error = data.find("error");

            if (error != data.end())
            {
                if (error->is_object())
                {
                    const auto message = getString(*error, "message");

                    if (!message.empty())
                    {
                        return message;
                    }
                }

                const auto description = getString(data, "error_description");

                if (!description.empty())
                {
                    return description;
                }

                if (error->is_string())
                {
                    return error->get<std::string>();
                }
            }

            return fallback;
        }

        std::string reasonError(const std::string& reason)
        {
            if (reason == "NO_ACTIVE_DEVICE")
            {
                return "No active Spotify device. Open Spotify on a phone, computer or speaker and play something.";
            }

            if (reason == "PREMIUM_REQUIRED")
            {
                return "This action needs a Spotify Premium account.";
            }

            if (reason == "VOLUME_CONTROL_DISALLOW")
            {
                return "This device does not allow volume control.";
            }

            return {};
        }

        std::string statusError(long status, const std::string& context)
        {
            if (status == 404 && context.find("/me/player") != std::string::npos)
            {
                return "No active Spotify device. Open Spotify on a phone, computer or speaker and play something.";
            }

            switch (status)
            {
                case 0:
                    return "Could not reach Spotify. Check your internet connection.";
                case 400:
                    return "Spotify rejected the request.";
                case 401:
                    return "Spotify session expired. Log in again.";
                case 403:
                    return "Spotify refused this action. Check that this account is added in User Management of your app in the Spotify Dashboard.";
                case 429:
                    return "Too many requests to Spotify. Wait a few seconds and try again.";
                default:
                    break;
            }

            if (status >= 500)
            {
                return "Spotify is temporarily unavailable. Try again in a moment.";
            }

            return {};
        }

        std::string bodySnippet(const std::string& body)
        {
            std::string snippet;

            for (char c : body)
            {
                if (snippet.size() >= 300)
                {
                    snippet += "...";
                    break;
                }

                snippet.push_back(c == '\n' || c == '\r' ? ' ' : c);
            }

            return snippet;
        }

        std::string redirectValue(const std::string& redirectUrl, const std::string& name)
        {
            const auto start = redirectUrl.find_first_of("?#");
            std::size_t position = start == std::string::npos ? 0 : start + 1;

            while (position <= redirectUrl.size())
            {
                auto end = redirectUrl.find_first_of("&#", position);

                if (end == std::string::npos)
                {
                    end = redirectUrl.size();
                }

                const auto pair = redirectUrl.substr(position, end - position);
                const auto equals = pair.find('=');

                if (equals != std::string::npos && pair.substr(0, equals) == name)
                {
                    return BlitzSpotify::urlDecode(pair.substr(equals + 1));
                }

                position = end + 1;
            }

            return {};
        }

        std::string randomToken(std::size_t bytes)
        {
            const auto data = crypto::randomBytes(bytes);
            return crypto::base64Url(data.data(), data.size());
        }

        bool isTrackUri(const std::string& uri)
        {
            return uri.rfind("spotify:track:", 0) == 0;
        }

        bool isNoActiveDevice(const SpotifyResponse& response)
        {
            if (response.success)
            {
                return false;
            }

            if (getString(objectAt(response.data, "error"), "reason") == "NO_ACTIVE_DEVICE")
            {
                return true;
            }

            return response.statusCode == 404;
        }

        std::string lowercase(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return value;
        }

        int deviceRank(const SpotifyDevice& device)
        {
            if (device.active)
            {
                return 0;
            }

            const auto type = lowercase(device.type);

            if (type == "smartphone")
            {
                return 1;
            }

            if (type == "computer")
            {
                return 2;
            }

            return 3;
        }
    }

    BlitzSpotify::BlitzSpotify(const std::string& clientId, const std::string& redirectUri)
        : clientId_(clientId),
          redirectUri_(redirectUri)
    {
    }

    BlitzSpotify::~BlitzSpotify() = default;

    bool BlitzSpotify::initialize()
    {
        Lock lock(mutex_);

        if (initialized_)
        {
            return true;
        }

        if (clientId_.empty() || redirectUri_.empty())
        {
            setError("Spotify client ID and redirect URI are required.");
            return false;
        }

        if (!http_ && !pooled_.load())
        {
            auto client = createDefaultHttpClient();

            if (!client)
            {
                setError("Could not create HTTP client.");
                return false;
            }

            std::lock_guard<std::mutex> poolLock(poolMutex_);
            pool_.push_back(std::move(client));
            pooled_.store(true);
        }

        initialized_ = true;
        clearOwnError();
        return true;
    }

    void BlitzSpotify::setHttpClient(std::unique_ptr<HttpClient> client)
    {
        Lock lock(mutex_);
        std::lock_guard<std::mutex> httpLock(httpMutex_);
        std::lock_guard<std::mutex> poolLock(poolMutex_);

        http_ = std::move(client);
        pool_.clear();
        pooled_.store(false);
    }

    HttpResponse BlitzSpotify::send(const HttpRequest& request)
    {
        if (!pooled_.load())
        {
            std::lock_guard<std::mutex> httpLock(httpMutex_);

            if (http_)
            {
                return http_->send(request);
            }

            HttpResponse response;
            response.error = "Could not create HTTP client.";
            return response;
        }

        std::unique_ptr<HttpClient> client;

        {
            std::lock_guard<std::mutex> poolLock(poolMutex_);

            if (!pool_.empty())
            {
                client = std::move(pool_.back());
                pool_.pop_back();
            }
        }

        if (!client)
        {
            client = createDefaultHttpClient();
        }

        if (!client)
        {
            HttpResponse response;
            response.error = "Could not create HTTP client.";
            return response;
        }

        auto response = client->send(request);

        std::lock_guard<std::mutex> poolLock(poolMutex_);

        if (pool_.size() < MAX_POOLED_CLIENTS)
        {
            pool_.push_back(std::move(client));
        }

        return response;
    }

    void BlitzSpotify::setErrorLogger(ErrorLogger logger)
    {
        Lock lock(mutex_);
        errorLogger_ = std::move(logger);
    }

    void BlitzSpotify::setSessionPath(const std::string& path)
    {
        Lock lock(mutex_);
        sessionPath_ = path;
    }

    std::string BlitzSpotify::getSessionPath() const
    {
        Lock lock(mutex_);
        return sessionPath_;
    }

    bool BlitzSpotify::loadSession()
    {
        Lock lock(mutex_);

        if (sessionPath_.empty())
        {
            return false;
        }

        std::ifstream file(sessionPath_, std::ios::binary);

        if (!file)
        {
            return false;
        }

        const Json data = Json::parse(file, nullptr, false);

        if (!data.is_object())
        {
            setError("Saved Spotify session is corrupted.");
            return false;
        }

        if (getString(data, "client_id") != clientId_)
        {
            return false;
        }

        tokens_.accessToken = getString(data, "access_token");
        tokens_.refreshToken = getString(data, "refresh_token");

        const auto tokenType = getString(data, "token_type");
        tokens_.tokenType = tokenType.empty() ? "Bearer" : tokenType;

        tokens_.scope = getString(data, "scope");

        tokens_.expiresAt = std::chrono::system_clock::time_point(
            std::chrono::seconds(getInt64(data, "expires_at"))
        );

        deviceId_ = getString(data, "device_id");

        const auto& pending = objectAt(data, "pending");

        if (codeVerifier_.empty())
        {
            codeVerifier_ = getString(pending, "verifier");
            oauthState_ = getString(pending, "state");
        }

        return isAuthenticated();
    }

    bool BlitzSpotify::saveSession()
    {
        Lock lock(mutex_);

        if (sessionPath_.empty())
        {
            return true;
        }

        std::error_code error;
        const std::filesystem::path path(sessionPath_);

        if (path.has_parent_path())
        {
            std::filesystem::create_directories(path.parent_path(), error);
        }

        Json data = {
            {"client_id", clientId_},
            {"access_token", tokens_.accessToken},
            {"refresh_token", tokens_.refreshToken},
            {"token_type", tokens_.tokenType},
            {"scope", tokens_.scope},
            {"expires_at", std::chrono::duration_cast<std::chrono::seconds>(
                tokens_.expiresAt.time_since_epoch()).count()},
            {"device_id", deviceId_}
        };

        if (!codeVerifier_.empty())
        {
            data["pending"] = {
                {"verifier", codeVerifier_},
                {"state", oauthState_}
            };
        }

        const auto temporary = path.string() + ".tmp";

        {
            std::ofstream file(temporary, std::ios::binary | std::ios::trunc);

            if (!file)
            {
                setError("Could not write Spotify session file.");
                return false;
            }

#ifndef _WIN32
            std::filesystem::permissions(temporary,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                std::filesystem::perm_options::replace, error);
#endif

            file << data.dump(2);
        }

        std::filesystem::rename(temporary, path, error);

        if (error)
        {
            std::filesystem::remove(path, error);
            std::filesystem::rename(temporary, path, error);
        }

        if (error)
        {
            setError("Could not save Spotify session: " + error.message());
            return false;
        }

        return true;
    }

    std::string BlitzSpotify::urlEncode(const std::string& value)
    {
        std::ostringstream out;
        out << std::uppercase << std::hex;

        for (unsigned char c : value)
        {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            {
                out << c;
            }
            else
            {
                out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
            }
        }

        return out.str();
    }

    std::string BlitzSpotify::urlDecode(const std::string& value)
    {
        std::string output;
        output.reserve(value.size());

        for (std::size_t i = 0; i < value.size(); ++i)
        {
            const char c = value[i];

            if (c == '+')
            {
                output.push_back(' ');
            }
            else if (c == '%' && i + 2 < value.size() &&
                std::isxdigit(static_cast<unsigned char>(value[i + 1])) &&
                std::isxdigit(static_cast<unsigned char>(value[i + 2])))
            {
                output.push_back(static_cast<char>(std::stoi(value.substr(i + 1, 2), nullptr, 16)));
                i += 2;
            }
            else
            {
                output.push_back(c);
            }
        }

        return output;
    }

    std::string BlitzSpotify::generateAuthorizationUrl()
    {
        Lock lock(mutex_);

        if (!initialize())
        {
            return "";
        }

        codeVerifier_ = randomToken(48);
        oauthState_ = randomToken(24);

        const auto digest = crypto::sha256(codeVerifier_);
        const auto challenge = crypto::base64Url(digest.data(), digest.size());

        const std::string scopes = requiredScopes();

        saveSession();

        return std::string(AUTH_URL) +
            "?response_type=code&client_id=" + urlEncode(clientId_) +
            "&redirect_uri=" + urlEncode(redirectUri_) +
            "&scope=" + urlEncode(scopes) +
            "&state=" + urlEncode(oauthState_) +
            "&code_challenge_method=S256&code_challenge=" + challenge;
    }

    const char* BlitzSpotify::requiredScopes()
    {
        return "user-read-private user-read-playback-state "
            "user-read-currently-playing user-modify-playback-state "
            "user-top-read user-read-recently-played";
    }

    bool BlitzSpotify::hasScope(const std::string& scope) const
    {
        Lock lock(mutex_);

        std::istringstream stream(tokens_.scope);
        std::string granted;

        while (stream >> granted)
        {
            if (granted == scope)
            {
                return true;
            }
        }

        return false;
    }

    SpotifyResponse BlitzSpotify::finishResponse(const HttpResponse& response, const std::string& context)
    {
        SpotifyResponse result;
        result.statusCode = response.statusCode;

        if (!response.body.empty())
        {
            result.data = Json::parse(response.body, nullptr, false);

            if (result.data.is_discarded())
            {
                result.data = Json::object();
            }
        }

        result.success = response.error.empty() &&
            response.statusCode >= 200 && response.statusCode < 300;

        if (result.success)
        {
            clearOwnError();
            return result;
        }

        std::string reason;

        if (result.data.is_object())
        {
            reason = getString(objectAt(result.data, "error"), "reason");
        }

        std::string message = reasonError(reason);

        if (message.empty() && response.statusCode == 404 && context.find("/me/player") != std::string::npos)
        {
            message = statusError(response.statusCode, context);
        }

        const std::string lowerBody = lowercase(response.body);

        if (message.empty() && lowerBody.find("may not be registered") != std::string::npos)
        {
            message = "This Spotify account is not allowed to use this app. Add its e-mail in User Management of your app in the Spotify Dashboard, or log in with the account that created the app.";
        }

        if (message.empty() && lowerBody.find("restriction violated") != std::string::npos)
        {
            message = "Spotify does not allow this action right now, for example during an ad or when the player is already in that state.";
        }

        if (message.empty() && lowerBody.find("insufficient client scope") != std::string::npos)
        {
            message = "This Spotify session is missing a permission. Log out and log in again.";
        }

        if (message.empty() && response.statusCode == 429 && response.retryAfterSeconds > 0)
        {
            message = "Too many requests to Spotify. Wait " + std::to_string(response.retryAfterSeconds) + " seconds and try again.";
        }

        if (message.empty())
        {
            message = errorMessage(result.data, "");
        }

        if (message.empty())
        {
            message = statusError(response.statusCode, context);
        }

        if (message.empty() && !response.error.empty())
        {
            message = response.error;
        }

        if (message.empty())
        {
            message = "Spotify request failed.";
        }

        result.error = message + " (HTTP " + std::to_string(response.statusCode) + ", " + context + ")";
        setError(result.error, result.statusCode);

        if (errorLogger_)
        {
            std::string entry = context + " -> HTTP " + std::to_string(response.statusCode);

            if (!response.error.empty())
            {
                entry += " transport: " + response.error;
            }

            if (!response.body.empty())
            {
                entry += " body: " + bodySnippet(response.body);
            }

            errorLogger_(entry);
        }

        return result;
    }

    SpotifyResponse BlitzSpotify::tokenRequest(const std::string& formData)
    {
        Lock lock(mutex_);

        if (!initialize())
        {
            SpotifyResponse result;
            result.error = lastError_;
            return result;
        }

        HttpRequest http;
        http.method = "POST";
        http.url = TOKEN_URL;
        http.body = formData;
        http.headers = {
            {"Content-Type", "application/x-www-form-urlencoded"},
            {"Accept", "application/json"}
        };

        HttpResponse response;

        for (int attempt = 1; attempt <= MAX_ATTEMPTS; ++attempt)
        {
            response = send(http);

            if (response.statusCode != 429 || attempt == MAX_ATTEMPTS)
            {
                break;
            }

            std::this_thread::sleep_for(std::chrono::seconds(
                std::clamp(response.retryAfterSeconds, 1, 5)
            ));
        }

        return finishResponse(response, "POST /api/token");
    }

    bool BlitzSpotify::updateTokens(const Json& response)
    {
        const auto accessToken = getString(response, "access_token");

        if (accessToken.empty())
        {
            setError("Token response does not contain an access token.");
            return false;
        }

        tokens_.accessToken = accessToken;

        const auto refresh = getString(response, "refresh_token");

        if (!refresh.empty())
        {
            tokens_.refreshToken = refresh;
        }

        const auto type = getString(response, "token_type");

        if (!type.empty())
        {
            tokens_.tokenType = type;
        }

        const auto scope = getString(response, "scope");

        if (!scope.empty())
        {
            tokens_.scope = scope;
        }

        const int seconds = std::max(61, getInt(response, "expires_in", 3600));

        tokens_.expiresAt = std::chrono::system_clock::now() +
            std::chrono::seconds(seconds - 60);

        saveSession();
        clearOwnError();
        return true;
    }

    bool BlitzSpotify::authenticate(const std::string& authorizationCode, const std::string& returnedState)
    {
        Lock lock(mutex_);

        if (codeVerifier_.empty() || oauthState_.empty())
        {
            setError("No pending Spotify login. Generate a new authorization URL.");
            return false;
        }

        if (authorizationCode.empty() || returnedState != oauthState_)
        {
            setError("Invalid authorization code or OAuth state.");
            return false;
        }

        const auto response = tokenRequest(
            "grant_type=authorization_code&code=" + urlEncode(authorizationCode) +
            "&redirect_uri=" + urlEncode(redirectUri_) +
            "&client_id=" + urlEncode(clientId_) +
            "&code_verifier=" + urlEncode(codeVerifier_)
        );

        if (!response.success)
        {
            return false;
        }

        codeVerifier_.clear();
        oauthState_.clear();

        return updateTokens(response.data);
    }

    bool BlitzSpotify::matchesPendingLogin(const std::string& redirectUrl) const
    {
        const auto state = redirectValue(redirectUrl, "state");

        if (state.empty() || (redirectValue(redirectUrl, "code").empty() && redirectValue(redirectUrl, "error").empty()))
        {
            return false;
        }

        Lock lock(mutex_);
        return state == oauthState_;
    }

    bool BlitzSpotify::handleRedirect(const std::string& redirectUrl)
    {
        const auto code = redirectValue(redirectUrl, "code");
        const auto state = redirectValue(redirectUrl, "state");
        const auto error = redirectValue(redirectUrl, "error");

        Lock lock(mutex_);

        if (!error.empty())
        {
            setError(error == "access_denied"
                ? std::string("Login was cancelled on Spotify.")
                : "Spotify authorization failed: " + error);
            return false;
        }

        if (code.empty())
        {
            setError("The redirect URL does not contain an authorization code.");
            return false;
        }

        return authenticate(code, state);
    }

    bool BlitzSpotify::refreshAccessToken()
    {
        Lock lock(mutex_);

        if (tokens_.refreshToken.empty())
        {
            setError("No refresh token is available.");
            return false;
        }

        const auto response = tokenRequest(
            "grant_type=refresh_token&refresh_token=" + urlEncode(tokens_.refreshToken) +
            "&client_id=" + urlEncode(clientId_)
        );

        if (!response.success)
        {
            if (response.statusCode == 400 || response.statusCode == 401)
            {
                tokens_ = SpotifyTokens{};
                saveSession();
                setError("Spotify session expired. Please log in again.", response.statusCode);
            }

            return false;
        }

        return updateTokens(response.data);
    }

    bool BlitzSpotify::ensureValidToken()
    {
        if (!tokens_.isExpired())
        {
            return true;
        }

        if (tokens_.refreshToken.empty())
        {
            setError("Spotify is not connected.");
            return false;
        }

        return refreshAccessToken();
    }

    bool BlitzSpotify::isAuthenticated() const
    {
        Lock lock(mutex_);
        return !tokens_.accessToken.empty() &&
            (!tokens_.isExpired() || !tokens_.refreshToken.empty());
    }

    void BlitzSpotify::logout()
    {
        Lock lock(mutex_);

        tokens_ = SpotifyTokens{};
        codeVerifier_.clear();
        oauthState_.clear();
        deviceId_.clear();
        autoDJEnabled_ = false;

        if (!sessionPath_.empty())
        {
            std::error_code error;
            std::filesystem::remove(sessionPath_, error);
        }

        clearError();
    }

    void BlitzSpotify::setTokens(const SpotifyTokens& tokens)
    {
        Lock lock(mutex_);
        tokens_ = tokens;
        saveSession();
    }

    SpotifyTokens BlitzSpotify::getTokens() const
    {
        Lock lock(mutex_);
        return tokens_;
    }

    SpotifyResponse BlitzSpotify::request(const std::string& method, const std::string& endpoint, const Json& body)
    {
        const bool idempotent = method == "GET" || method == "PUT";
        bool refreshed = false;

        HttpRequest http;
        http.method = method;
        http.url = std::string(API_URL) + endpoint;

        if (!body.is_null())
        {
            http.body = body.dump();
        }

        HttpResponse response;

        for (int attempt = 1; ; ++attempt)
        {
            std::string usedToken;

            {
                Lock lock(mutex_);

                const auto now = std::chrono::steady_clock::now();

                if (now < rateLimitedUntil_)
                {
                    const auto wait = std::chrono::duration_cast<std::chrono::seconds>(rateLimitedUntil_ - now).count() + 1;

                    SpotifyResponse result;
                    result.statusCode = 429;
                    result.error = "Too many requests to Spotify. Wait " + std::to_string(wait) + " seconds and try again.";
                    setError(result.error, 429);
                    return result;
                }

                if (!initialize() || !ensureValidToken())
                {
                    SpotifyResponse result;
                    result.error = lastError_;
                    result.statusCode = lastStatusCode_;
                    return result;
                }

                usedToken = tokens_.accessToken;

                http.headers = {
                    {"Authorization", tokens_.tokenType + " " + usedToken},
                    {"Accept", "application/json"}
                };

                if (!body.is_null())
                {
                    http.headers.emplace_back("Content-Type", "application/json");
                }
            }

            response = send(http);

            if (response.statusCode == 401 && !refreshed)
            {
                Lock lock(mutex_);
                refreshed = true;

                if (!tokens_.accessToken.empty() && tokens_.accessToken != usedToken)
                {
                    continue;
                }

                if (!tokens_.refreshToken.empty())
                {
                    if (!refreshAccessToken())
                    {
                        SpotifyResponse result;
                        result.error = lastError_;
                        result.statusCode = 401;
                        return result;
                    }

                    continue;
                }
            }

            if (response.statusCode == 429)
            {
                const int wait = std::max(1, response.retryAfterSeconds);

                {
                    Lock lock(mutex_);
                    rateLimitedUntil_ = std::max(
                        rateLimitedUntil_,
                        std::chrono::steady_clock::now() + std::chrono::seconds(wait)
                    );
                }

                if (wait > MAX_INLINE_RETRY_SECONDS || attempt >= MAX_ATTEMPTS)
                {
                    break;
                }

                std::this_thread::sleep_for(std::chrono::seconds(wait));
                continue;
            }

            const bool transient = idempotent &&
                (!response.error.empty() || response.statusCode >= 500);

            if (!transient || attempt >= MAX_ATTEMPTS)
            {
                break;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(400 * attempt));
        }

        Lock lock(mutex_);
        return finishResponse(response, method + " " + endpoint.substr(0, endpoint.find('?')));
    }

    SpotifyTrack BlitzSpotify::parseTrack(const Json& data) const
    {
        SpotifyTrack track;

        if (!data.is_object())
        {
            return track;
        }

        track.id = getString(data, "id");
        track.uri = getString(data, "uri");
        track.name = getString(data, "name");
        track.durationMs = getInt(data, "duration_ms");
        track.explicitContent = getBool(data, "explicit");
        track.playable = getBool(data, "is_playable", true);

        for (const auto& artist : arrayAt(data, "artists"))
        {
            if (!artist.is_object())
            {
                continue;
            }

            const auto name = getString(artist, "name");

            if (name.empty())
            {
                continue;
            }

            if (!track.artist.empty())
            {
                track.artist += ", ";
            }

            track.artist += name;
            track.artists.push_back(name);
        }

        const auto& album = objectAt(data, "album");
        track.album = getString(album, "name");

        const auto& images = arrayAt(album, "images");

        if (!images.empty() && images[0].is_object())
        {
            track.imageUrl = getString(images[0], "url");
        }

        return track;
    }

    SpotifyDevice BlitzSpotify::parseDevice(const Json& data) const
    {
        SpotifyDevice device;

        if (!data.is_object())
        {
            return device;
        }

        device.id = getString(data, "id");
        device.name = getString(data, "name");
        device.type = getString(data, "type");
        device.active = getBool(data, "is_active");
        device.restricted = getBool(data, "is_restricted");
        device.volume = getInt(data, "volume_percent", 100);

        return device;
    }

    SpotifyPlayback BlitzSpotify::parsePlayback(const Json& data) const
    {
        SpotifyPlayback playback;

        if (!data.is_object())
        {
            return playback;
        }

        playback.device = parseDevice(objectAt(data, "device"));
        playback.playing = getBool(data, "is_playing");
        playback.shuffle = getBool(data, "shuffle_state");
        playback.progressMs = getInt(data, "progress_ms");

        const auto repeat = getString(data, "repeat_state");
        playback.repeatMode = repeat.empty() ? "off" : repeat;

        const auto& item = objectAt(data, "item");

        if (getString(item, "type") == "track")
        {
            playback.track = parseTrack(item);
        }

        playback.durationMs = playback.track.durationMs;
        return playback;
    }

    Json BlitzSpotify::getCurrentUser()
    {
        auto response = request("GET", "/me");
        return response.success ? response.data : Json::object();
    }

    std::vector<SpotifyTrack> BlitzSpotify::searchTracks(const std::string& query, int limit, int offset)
    {
        std::vector<SpotifyTrack> tracks;

        if (query.empty())
        {
            Lock lock(mutex_);
            setError("Search query cannot be empty.");
            return tracks;
        }

        limit = std::clamp(limit, 1, SEARCH_PAGE_LIMIT);
        offset = std::clamp(offset, 0, SEARCH_MAX_OFFSET - limit);

        const auto response = request(
            "GET",
            "/search?q=" + urlEncode(query) +
            "&type=track&market=from_token&limit=" + std::to_string(limit) +
            "&offset=" + std::to_string(offset)
        );

        if (!response.success)
        {
            return tracks;
        }

        for (const auto& item : arrayAt(objectAt(response.data, "tracks"), "items"))
        {
            if (item.is_object())
            {
                tracks.push_back(parseTrack(item));
            }
        }

        return tracks;
    }

    std::optional<SpotifyTrack> BlitzSpotify::getTrack(const std::string& trackId)
    {
        if (trackId.empty())
        {
            Lock lock(mutex_);
            setError("Track ID cannot be empty.");
            return std::nullopt;
        }

        const auto response = request("GET", "/tracks/" + urlEncode(trackId) + "?market=from_token");

        if (!response.success)
        {
            return std::nullopt;
        }

        return parseTrack(response.data);
    }

    std::vector<std::string> BlitzSpotify::getTopArtistNames(int limit, const std::string& timeRange)
    {
        std::vector<std::string> names;

        if (!hasScope("user-top-read"))
        {
            return names;
        }

        limit = std::clamp(limit, 1, 50);

        const auto response = request(
            "GET",
            "/me/top/artists?limit=" + std::to_string(limit) + "&time_range=" + urlEncode(timeRange)
        );

        if (!response.success)
        {
            return names;
        }

        for (const auto& item : arrayAt(response.data, "items"))
        {
            const auto name = item.is_object() ? getString(item, "name") : std::string();

            if (!name.empty())
            {
                names.push_back(name);
            }
        }

        return names;
    }

    std::vector<SpotifyTrack> BlitzSpotify::getRecentlyPlayed(int limit)
    {
        std::vector<SpotifyTrack> tracks;

        if (!hasScope("user-read-recently-played"))
        {
            return tracks;
        }

        limit = std::clamp(limit, 1, 50);

        const auto response = request("GET", "/me/player/recently-played?limit=" + std::to_string(limit));

        if (!response.success)
        {
            return tracks;
        }

        for (const auto& item : arrayAt(response.data, "items"))
        {
            if (item.is_object())
            {
                auto track = parseTrack(objectAt(item, "track"));

                if (!track.id.empty())
                {
                    tracks.push_back(std::move(track));
                }
            }
        }

        return tracks;
    }

    std::string BlitzSpotify::playerEndpoint(const std::string& path) const
    {
        Lock lock(mutex_);

        if (deviceId_.empty())
        {
            return "/me/player" + path;
        }

        const char separator = path.find('?') == std::string::npos ? '?' : '&';
        return "/me/player" + path + separator + "device_id=" + urlEncode(deviceId_);
    }

    SpotifyResponse BlitzSpotify::playerRequest(const std::string& method, const std::string& path, const Json& body)
    {
        const auto usedDevice = getDevice();
        auto response = request(method, playerEndpoint(path), body);

        if (response.success || response.statusCode == 429)
        {
            return response;
        }

        if (response.statusCode == 404 && !usedDevice.empty())
        {
            {
                Lock lock(mutex_);

                if (deviceId_ == usedDevice)
                {
                    deviceId_.clear();
                    saveSession();
                }
            }

            response = request(method, playerEndpoint(path), body);

            if (response.success || response.statusCode == 429)
            {
                return response;
            }
        }

        if (!isNoActiveDevice(response))
        {
            return response;
        }

        std::string error;
        long status = 0;

        {
            Lock lock(mutex_);
            error = lastError_;
            status = lastStatusCode_;
        }

        if (!activateDevice(false))
        {
            setError(error, status);
            return response;
        }

        return request(method, playerEndpoint(path), body);
    }

    bool BlitzSpotify::play()
    {
        return playerRequest("PUT", "/play").success;
    }

    bool BlitzSpotify::resume()
    {
        return play();
    }

    bool BlitzSpotify::playTrack(const std::string& trackUri)
    {
        return playTracks({trackUri});
    }

    bool BlitzSpotify::playTracks(const std::vector<std::string>& trackUris)
    {
        if (trackUris.empty())
        {
            setError("At least one track URI is required.");
            return false;
        }

        if (!std::all_of(trackUris.begin(), trackUris.end(), isTrackUri))
        {
            setError("Invalid Spotify track URI.");
            return false;
        }

        return playerRequest("PUT", "/play", Json{{"uris", trackUris}}).success;
    }

    bool BlitzSpotify::playPlaylist(const std::string& playlistUri)
    {
        if (playlistUri.rfind("spotify:playlist:", 0) != 0)
        {
            setError("Invalid Spotify playlist URI.");
            return false;
        }

        return playerRequest("PUT", "/play", Json{{"context_uri", playlistUri}}).success;
    }

    bool BlitzSpotify::pause()
    {
        return playerRequest("PUT", "/pause").success;
    }

    bool BlitzSpotify::nextTrack()
    {
        return playerRequest("POST", "/next").success;
    }

    bool BlitzSpotify::previousTrack()
    {
        return playerRequest("POST", "/previous").success;
    }

    bool BlitzSpotify::seek(int positionMs)
    {
        if (positionMs < 0)
        {
            setError("Position must be nonnegative.");
            return false;
        }

        return playerRequest("PUT", "/seek?position_ms=" + std::to_string(positionMs)).success;
    }

    bool BlitzSpotify::setVolume(int volume)
    {
        if (volume < 0 || volume > 100)
        {
            setError("Volume must be between 0 and 100.");
            return false;
        }

        return playerRequest("PUT", "/volume?volume_percent=" + std::to_string(volume)).success;
    }

    bool BlitzSpotify::setShuffle(bool enabled)
    {
        return playerRequest("PUT", std::string("/shuffle?state=") + (enabled ? "true" : "false")).success;
    }

    bool BlitzSpotify::setRepeat(const std::string& mode)
    {
        if (mode != "off" && mode != "track" && mode != "context")
        {
            setError("Repeat mode must be off, track, or context.");
            return false;
        }

        return playerRequest("PUT", "/repeat?state=" + mode).success;
    }

    bool BlitzSpotify::addToQueue(const std::string& trackUri)
    {
        if (!isTrackUri(trackUri))
        {
            setError("Invalid Spotify track URI.");
            return false;
        }

        return playerRequest("POST", "/queue?uri=" + urlEncode(trackUri)).success;
    }

    Json BlitzSpotify::getQueue()
    {
        auto response = request("GET", "/me/player/queue");
        return response.success ? response.data : Json::object();
    }

    std::vector<SpotifyTrack> BlitzSpotify::getQueueTracks()
    {
        std::vector<SpotifyTrack> tracks;

        const auto response = request("GET", "/me/player/queue");

        if (!response.success)
        {
            return tracks;
        }

        for (const auto& item : arrayAt(response.data, "queue"))
        {
            if (item.is_object() && getString(item, "type") == "track")
            {
                tracks.push_back(parseTrack(item));
            }
        }

        return tracks;
    }

    void BlitzSpotify::adoptActiveDevice(const SpotifyPlayback& playback)
    {
        const auto& device = playback.device;

        if (!playback.playing || !device.active || device.restricted || device.id.empty())
        {
            return;
        }

        Lock lock(mutex_);

        if (deviceId_.empty() || deviceId_ == device.id)
        {
            return;
        }

        deviceId_ = device.id;
        saveSession();
    }

    std::optional<SpotifyPlayback> BlitzSpotify::getPlayback()
    {
        const auto response = request("GET", "/me/player?market=from_token");

        if (!response.success || response.statusCode == 204 || response.data.empty())
        {
            return std::nullopt;
        }

        auto playback = parsePlayback(response.data);
        adoptActiveDevice(playback);
        return playback;
    }

    std::optional<SpotifyTrack> BlitzSpotify::getCurrentTrack()
    {
        auto playback = getPlayback();

        if (!playback || playback->track.uri.empty())
        {
            return std::nullopt;
        }

        return playback->track;
    }

    bool BlitzSpotify::isPlaying()
    {
        const auto playback = getPlayback();
        return playback && playback->playing;
    }

    std::vector<SpotifyDevice> BlitzSpotify::getDevices()
    {
        std::vector<SpotifyDevice> devices;

        const auto response = request("GET", "/me/player/devices");

        if (!response.success)
        {
            return devices;
        }

        for (const auto& item : arrayAt(response.data, "devices"))
        {
            if (item.is_object())
            {
                devices.push_back(parseDevice(item));
            }
        }

        return devices;
    }

    bool BlitzSpotify::transferPlayback(const std::string& deviceId, bool startPlaying)
    {
        if (deviceId.empty())
        {
            setError("Device ID cannot be empty.");
            return false;
        }

        const auto response = request(
            "PUT",
            "/me/player",
            Json{{"device_ids", Json::array({deviceId})}, {"play", startPlaying}}
        );

        if (response.success)
        {
            Lock lock(mutex_);
            deviceId_ = deviceId;
            saveSession();
        }

        return response.success;
    }

    bool BlitzSpotify::activateDevice(bool startPlaying)
    {
        auto devices = getDevices();

        devices.erase(std::remove_if(devices.begin(), devices.end(), [](const SpotifyDevice& device)
        {
            return device.id.empty() || device.restricted;
        }), devices.end());

        if (devices.empty())
        {
            setError("No active Spotify device. Open Spotify on a phone, computer or speaker and play something.", 404);
            return false;
        }

        std::stable_sort(devices.begin(), devices.end(), [](const SpotifyDevice& a, const SpotifyDevice& b)
        {
            return deviceRank(a) < deviceRank(b);
        });

        return transferPlayback(devices.front().id, startPlaying);
    }

    void BlitzSpotify::setDevice(const std::string& deviceId)
    {
        Lock lock(mutex_);
        deviceId_ = deviceId;
        saveSession();
    }

    std::string BlitzSpotify::getDevice() const
    {
        Lock lock(mutex_);
        return deviceId_;
    }

    void BlitzSpotify::enableAutoDJ(bool enabled)
    {
        Lock lock(mutex_);
        autoDJEnabled_ = enabled;
    }

    bool BlitzSpotify::isAutoDJEnabled() const
    {
        Lock lock(mutex_);
        return autoDJEnabled_;
    }

    bool BlitzSpotify::queueAutomaticTrack(const SpotifyTrack& track)
    {
        if (!isAutoDJEnabled())
        {
            setError("AutoDJ is disabled.");
            return false;
        }

        return addToQueue(track.uri);
    }

    bool BlitzSpotify::queueAutomaticTracks(const std::vector<SpotifyTrack>& tracks)
    {
        if (!isAutoDJEnabled())
        {
            setError("AutoDJ is disabled.");
            return false;
        }

        if (tracks.empty())
        {
            setError("No tracks were provided.");
            return false;
        }

        for (const auto& track : tracks)
        {
            if (!addToQueue(track.uri))
            {
                return false;
            }
        }

        return true;
    }

    std::string BlitzSpotify::getLastError() const
    {
        Lock lock(mutex_);
        return lastError_;
    }

    long BlitzSpotify::getLastStatusCode() const
    {
        Lock lock(mutex_);
        return lastStatusCode_;
    }

    bool BlitzSpotify::isRateLimited() const
    {
        Lock lock(mutex_);
        return std::chrono::steady_clock::now() < rateLimitedUntil_;
    }

    void BlitzSpotify::clearError()
    {
        Lock lock(mutex_);
        lastError_.clear();
        lastStatusCode_ = 0;
    }

    void BlitzSpotify::clearOwnError()
    {
        Lock lock(mutex_);

        if (lastErrorThread_ == std::this_thread::get_id())
        {
            lastError_.clear();
            lastStatusCode_ = 0;
        }
    }

    void BlitzSpotify::setError(const std::string& message, long statusCode)
    {
        Lock lock(mutex_);
        lastError_ = message;
        lastStatusCode_ = statusCode;
        lastErrorThread_ = std::this_thread::get_id();
    }
}
