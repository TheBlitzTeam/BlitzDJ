#include "Announcer.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>

namespace blitzdj
{
    namespace
    {
        constexpr std::size_t MAX_CLIPS = 8;

        const char* const PORTUGUESE[] = {
            "Agora no BlitzDJ: {title}, de {artist}.",
            "Essa é {title}, com {artist}.",
            "Segura essa: {artist}, com {title}.",
            "Bora continuar a festa com {artist}. Tocando {title}.",
            "Na sequência, {title}, de {artist}.",
            "Você está ouvindo o BlitzDJ. Agora, {artist} com {title}."
        };

        const char* const PORTUGUESE_NO_ARTIST[] = {
            "Agora no BlitzDJ: {title}.",
            "Essa é {title}.",
            "Segura essa: {title}.",
            "Bora continuar a festa. Tocando {title}.",
            "Na sequência, {title}.",
            "Você está ouvindo o BlitzDJ. Agora, {title}."
        };

        const char* const ENGLISH[] = {
            "Now on BlitzDJ: {title}, by {artist}.",
            "This is {title}, from {artist}.",
            "Turn it up: {artist}, with {title}.",
            "Let's keep the party going with {artist}. Here's {title}.",
            "Up next, {title}, by {artist}.",
            "You're listening to BlitzDJ. Here's {artist} with {title}."
        };

        const char* const ENGLISH_NO_ARTIST[] = {
            "Now on BlitzDJ: {title}.",
            "This is {title}.",
            "Turn it up: {title}.",
            "Let's keep the party going. Here's {title}.",
            "Up next, {title}.",
            "You're listening to BlitzDJ. Here's {title}."
        };

        constexpr int PHRASES = static_cast<int>(sizeof(ENGLISH) / sizeof(ENGLISH[0]));

        bool portuguese(const std::string& language)
        {
            return language.size() >= 2 &&
                std::tolower(static_cast<unsigned char>(language[0])) == 'p' &&
                std::tolower(static_cast<unsigned char>(language[1])) == 't';
        }

        std::string trim(const std::string& value)
        {
            const auto start = value.find_first_not_of(" \t-");

            if (start == std::string::npos)
            {
                return {};
            }

            const auto end = value.find_last_not_of(" \t-");
            return value.substr(start, end - start + 1);
        }

        std::string cleanTitle(const std::string& title)
        {
            std::string value = title;

            for (const char* marker : {" - ", " (", " [", " feat.", " ft."})
            {
                const auto found = value.find(marker);

                if (found != std::string::npos && found > 0)
                {
                    value = value.substr(0, found);
                }
            }

            return trim(value);
        }

        std::string cleanArtists(const SpotifyTrack& track, bool pt)
        {
            std::vector<std::string> artists = track.artists;

            if (artists.empty() && !track.artist.empty())
            {
                std::size_t start = 0;

                while (start <= track.artist.size())
                {
                    auto end = track.artist.find(", ", start);

                    if (end == std::string::npos)
                    {
                        end = track.artist.size();
                    }

                    const auto name = trim(track.artist.substr(start, end - start));

                    if (!name.empty())
                    {
                        artists.push_back(name);
                    }

                    start = end + 2;
                }
            }

            if (artists.empty())
            {
                return {};
            }

            if (artists.size() == 1)
            {
                return artists.front();
            }

            return artists[0] + (pt ? " e " : " and ") + artists[1];
        }

        std::string replace(std::string text, const std::string& key, const std::string& value)
        {
            for (auto found = text.find(key); found != std::string::npos; found = text.find(key, found + value.size()))
            {
                text.replace(found, key.size(), value);
            }

            return text;
        }

        std::string greeting(bool pt, int hour)
        {
            if (hour >= 5 && hour < 12)
            {
                return pt ? "Bom dia!" : "Good morning!";
            }

            if (hour >= 12 && hour < 18)
            {
                return pt ? "Boa tarde!" : "Good afternoon!";
            }

            return pt ? "Boa noite!" : "Good evening!";
        }

        int localHour()
        {
            const std::time_t now = std::time(nullptr);
            std::tm parts{};
#ifdef _WIN32
            localtime_s(&parts, &now);
#else
            localtime_r(&now, &parts);
#endif
            return parts.tm_hour;
        }
    }

    Announcer::Announcer(VoiceEngine& voice)
        : voice_(voice)
    {
        worker_ = std::thread([this] { run(); });
    }

