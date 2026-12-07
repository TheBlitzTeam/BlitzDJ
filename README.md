# BlitzDJ

An intelligent DJ that uses the Spotify Web API to pick and queue music automatically.

BlitzDJ is a C++17 core with a desktop app, a native Android app, and an iOS XCFramework with a C API for Swift.

## Features

- Automatic Spotify login with OAuth PKCE (no client secret needed) and saved sessions
- Local mode: plays your own mp3, flac, wav and ogg files with miniaudio, no Spotify account or Bluetooth speaker needed
- Local AutoDJ with crossfade, queue, shuffle, repeat and learning from skips, reading ID3, FLAC, Ogg and WAV tags
- Local audio levels songs by perceived loudness, fades on pause, resume and seek, and uses a volume curve that follows hearing
- Three-band equalizer (bass, mid, treble) for local music
- Favorite artists and tracks are saved and shared between Spotify and local mode
- DJ announcements with an offline male voice (Piper via sherpa-onnx): Portuguese uses "faber", English uses "ryan"
- Better local audio: loudness normalization, equal-power crossfades, silence trimming, a master limiter and music ducking under the voice
- AutoDJ that queues new tracks before the current one ends
- AutoDJ mixes the search query with the current artist, favorite artists and your top Spotify artists
- Ranking based on favorite artists, top artists, artist diversity and recent history
- Skips other versions of songs already played (remasters, live, feat.) and tracks already in the Spotify queue
- Learns from your listening: skipped artists and songs drop (the earlier the skip, the more), the ones you hear to the end rise, saved in `session.profile.json`
- Learns your taste by time of day and which artists you like after each other
- Spaces out recently played artists and explores more after several skips in a row
- Picks the next track as soon as a song starts, so queueing at the end is a single request
- Parallel search pages and requests that never block playback controls
- Candidate cache, adaptive polling and Retry-After handling to stay under Spotify rate limits
- Recovers from stale or inactive Spotify Connect devices automatically
- Playback controls, search, devices and volume
- Automatic token refresh and retries for rate limits and network errors
- Desktop app with the same design as Android (Dear ImGui + GLFW): album art, colors from the cover, AutoDJ, search and speakers
- Android app with Material 3 design, album art, dynamic colors, queue view and mini player
- Party mode on Android: keeps the screen awake and resumes music when a Bluetooth speaker reconnects
- Bluetooth speaker list, output switching and Spotify Connect devices on Android
- Proximity Bluetooth: nearby speakers sorted by signal strength, automatic connection to the closest paired speaker, and NFC tap to pair on Android
- Bluetooth device management on Linux (BlueZ)

## Platforms

| Platform | Output | HTTP backend |
| --- | --- | --- |
| Windows, Linux, macOS | `BlitzDJApp` desktop app | libcurl |
| Android | APK (`android/`) | `HttpURLConnection` through JNI |
| iOS | `BlitzDJ.xcframework` | `NSURLSession` |

## Spotify setup

1. Create an app at the [Spotify Developer Dashboard](https://developer.spotify.com/dashboard).
2. Add these redirect URIs:
   - Desktop: `http://127.0.0.1:8888/callback`
   - Android and iOS: `blitzdj://callback`
3. Copy the Client ID.

BlitzDJ only uses endpoints that are still available to Development Mode apps after the February 2026 Web API changes (search is limited to 10 results per page). Development Mode needs Spotify Premium and allows up to five users added in User Management.

BlitzDJ asks for `user-top-read` and `user-read-recently-played` to personalize AutoDJ. Sessions created before these scopes were added keep working, but log out and log in again to enable top artists and listening history.

## Local mode

BlitzDJ can play music without Spotify. Pick "This computer" (desktop) or "This phone" (Android) as the music source, or press the local music button on the login screen. Bluetooth is optional: the music plays on whatever output the system is using, including the built-in speaker, headphones or a Bluetooth speaker.

- Desktop: choose a folder in Settings > Music source. The default is your Music folder.
- Android: songs come from the phone's music library, after you allow access to audio files.
- iOS: call `blitzdj_set_source(handle, "local")` and `blitzdj_local_scan(handle, folder)`, or pass a JSON list to `blitzdj_local_set_library_json`.

Supported formats are mp3, flac, wav and ogg (Vorbis). The crossfade length goes from 0 to 12 seconds.

## DJ announcements

Turn on "DJ announcements" in the AutoDJ page. The voice model (about 65 MB) is downloaded once from the sherpa-onnx releases and kept next to the session file. The DJ introduces the first song with a greeting and then every song, every 2 songs or every 3 songs.

- Local mode: the voice plays over the start of the next song while the music is turned down.
- Spotify mode: the voice plays on this device and the Spotify volume is lowered through the Web API while the DJ talks, when the active device reports its volume.

The voice runtime is sherpa-onnx 1.13.8. Desktop builds download it with CMake and place it next to the executables (`-DBLITZDJ_BUNDLE_VOICE=OFF` skips it), Android downloads it with Gradle into the APK, and the iOS artifact ships `sherpa-onnx.xcframework` and `onnxruntime.xcframework`, which apps must link together with `BlitzDJ.xcframework`.

## Desktop

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBLITZDJ_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build
./build/BlitzDJApp
```

`BlitzDJApp` is the desktop app. It has five tabs: Player, Search, AutoDJ, Speakers (where the sound goes) and Settings.

Every push to `main` builds all platforms and publishes them as a GitHub pre-release.

Dependencies: CMake 3.21+, a C++17 compiler, libcurl, OpenGL, Git (to fetch miniaudio), and on Linux `gio-2.0` for Bluetooth plus the X11 development packages (`xorg-dev libgl1-mesa-dev`). GLFW, Dear ImGui and stb are downloaded automatically. Use `-DBLITZDJ_BUILD_GUI=OFF` to build only the core library and `-DBLITZDJ_ENABLE_BLUETOOTH=OFF` to skip Bluetooth.

BlitzDJ ships with the TheBlitzTeam Client ID (`BLITZDJ_SPOTIFY_CLIENT_ID` in CMake, `spotifyClientId` in `android/gradle.properties`). Set `SPOTIFY_CLIENT_ID` to use your own Spotify app.

On first run BlitzDJ opens the Spotify login in your browser. A local server on `127.0.0.1:8888` receives the callback, so the connection finishes automatically. If that port is busy, BlitzDJ falls back to pasting the redirected URL. The session is saved, so you only log in once.

## Android

```bash
cd android
gradle assembleRelease -PspotifyClientId=YOUR_CLIENT_ID
```

The Client ID can also be changed in the app. When there is no saved session, the app opens the Spotify login automatically and finishes it through the `blitzdj://callback` link. AutoDJ runs in a foreground service, so it keeps queueing music with the screen off. Spotify must be open on some device (the phone itself works).

## iOS

The CI builds `BlitzDJ.xcframework`. Add it to an Xcode project and use the C API from Swift:

```swift
import BlitzDJ

let dj = blitzdj_create(clientId, "blitzdj://callback", sessionPath)
```

Register `blitzdj` as a URL scheme and pass the callback URL to `blitzdj_handle_redirect`. See `include/BlitzDJBridge.h` for the full API.

## License

MIT
