#pragma once

#include "AudioOutputs.hpp"
#include "BlitzDJ.hpp"
#include "Bluetooth.hpp"
#include "ImageCache.hpp"
#include "TaskQueue.hpp"

#include <imgui.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace blitzdj::app
{
    struct Fonts
    {
        ImFont* regular = nullptr;
        ImFont* small = nullptr;
        ImFont* title = nullptr;
        ImFont* headline = nullptr;
        ImFont* display = nullptr;
    };

    class App
    {
    public:
        App();
        ~App();

        App(const App&) = delete;
        App& operator=(const App&) = delete;

        bool initialize();

        void setFonts(const Fonts& fonts, float scale);

        void update();

        void draw();

        bool wantsFastRefresh() const;

    private:
        using Clock = std::chrono::steady_clock;

        enum class Page
        {
            Player,
            AutoDJ,
            Search,
            Speakers,
            Settings
        };

        Fonts fonts_;
        float scale_ = 1.0f;

        std::filesystem::path settingsPath_;
        Json settings_ = Json::object();

        std::unique_ptr<BlitzDJ> dj_;
        std::unique_ptr<Bluetooth> bluetooth_;
        bool bluetoothReady_ = false;

        MainThread main_;

        Page page_ = Page::Player;

        bool authenticated_ = false;
        bool localMode_ = false;
        bool announcements_ = false;
        bool normalize_ = true;
        int announcementFrequency_ = 1;
        double targetLoudness_ = -14.0;
        bool scanningLocal_ = false;
        bool localScanned_ = false;
        std::size_t localCount_ = 0;
        int crossfadeSeconds_ = 6;
        char folderBuffer_[1024] = {};
        bool loggingIn_ = false;
        std::string loginError_;
        std::string configuredRedirect_;
        std::string manualLoginUrl_;
        bool manualLogin_ = false;
        char pasteBuffer_[2048] = {};
        std::shared_ptr<std::atomic<bool>> loginCancel_;

        bool hasPlayback_ = false;
        SpotifyPlayback playback_;
        Clock::time_point playbackAt_ = Clock::now();
        Clock::time_point lastPoll_ = Clock::time_point{};
        bool pollInFlight_ = false;
        std::string lastTrackId_;

        bool autoDJ_ = false;
        bool partyMode_ = false;
        bool pendingPartyAutoDJ_ = false;
        std::optional<SpotifyTrack> upNext_;
        int generation_ = 0;

        int localVolume_ = 100;
        bool localShuffle_ = false;
        std::string localRepeat_ = "off";
        Equalizer equalizer_;

        bool focusSearch_ = false;

        float seekFraction_ = 0.0f;
        bool seeking_ = false;
        float volumeFraction_ = 0.5f;
        bool changingVolume_ = false;

        std::vector<SpotifyTrack> queue_;
        std::vector<SpotifyTrack> suggestions_;
        std::vector<SpotifyTrack> results_;
        std::vector<SpotifyDevice> devices_;
        std::vector<BluetoothDevice> speakers_;
        std::vector<BluetoothDevice> nearby_;
        std::vector<AudioOutputDevice> outputs_;
        bool loadingOutputs_ = false;
        bool outputsLoaded_ = false;
        Clock::time_point lastOutputsRefresh_ = Clock::time_point{};

        bool loadingSuggestions_ = false;
        bool searching_ = false;
        bool searched_ = false;
        bool loadingSpeakers_ = false;
        bool scanning_ = false;
        bool scanned_ = false;
        bool loadingNearby_ = false;
        bool proximityConnect_ = false;
        bool proximityBusy_ = false;
        Clock::time_point scanUntil_ = Clock::time_point{};
        Clock::time_point lastNearbyRefresh_ = Clock::time_point{};
        Clock::time_point lastProximityCheck_ = Clock::time_point{};
        std::shared_ptr<std::atomic<bool>> stopping_ = std::make_shared<std::atomic<bool>>(false);

        char searchBuffer_[256] = {};
        char queryBuffer_[128] = {};

        std::string toast_;
        Clock::time_point toastUntil_ = Clock::time_point{};

        std::vector<std::string> connectedSpeakers_;
        std::vector<std::string> releasedSpeakers_;
        std::string lostSpeaker_;
        bool resumeAfterReconnect_ = false;
        Clock::time_point lastSpeakerCheck_ = Clock::time_point{};
        Clock::time_point lastReconnectAttempt_ = Clock::time_point{};

        ImVec4 artColor_ = ImVec4(0.1f, 0.1f, 0.12f, 1.0f);
        ImVec4 targetArtColor_ = ImVec4(0.1f, 0.1f, 0.12f, 1.0f);

        ImageCache images_{imageLoader_};
        TaskQueue imageLoader_{3};
        TaskQueue bluetoothQueue_{1};
        TaskQueue network_{1};

        void loadSettings();
        void saveSettings();

        void startLogin();
        void cancelLogin();
        void finishManualLogin();
        void logout();

        bool ready() const;
        void setSource(bool local);
        void scanLocal();
        void drawSourceCard(float width);
        void drawVoiceCard(float width);
        void drawSoundCard(float width);
        void drawPartyCard(float width);
        void drawAccountCard(float width);
        void drawSettings(float width);

        void refreshPlayback();
        void resetPlayback();
        void applyLocalState();
        void togglePlayback();
        void seekTo(int position);
        void changeVolume(int volume);
        void handleShortcuts();
        void restorePartyAutoDJ();
        void releaseSpeaker(const std::string& id);
        void claimSpeaker(const std::string& id);
        void drawEqualizer(float width);
        void loadQueue();
        void loadSuggestions();
        void search();
        void loadDevices();
        void loadSpeakers();
        void checkSpeakers();
        void loadOutputs();
        void startScan();
        void updateScan();
        void loadNearby();
        void checkProximity();
        void setProximityConnect(bool enabled);

        void setAutoDJ(bool enabled);
        void setPartyMode(bool enabled);
        void applyQuery(const std::string& query);

        void command(std::function<bool(BlitzDJ&)> action, const char* success = nullptr, bool refresh = true);

        void showToast(const std::string& message);

        int currentProgress() const;

        void drawBackground();
        void drawLogin();
        void drawPlayer(float width);
        void drawAutoDJ(float width);
        void drawSearch(float width);
        void drawSpeakers(float width);
        void drawMiniPlayer(float width);
        void drawBottomNav();
        void drawToast();
        void drawTrackList(const std::vector<SpotifyTrack>& tracks, const char* id, bool queueButton, bool playButton);
        void drawArt(const std::string& url, ImVec2 size, float rounding, bool thumbnail);

        void setPage(Page page);
    };
}