    Announcer::~Announcer()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            jobs_.clear();
        }

        wake_.notify_all();

        if (worker_.joinable())
        {
            worker_.join();
        }
    }

    std::string Announcer::phrase(const SpotifyTrack& track, const std::string& language, const AnnouncementContext& context)
    {
        const bool pt = portuguese(language);
        const auto title = cleanTitle(track.name);
        const auto artist = cleanArtists(track, pt);

        if (title.empty())
        {
            return {};
        }

        if (context.first)
        {
            std::string text = greeting(pt, context.hour) + (pt ? " Aqui é o BlitzDJ. " : " This is BlitzDJ. ");
            text += artist.empty()
                ? (pt ? "Vamos começar com " + title + "." : "Let's start with " + title + ".")
                : (pt ? "Vamos começar com " + title + ", de " + artist + "." : "Let's start with " + title + ", by " + artist + ".");
            return text;
        }

        const int index = ((context.variant % PHRASES) + PHRASES) % PHRASES;
        const char* pattern = artist.empty()
            ? (pt ? PORTUGUESE_NO_ARTIST[index] : ENGLISH_NO_ARTIST[index])
            : (pt ? PORTUGUESE[index] : ENGLISH[index]);

        return replace(replace(pattern, "{title}", title), "{artist}", artist);
    }

    int Announcer::phraseCount(bool first)
    {
        return first ? 1 : PHRASES;
    }

    void Announcer::setEnabled(bool enabled)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            enabled_ = enabled;

            if (!enabled)
            {
                clips_.clear();
                decided_.clear();
            }
        }

        if (enabled)
        {
            warmUp();
        }
    }

    bool Announcer::isEnabled() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return enabled_;
    }

    void Announcer::setFrequency(int everyTracks)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        frequency_ = std::clamp(everyTracks, 1, 10);
    }

    int Announcer::getFrequency() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return frequency_;
    }

    void Announcer::setLanguage(const std::string& language)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (language_ == language)
            {
                return;
            }

            language_ = language;
            clips_.clear();
            decided_.clear();
        }

        voice_.setLanguage(language);

        if (isEnabled())
        {
            warmUp();
        }
    }

    std::string Announcer::getLanguage() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return language_;
    }

    void Announcer::warmUp()
    {
        post([this] { voice_.ensureReady(); });
    }

    bool Announcer::shouldAnnounce()
    {
        const bool announce = counter_ % frequency_ == 0;
        ++counter_;
        return announce;
    }

    std::string Announcer::nextPhrase(const SpotifyTrack& track)
    {
        AnnouncementContext context;
        context.hour = localHour();
        context.first = !greeted_;
        greeted_ = true;

        std::uniform_int_distribution<int> pick(0, PHRASES - 1);
        int variant = pick(random_);

        if (variant == lastVariant_)
        {
            variant = (variant + 1) % PHRASES;
        }

        lastVariant_ = variant;
        context.variant = variant;
        return phrase(track, language_, context);
    }

    void Announcer::prepare(const SpotifyTrack& track)
    {
        std::string text;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!enabled_ || track.id.empty() || decided_.count(track.id) != 0)
            {
                return;
            }

            const bool announce = shouldAnnounce();
            decided_[track.id] = announce;

            if (decided_.size() > MAX_CLIPS * 4)
            {
                decided_.clear();
                decided_[track.id] = announce;
            }

            if (!announce)
            {
                return;
            }

            text = nextPhrase(track);
        }

        if (text.empty())
        {
            return;
        }

        const auto id = track.id;

        post([this, id, text]
        {
            if (!voice_.ensureReady())
            {
                return;
            }

            auto clip = voice_.synthesize(text);

            if (!clip)
            {
                return;
            }

            std::lock_guard<std::mutex> lock(mutex_);

            if (!enabled_)
            {
                return;
            }

            if (clips_.size() >= MAX_CLIPS)
            {
                clips_.clear();
            }

            clips_[id] = std::move(*clip);
        });
    }

    std::optional<VoiceClip> Announcer::take(const std::string& trackId)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = clips_.find(trackId);

        if (found == clips_.end())
        {
            return std::nullopt;
        }

        auto clip = std::move(found->second);
        clips_.erase(found);
        return clip;
    }

    bool Announcer::hasDecided(const std::string& trackId) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return decided_.count(trackId) != 0;
    }

    bool Announcer::isPrepared(const std::string& trackId) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return clips_.count(trackId) != 0;
    }

    void Announcer::announceNow(const SpotifyTrack& track, Player player)
    {
        std::string text;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (!enabled_ || track.id.empty())
            {
                return;
            }

            decided_[track.id] = true;
            ++counter_;
            text = nextPhrase(track);
        }

        if (text.empty())
        {
            return;
        }

        post([this, text, player = std::move(player)]
        {
            if (!voice_.ensureReady())
            {
                return;
            }

            const auto clip = voice_.synthesize(text);

            if (clip && isEnabled())
            {
                player(*clip);
            }
        });
    }

    void Announcer::preview(Player player)
    {
        std::string text;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool pt = portuguese(language_);
            text = pt
                ? "Oi! Eu sou a voz do BlitzDJ. Vou apresentar as músicas da sua festa."
                : "Hey! I'm the voice of BlitzDJ. I'll introduce the songs at your party.";
        }

        post([this, text, player = std::move(player)]
        {
            if (!voice_.ensureReady())
            {
                return;
            }

            const auto clip = voice_.synthesize(text);

            if (clip)
            {
                player(*clip);
            }
        });
    }

    void Announcer::resetSession()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        greeted_ = false;
        counter_ = 0;
        clips_.clear();
        decided_.clear();
    }

    void Announcer::waitIdle()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        idle_.wait(lock, [this] { return jobs_.empty() && !working_; });
    }

    void Announcer::post(std::function<void()> job)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);

            if (stopping_)
            {
                return;
            }

            jobs_.push_back(std::move(job));
        }

        wake_.notify_one();
    }

    void Announcer::run()
    {
        while (true)
        {
            std::function<void()> job;

            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });

                if (stopping_)
                {
                    working_ = false;
                    idle_.notify_all();
                    return;
                }

                job = std::move(jobs_.front());
                jobs_.pop_front();
                working_ = true;
            }

            job();

            {
                std::lock_guard<std::mutex> lock(mutex_);
                working_ = false;
            }

            idle_.notify_all();
        }
    }
}
