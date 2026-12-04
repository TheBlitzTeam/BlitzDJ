#include "VoiceEngine.hpp"

#include "Archive.hpp"
#include "SherpaRuntime.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace blitzdj
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr const char* RELEASE_URL = "https://github.com/k2-fsa/sherpa-onnx/releases/download/tts-models/";
        constexpr const char* MARKER = ".blitzdj-installed";
        constexpr float SILENCE = 0.01f;
        constexpr float PEAK = 0.89f;
        constexpr int PAD_MS = 60;
        constexpr int EDGE_FADE_MS = 8;
        constexpr double HIGH_PASS_HZ = 80.0;

        std::string lower(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c)
            {
                return static_cast<char>(std::tolower(c));
            });

            return value;
        }

        std::string utf8(const fs::path& path)
        {
            return path.u8string();
        }

        std::vector<float> polish(const float* samples, std::size_t count, int sampleRate)
        {
            std::vector<float> output;

            if (count == 0 || sampleRate <= 0)
            {
                return output;
            }

            std::size_t first = 0;
            std::size_t last = count;

            while (first < count && std::abs(samples[first]) < SILENCE)
            {
                ++first;
            }

            while (last > first && std::abs(samples[last - 1]) < SILENCE)
            {
                --last;
            }

            if (first >= last)
            {
                return output;
            }

            const auto pad = static_cast<std::size_t>(sampleRate * PAD_MS / 1000);
            first = first > pad ? first - pad : 0;
            last = std::min(count, last + pad);

            output.assign(samples + first, samples + last);

            const double rc = 1.0 / (2.0 * 3.14159265358979 * HIGH_PASS_HZ);
            const double dt = 1.0 / static_cast<double>(sampleRate);
            const double alpha = rc / (rc + dt);
            double previousInput = output.front();
            double previousOutput = 0.0;
            float peak = 0.0f;

            for (auto& sample : output)
            {
                const double input = sample;
                const double filtered = alpha * (previousOutput + input - previousInput);
                previousInput = input;
                previousOutput = filtered;
                sample = static_cast<float>(filtered);
                peak = std::max(peak, std::abs(sample));
            }

            const float gain = peak > 0.0f ? PEAK / peak : 1.0f;
            const auto edge = std::min(output.size() / 2, static_cast<std::size_t>(sampleRate * EDGE_FADE_MS / 1000));

            for (std::size_t i = 0; i < output.size(); ++i)
            {
                float envelope = 1.0f;

                if (edge > 0 && i < edge)
                {
                    envelope = static_cast<float>(i) / static_cast<float>(edge);
                }
                else if (edge > 0 && i >= output.size() - edge)
                {
                    envelope = static_cast<float>(output.size() - 1 - i) / static_cast<float>(edge);
                }

                output[i] *= gain * envelope;
            }

            return output;
        }
    }

    const char* voiceStateName(VoiceState state)
    {
        switch (state)
        {
            case VoiceState::Unavailable: return "unavailable";
            case VoiceState::NotInstalled: return "not_installed";
            case VoiceState::Installed: return "installed";
            case VoiceState::Downloading: return "downloading";
            case VoiceState::Loading: return "loading";
            case VoiceState::Ready: return "ready";
            case VoiceState::Error: return "error";
        }

        return "error";
    }

    struct VoiceEngine::Impl
    {
        std::string dataDirectory;

        mutable std::mutex mutex;
        std::mutex workMutex;

        std::string language = "en";
        std::string archiveUrl;
        std::unique_ptr<HttpClient> http;

        VoiceState state = VoiceState::NotInstalled;
        std::string error;

        const sherpa::OfflineTts* tts = nullptr;
        int sampleRate = 22050;
        std::string loadedModel;

        VoiceModel model() const
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto value = VoiceEngine::modelFor(language);

            if (!archiveUrl.empty())
            {
                value.archiveUrl = archiveUrl;
            }

            return value;
        }

        fs::path directoryFor(const VoiceModel& value) const
        {
            return fs::u8path(dataDirectory) / "voices" / value.folder;
        }

        bool installed(const VoiceModel& value) const
        {
            std::error_code fileError;
            const auto directory = directoryFor(value);
            return fs::exists(directory / MARKER, fileError) && fs::exists(directory / value.model, fileError);
        }

        void setState(VoiceState value, const std::string& message = {})
        {
            std::lock_guard<std::mutex> lock(mutex);
            state = value;
            error = message;
        }

        void release()
        {
            const auto* runtime = sherpa::api();

            if (tts && runtime)
            {
                runtime->destroy(tts);
            }

            tts = nullptr;
            loadedModel.clear();
        }
    };

    VoiceEngine::VoiceEngine(std::string dataDirectory)
        : impl_(std::make_unique<Impl>())
    {
        impl_->dataDirectory = std::move(dataDirectory);

        if (!runtimeAvailable())
        {
            impl_->state = VoiceState::Unavailable;
            impl_->error = sherpa::loadError();
        }
        else if (impl_->installed(impl_->model()))
        {
            impl_->state = VoiceState::Installed;
        }
    }

    VoiceEngine::~VoiceEngine()
    {
        std::lock_guard<std::mutex> work(impl_->workMutex);
        impl_->release();
    }

    bool VoiceEngine::runtimeAvailable()
    {
        return sherpa::api() != nullptr;
    }

    VoiceModel VoiceEngine::modelFor(const std::string& language)
    {
        VoiceModel model;

        if (lower(language).rfind("pt", 0) == 0)
        {
            model.id = "pt_BR-faber-medium";
            model.language = "pt";
            model.lengthScale = 0.95f;
        }
        else
        {
            model.id = "en_US-ryan-medium";
            model.language = "en";
            model.lengthScale = 0.95f;
        }

        model.folder = "vits-piper-" + model.id;
        model.model = model.id + ".onnx";
        model.archiveUrl = std::string(RELEASE_URL) + model.folder + ".tar.bz2";
        return model;
    }

    void VoiceEngine::setLanguage(const std::string& language)
    {
        const auto previous = impl_->model().id;

        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->language = language.empty() ? "en" : language;
        }

        if (impl_->model().id == previous)
        {
            return;
        }

        std::lock_guard<std::mutex> work(impl_->workMutex);
        impl_->release();

        if (runtimeAvailable())
        {
            impl_->setState(impl_->installed(impl_->model()) ? VoiceState::Installed : VoiceState::NotInstalled);
        }
    }

    std::string VoiceEngine::getLanguage() const
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->language;
    }

    void VoiceEngine::setArchiveUrl(const std::string& url)
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->archiveUrl = url;
    }

    void VoiceEngine::setHttpClient(std::unique_ptr<HttpClient> client)
    {
        std::lock_guard<std::mutex> work(impl_->workMutex);
        impl_->http = std::move(client);
    }

    VoiceState VoiceEngine::getState() const
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->state;
    }

    std::string VoiceEngine::getError() const
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->error;
    }

    std::string VoiceEngine::getModelDirectory() const
    {
        return utf8(impl_->directoryFor(impl_->model()));
    }

    bool VoiceEngine::isInstalled() const
    {
        return impl_->installed(impl_->model());
    }

    bool VoiceEngine::install()
    {
        std::lock_guard<std::mutex> work(impl_->workMutex);
        const auto model = impl_->model();

        if (impl_->installed(model))
        {
            return true;
        }

        if (!impl_->http)
        {
            impl_->http = createDefaultHttpClient();
        }

        if (!impl_->http)
        {
            impl_->setState(VoiceState::Error, "Could not create HTTP client.");
            return false;
        }

        impl_->setState(VoiceState::Downloading);

        HttpRequest request;
        request.url = model.archiveUrl;
        request.timeoutSeconds = 900;
        request.followRedirects = true;

        const auto response = impl_->http->send(request);

        const bool localFile = request.url.rfind("file://", 0) == 0;
        const bool okStatus = localFile ? response.statusCode == 0 || response.statusCode == 200 : response.statusCode >= 200 && response.statusCode < 300;

        if (!response.error.empty() || !okStatus || response.body.empty())
        {
            const auto reason = !response.error.empty() ? response.error : "HTTP " + std::to_string(response.statusCode);
            impl_->setState(VoiceState::Error, "Could not download the DJ voice (" + reason + ").");
            return false;
        }

        impl_->setState(VoiceState::Loading);

        std::error_code fileError;
        const auto voices = fs::u8path(impl_->dataDirectory) / "voices";
        const auto staging = voices / (".staging-" + model.id);
        const auto target = impl_->directoryFor(model);

        fs::remove_all(staging, fileError);
        fs::create_directories(staging, fileError);

        std::string extractError;

        if (!extractTarBz2(response.body, utf8(staging), extractError))
        {
            fs::remove_all(staging, fileError);
            impl_->setState(VoiceState::Error, extractError);
            return false;
        }

        auto extracted = staging / model.folder;

        if (!fs::exists(extracted / model.model, fileError))
        {
            extracted = staging;
        }

        if (!fs::exists(extracted / model.model, fileError))
        {
            fs::remove_all(staging, fileError);
            impl_->setState(VoiceState::Error, "The DJ voice download is missing its model.");
            return false;
        }

        fs::remove_all(target, fileError);
        fs::rename(extracted, target, fileError);

        if (fileError)
        {
            fs::remove_all(staging, fileError);
            impl_->setState(VoiceState::Error, "Could not install the DJ voice.");
            return false;
        }

        fs::remove_all(staging, fileError);
        std::ofstream(target / MARKER) << model.id;
        impl_->setState(VoiceState::Installed);
        return true;
    }

    bool VoiceEngine::load()
    {
        std::lock_guard<std::mutex> work(impl_->workMutex);
        const auto* runtime = sherpa::api();

        if (!runtime)
        {
            impl_->setState(VoiceState::Unavailable, sherpa::loadError());
            return false;
        }

        const auto model = impl_->model();

        if (impl_->tts && impl_->loadedModel == model.id)
        {
            impl_->setState(VoiceState::Ready);
            return true;
        }

        if (!impl_->installed(model))
        {
            impl_->setState(VoiceState::NotInstalled);
            return false;
        }

        impl_->release();
        impl_->setState(VoiceState::Loading);

        const auto directory = impl_->directoryFor(model);
        const auto modelPath = utf8(directory / model.model);
        const auto tokensPath = utf8(directory / "tokens.txt");
        const auto dataPath = utf8(directory / "espeak-ng-data");

        sherpa::TtsConfig config{};
        config.model.vits.model = modelPath.c_str();
        config.model.vits.lexicon = "";
        config.model.vits.tokens = tokensPath.c_str();
        config.model.vits.data_dir = dataPath.c_str();
        config.model.vits.noise_scale = 0.667f;
        config.model.vits.noise_scale_w = 0.8f;
        config.model.vits.length_scale = model.lengthScale;
        config.model.vits.dict_dir = "";
        config.model.num_threads = 2;
        config.model.debug = 0;
        config.model.provider = "cpu";
        config.rule_fsts = "";
        config.rule_fars = "";
        config.max_num_sentences = 2;
        config.silence_scale = 0.2f;

        impl_->tts = runtime->create(&config);

        if (!impl_->tts)
        {
            impl_->setState(VoiceState::Error, "Could not load the DJ voice.");
            return false;
        }

        impl_->sampleRate = runtime->sampleRate(impl_->tts);
        impl_->loadedModel = model.id;
        impl_->setState(VoiceState::Ready);
        return true;
    }

    bool VoiceEngine::ensureReady()
    {
        if (!runtimeAvailable())
        {
            impl_->setState(VoiceState::Unavailable, sherpa::loadError());
            return false;
        }

        if (getState() == VoiceState::Ready)
        {
            std::lock_guard<std::mutex> work(impl_->workMutex);

            if (impl_->tts && impl_->loadedModel == impl_->model().id)
            {
                return true;
            }
        }

        return install() && load();
    }

    void VoiceEngine::unload()
    {
        std::lock_guard<std::mutex> work(impl_->workMutex);
        impl_->release();

        if (runtimeAvailable())
        {
            impl_->setState(impl_->installed(impl_->model()) ? VoiceState::Installed : VoiceState::NotInstalled);
        }
    }

    std::optional<VoiceClip> VoiceEngine::synthesize(const std::string& text)
    {
        std::lock_guard<std::mutex> work(impl_->workMutex);
        const auto* runtime = sherpa::api();

        if (!runtime || !impl_->tts || text.empty())
        {
            return std::nullopt;
        }

        const auto* audio = runtime->generate(impl_->tts, text.c_str(), 0, 1.0f);

        if (!audio)
        {
            return std::nullopt;
        }

        VoiceClip clip;
        clip.sampleRate = audio->sample_rate > 0 ? audio->sample_rate : impl_->sampleRate;
        clip.samples = polish(audio->samples, static_cast<std::size_t>(std::max(0, audio->n)), clip.sampleRate);
        runtime->destroyAudio(audio);

        if (clip.samples.empty())
        {
            return std::nullopt;
        }

        return clip;
    }
}
