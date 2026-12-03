package com.theblitzteam.blitzdj

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.provider.MediaStore
import androidx.core.content.ContextCompat
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

object LocalMusic {
    private val extensions = setOf("mp3", "flac", "wav", "ogg", "oga")

    fun permission(): String =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            Manifest.permission.READ_MEDIA_AUDIO
        } else {
            Manifest.permission.READ_EXTERNAL_STORAGE
        }

    fun hasPermission(context: Context): Boolean =
        ContextCompat.checkSelfPermission(context, permission()) == PackageManager.PERMISSION_GRANTED

    fun libraryJson(context: Context): String {
        val tracks = JSONArray()

        if (!hasPermission(context)) {
            return tracks.toString()
        }

        val collection = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            MediaStore.Audio.Media.getContentUri(MediaStore.VOLUME_EXTERNAL)
        } else {
            MediaStore.Audio.Media.EXTERNAL_CONTENT_URI
        }

        @Suppress("DEPRECATION")
        val projection = arrayOf(
            MediaStore.Audio.Media.DATA,
            MediaStore.Audio.Media.TITLE,
            MediaStore.Audio.Media.ARTIST,
            MediaStore.Audio.Media.ALBUM,
            MediaStore.Audio.Media.DURATION
        )

        val selection = "${MediaStore.Audio.Media.IS_MUSIC} != 0"
        val order = "${MediaStore.Audio.Media.ARTIST} COLLATE NOCASE, ${MediaStore.Audio.Media.TITLE} COLLATE NOCASE"

        runCatching {
            context.contentResolver.query(collection, projection, selection, null, order)?.use { cursor ->
                val pathColumn = cursor.getColumnIndexOrThrow(projection[0])
                val titleColumn = cursor.getColumnIndexOrThrow(projection[1])
                val artistColumn = cursor.getColumnIndexOrThrow(projection[2])
                val albumColumn = cursor.getColumnIndexOrThrow(projection[3])
                val durationColumn = cursor.getColumnIndexOrThrow(projection[4])

                while (cursor.moveToNext()) {
                    val path = cursor.getString(pathColumn) ?: continue
                    val extension = path.substringAfterLast('.', "").lowercase()

                    if (extension !in extensions || !File(path).canRead()) {
                        continue
                    }

                    val artist = cursor.getString(artistColumn).orEmpty()

                    tracks.put(JSONObject().apply {
                        put("path", path)
                        put("title", cursor.getString(titleColumn).orEmpty())
                        put("artist", if (artist == MediaStore.UNKNOWN_STRING) "" else artist)
                        put("album", cursor.getString(albumColumn).orEmpty())
                        put("duration_ms", cursor.getLong(durationColumn).coerceIn(0L, Int.MAX_VALUE.toLong()))
                    })
                }
            }
        }

        return tracks.toString()
    }
}
