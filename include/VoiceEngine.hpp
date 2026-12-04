#pragma once

#include "HttpClient.hpp"
#include "VoiceClip.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace blitzdj
{
    enum class VoiceState
    {
        Unavailable,
        NotInstalled,
        Installed,
        Downloading,
        Loading,
        Ready,
        Error
    };

    struct VoiceModel
    {
        std::string id;
        std::string language;
        std::string archiveUrl;
        std::string folder;
        std::string model;
        float lengthScale = 1.0f;
    };

    const char* voiceStateName(VoiceState state);

    class VoiceEngine
    {
    public:
        explicit VoiceEngine(std::string dataDirectory);
        ~VoiceEngine();

        VoiceEngine(const VoiceEngine&) = delete;
        VoiceEngine& operator=(const VoiceEngine&) = delete;

        static bool runtimeAvailable();
        static VoiceModel modelFor(const std::string& language);

        void setLanguage(const std::string& language);
        std::string getLanguage() const;

        void setArchiveUrl(const std::string& url);
        void setHttpClient(std::unique_ptr<HttpClient> client);

        VoiceState getState() const;
        std::string getError() const;
        std::string getModelDirectory() const;

        bool isInstalled() const;
        bool install();
        bool load();
        bool ensureReady();
        void unload();

        std::optional<VoiceClip> synthesize(const std::string& text);

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
}
