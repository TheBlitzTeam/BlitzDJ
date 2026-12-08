package com.theblitzteam.blitzdj

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import org.json.JSONObject

class AutoDJService : Service() {
    private var focus: AudioFocus? = null
    @Volatile private var resumeOnGain = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopAutoDJ()
            return START_NOT_STICKY
        }

        val local = BlitzClient.isLocal(this)
        val playbackOnly = intent?.getBooleanExtra(EXTRA_PLAYBACK_ONLY, false) == true
        val notification = buildNotification(local)

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val type = if (local) {
                ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK
            } else {
                ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC
            }

            startForeground(NOTIFICATION_ID, notification, type)
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }

        if (local) {
            resumeOnGain = false
            acquireFocus()
        } else {
            releaseFocus()
        }

        if (playbackOnly && local) {
            return START_NOT_STICKY
        }

        BlitzClient.executor.execute {
            val handle = BlitzClient.handle(this)

            if (handle == 0L || !NativeBridge.startAutoDJ(handle)) {
                stopSelf()
            }
        }

        return START_NOT_STICKY
    }

    override fun onTimeout(startId: Int, fgsType: Int) {
        stopAutoDJ()
    }

    override fun onDestroy() {
        releaseFocus()
        val handle = BlitzClient.currentHandle()

        if (handle != 0L) {
            BlitzClient.executor.execute {
                NativeBridge.stopAutoDJ(handle)

                if (BlitzClient.isLocal(this)) {
                    NativeBridge.pause(handle)
                }
            }
        }

        super.onDestroy()
    }

    private fun acquireFocus() {
        val current = focus ?: AudioFocus(
            this,
            onPause = { transient -> pauseForFocus(transient) },
            onResume = { resumeAfterFocus() }
        ).also { focus = it }

        current.acquire()
    }

    private fun releaseFocus() {
        focus?.release()
        focus = null
        resumeOnGain = false
    }

    private fun pauseForFocus(transient: Boolean) {
        BlitzClient.executor.execute {
            val handle = BlitzClient.currentHandle()

            if (handle == 0L || !BlitzClient.isLocal(this)) {
                return@execute
            }

            val playing = runCatching {
                JSONObject(NativeBridge.playbackJson(handle)).optBoolean("playing")
            }.getOrDefault(false)

            resumeOnGain = transient && playing

            if (playing) {
                NativeBridge.pause(handle)
            }
        }
    }

    private fun resumeAfterFocus() {
        if (!resumeOnGain) {
            return
        }

        resumeOnGain = false

        BlitzClient.executor.execute {
            val handle = BlitzClient.currentHandle()

            if (handle != 0L && BlitzClient.isLocal(this)) {
                NativeBridge.play(handle)
            }
        }
    }

    private fun stopAutoDJ() {
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private fun buildNotification(local: Boolean): Notification {
        val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val channel = NotificationChannel(
                CHANNEL_ID,
                getString(R.string.channel_name),
                NotificationManager.IMPORTANCE_LOW
            )
            manager.createNotificationChannel(channel)
        }

        val immutable = PendingIntent.FLAG_IMMUTABLE

        val openIntent = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            immutable or PendingIntent.FLAG_UPDATE_CURRENT
        )

        val stopIntent = PendingIntent.getService(
            this,
            1,
            Intent(this, AutoDJService::class.java).setAction(ACTION_STOP),
            immutable or PendingIntent.FLAG_UPDATE_CURRENT
        )

        val builder = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            Notification.Builder(this, CHANNEL_ID)
        } else {
            @Suppress("DEPRECATION")
            Notification.Builder(this)
        }

        return builder
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(getString(if (local) R.string.notification_local_title else R.string.notification_title))
            .setContentText(
                if (local) getString(R.string.notification_local_text)
                else getString(R.string.notification_text, BlitzClient.savedQuery(this))
            )
            .setContentIntent(openIntent)
            .setOngoing(true)
            .addAction(Notification.Action.Builder(null, getString(R.string.stop), stopIntent).build())
            .build()
    }

    companion object {
        const val ACTION_STOP = "com.theblitzteam.blitzdj.STOP_AUTO_DJ"
        const val EXTRA_PLAYBACK_ONLY = "playback_only"

        private const val CHANNEL_ID = "auto_dj"
        private const val NOTIFICATION_ID = 1

        fun start(context: Context, playbackOnly: Boolean = false) {
            val intent = Intent(context, AutoDJService::class.java)
                .putExtra(EXTRA_PLAYBACK_ONLY, playbackOnly)

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                context.startForegroundService(intent)
            } else {
                context.startService(intent)
            }
        }

        fun stop(context: Context) {
            context.stopService(Intent(context, AutoDJService::class.java))
        }
    }
}
