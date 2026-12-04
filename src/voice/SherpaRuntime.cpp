#include "SherpaRuntime.hpp"

#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <vector>

#if defined(BLITZDJ_VOICE_STATIC)
#elif defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

#if defined(BLITZDJ_VOICE_STATIC)
extern "C"
{
    const blitzdj::sherpa::OfflineTts* SherpaOnnxCreateOfflineTts(const blitzdj::sherpa::TtsConfig*);
    void SherpaOnnxDestroyOfflineTts(const blitzdj::sherpa::OfflineTts*);
    const blitzdj::sherpa::GeneratedAudio* SherpaOnnxOfflineTtsGenerate(const blitzdj::sherpa::OfflineTts*, const char*, std::int32_t, float);
    void SherpaOnnxDestroyOfflineTtsGeneratedAudio(const blitzdj::sherpa::GeneratedAudio*);
    std::int32_t SherpaOnnxOfflineTtsSampleRate(const blitzdj::sherpa::OfflineTts*);
}
#endif

namespace blitzdj::sherpa
{
    namespace
    {
        std::once_flag once;
        Api loaded{};
        bool available = false;
        std::string failure;

#if !defined(BLITZDJ_VOICE_STATIC)
        namespace fs = std::filesystem;

#if defined(_WIN32)
        constexpr const char* LIBRARY_NAME = "sherpa-onnx-c-api.dll";
        using Handle = HMODULE;
#elif defined(__APPLE__)
        constexpr const char* LIBRARY_NAME = "libsherpa-onnx-c-api.dylib";
        using Handle = void*;
#else
        constexpr const char* LIBRARY_NAME = "libsherpa-onnx-c-api.so";
        using Handle = void*;
#endif

        fs::path executableDirectory()
        {
#if defined(_WIN32)
            std::vector<wchar_t> buffer(32768);
            const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));

            if (length == 0)
            {
                return {};
            }

            return fs::path(std::wstring(buffer.data(), length)).parent_path();
#elif defined(__APPLE__)
            std::uint32_t size = 0;
            _NSGetExecutablePath(nullptr, &size);
            std::vector<char> buffer(size + 1, '\0');

            if (_NSGetExecutablePath(buffer.data(), &size) != 0)
            {
                return {};
            }

            std::error_code error;
            const auto path = fs::weakly_canonical(fs::path(buffer.data()), error);
            return (error ? fs::path(buffer.data()) : path).parent_path();
#elif defined(__ANDROID__)
            return {};
#else
            std::error_code error;
            const auto path = fs::read_symlink("/proc/self/exe", error);
            return error ? fs::path() : path.parent_path();
#endif
        }

        Handle open(const fs::path& path)
        {
#if defined(_WIN32)
            return LoadLibraryExW(path.wstring().c_str(), nullptr, path.is_absolute() ? LOAD_WITH_ALTERED_SEARCH_PATH : 0);
#else
            return dlopen(path.string().c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
        }

        void* symbol(Handle handle, const char* name)
        {
#if defined(_WIN32)
            return reinterpret_cast<void*>(GetProcAddress(handle, name));
#else
            return dlsym(handle, name);
#endif
        }

        std::vector<fs::path> candidates()
        {
            std::vector<fs::path> paths;

            if (const char* custom = std::getenv("BLITZDJ_SHERPA_LIBRARY"); custom && *custom)
            {
                paths.emplace_back(custom);
            }

            const auto directory = executableDirectory();

            if (!directory.empty())
            {
                paths.push_back(directory / LIBRARY_NAME);
                paths.push_back(directory / "lib" / LIBRARY_NAME);
                paths.push_back(directory.parent_path() / "lib" / LIBRARY_NAME);
                paths.push_back(directory.parent_path() / "Frameworks" / LIBRARY_NAME);
            }

            paths.emplace_back(LIBRARY_NAME);
            return paths;
        }

        template <typename Function>
        bool bind(Handle handle, Function& target, const char* name)
        {
            target = reinterpret_cast<Function>(symbol(handle, name));
            return target != nullptr;
        }
#endif

        void load()
        {
#if defined(BLITZDJ_VOICE_STATIC)
            loaded.create = &SherpaOnnxCreateOfflineTts;
            loaded.destroy = &SherpaOnnxDestroyOfflineTts;
            loaded.generate = &SherpaOnnxOfflineTtsGenerate;
            loaded.destroyAudio = &SherpaOnnxDestroyOfflineTtsGeneratedAudio;
            loaded.sampleRate = &SherpaOnnxOfflineTtsSampleRate;
            available = true;
#else
            for (const auto& path : candidates())
            {
                Handle handle = open(path);

                if (!handle)
                {
                    continue;
                }

                const bool complete =
                    bind(handle, loaded.create, "SherpaOnnxCreateOfflineTts") &&
                    bind(handle, loaded.destroy, "SherpaOnnxDestroyOfflineTts") &&
                    bind(handle, loaded.generate, "SherpaOnnxOfflineTtsGenerate") &&
                    bind(handle, loaded.destroyAudio, "SherpaOnnxDestroyOfflineTtsGeneratedAudio") &&
                    bind(handle, loaded.sampleRate, "SherpaOnnxOfflineTtsSampleRate");

                if (complete)
                {
                    available = true;
                    return;
                }
            }

            failure = std::string("The DJ voice engine (") + LIBRARY_NAME + ") is not installed with this build.";
#endif
        }
    }

    const Api* api()
    {
        std::call_once(once, load);
        return available ? &loaded : nullptr;
    }

    std::string loadError()
    {
        std::call_once(once, load);
        return failure;
    }
}
