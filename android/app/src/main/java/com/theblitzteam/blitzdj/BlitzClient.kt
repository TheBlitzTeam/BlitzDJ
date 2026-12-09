package com.theblitzteam.blitzdj

import android.content.Context
import java.io.File
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors

object BlitzClient {
    const val REDIRECT_URI = "blitzdj://callback"

    private const val PREFERENCES = "blitzdj"
    private const val KEY_CLIENT_ID = "client_id"
    private const val KEY_QUERY = "auto_dj_query"
    private const val KEY_PARTY = "party_mode"
    private const val KEY_PROXIMITY = "proximity_connect"
    private const val KEY_SOURCE = "music_source"
    private const val KEY_ANNOUNCEMENTS = "announcements"
    private const val KEY_ANNOUNCEMENT_FREQUENCY = "announcement_frequency"
    private const val KEY_NORMALIZE = "normalize"
    private const val KEY_LOUDNESS = "loudness_level"
    const val LOUDNESS_QUIET = "quiet"
    const val LOUDNESS_NORMAL = "normal"
    const val LOUDNESS_LOUD = "loud"
    private const val KEY_CROSSFADE = "crossfade_ms"

    const val SOURCE_SPOTIFY = "spotify"
    const val SOURCE_LOCAL = "local"

    val executor: ExecutorService = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "BlitzDJ-Worker").apply { isDaemon = true }
    }

    @Volatile
    var autoLoginAttempted = false

    private var handle = 0L
    private var activeClientId = ""

    fun savedClientId(context: Context): String {
        val stored = preferences(context).getString(KEY_CLIENT_ID, null)
        return if (stored.isNullOrBlank()) BuildConfig.SPOTIFY_CLIENT_ID else stored
    }

    fun saveClientId(context: Context, clientId: String) {
        preferences(context).edit().putString(KEY_CLIENT_ID, clientId.trim()).apply()
    }

    fun savedQuery(context: Context): String =
        preferences(context).getString(KEY_QUERY, null) ?: "party hits"

    fun saveQuery(context: Context, query: String) {
        preferences(context).edit().putString(KEY_QUERY, query.trim()).apply()
    }

    fun partyMode(context: Context): Boolean =
        preferences(context).getBoolean(KEY_PARTY, false)

    fun savePartyMode(context: Context, enabled: Boolean) {
        preferences(context).edit().putBoolean(KEY_PARTY, enabled).apply()
    }

    fun proximityConnect(context: Context): Boolean =
        preferences(context).getBoolean(KEY_PROXIMITY, false)

    fun saveProximityConnect(context: Context, enabled: Boolean) {
        preferences(context).edit().putBoolean(KEY_PROXIMITY, enabled).apply()
    }

    fun source(context: Context): String =
        preferences(context).getString(KEY_SOURCE, null) ?: SOURCE_SPOTIFY

    fun saveSource(context: Context, source: String) {
        preferences(context).edit().putString(KEY_SOURCE, source).apply()
    }

    fun isLocal(context: Context): Boolean = source(context) == SOURCE_LOCAL

    fun announcements(context: Context): Boolean =
        preferences(context).getBoolean(KEY_ANNOUNCEMENTS, false)

    fun saveAnnouncements(context: Context, enabled: Boolean) {
        preferences(context).edit().putBoolean(KEY_ANNOUNCEMENTS, enabled).apply()
    }

    fun announcementFrequency(context: Context): Int =
        preferences(context).getInt(KEY_ANNOUNCEMENT_FREQUENCY, 1).coerceIn(1, 3)

    fun saveAnnouncementFrequency(context: Context, everyTracks: Int) {
        preferences(context).edit().putInt(KEY_ANNOUNCEMENT_FREQUENCY, everyTracks).apply()
    }

    fun normalize(context: Context): Boolean =
        preferences(context).getBoolean(KEY_NORMALIZE, true)

    fun saveNormalize(context: Context, enabled: Boolean) {
        preferences(context).edit().putBoolean(KEY_NORMALIZE, enabled).apply()
    }

    fun loudnessLevel(context: Context): String =
        preferences(context).getString(KEY_LOUDNESS, LOUDNESS_NORMAL) ?: LOUDNESS_NORMAL

    fun saveLoudnessLevel(context: Context, level: String) {
        preferences(context).edit().putString(KEY_LOUDNESS, level).apply()
    }

    fun loudnessTarget(level: String): Double = when (level) {
        LOUDNESS_QUIET -> -19.0
        LOUDNESS_LOUD -> -11.0
        else -> -14.0
    }

    fun announcementLanguage(context: Context): String {
        val locales = context.resources.configuration.locales
        val language = if (locales.isEmpty) "en" else locales[0].language
        return if (language.startsWith("pt")) "pt" else "en"
    }

    fun crossfade(context: Context): Int =
        preferences(context).getInt(KEY_CROSSFADE, 6000)

    fun saveCrossfade(context: Context, milliseconds: Int) {
        preferences(context).edit().putInt(KEY_CROSSFADE, milliseconds).apply()
    }

    @Volatile
    var libraryLoaded = false

    fun loadLibrary(context: Context, handle: Long): Int {
        if (handle == 0L) {
            return 0
        }

        val count = NativeBridge.localSetLibrary(handle, LocalMusic.libraryJson(context))
        libraryLoaded = LocalMusic.hasPermission(context)
        return count.coerceAtLeast(0)
    }

    @Synchronized
    fun handle(context: Context): Long {
        val clientId = savedClientId(context)

        if (clientId.isBlank()) {
            return 0L
        }

        if (handle != 0L && clientId == activeClientId) {
            return handle
        }

        if (handle != 0L) {
            NativeBridge.destroy(handle)
        }

        val session = File(context.applicationContext.filesDir, "session.json").absolutePath
        handle = NativeBridge.create(clientId, REDIRECT_URI, session)
        activeClientId = clientId

        if (handle != 0L) {
            NativeBridge.setSearchQuery(handle, savedQuery(context))
            NativeBridge.setCrossfade(handle, crossfade(context))
            NativeBridge.setAnnouncementLanguage(handle, announcementLanguage(context))
            NativeBridge.setAnnouncementFrequency(handle, announcementFrequency(context))
            NativeBridge.setNormalize(handle, normalize(context))
            NativeBridge.setTargetLoudness(handle, loudnessTarget(loudnessLevel(context)))

            if (announcements(context)) {
                NativeBridge.setAnnouncements(handle, true)
            }
            NativeBridge.setSource(handle, source(context))
            libraryLoaded = false

            if (isLocal(context) && LocalMusic.hasPermission(context)) {
                loadLibrary(context, handle)
            }
        }

        return handle
    }

    @Synchronized
    fun currentHandle(): Long = handle

    private fun preferences(context: Context) =
        context.applicationContext.getSharedPreferences(PREFERENCES, Context.MODE_PRIVATE)
}
