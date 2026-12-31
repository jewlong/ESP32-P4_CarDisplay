package com.apillar.navstreamer

import android.app.Activity
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.ServiceInfo
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.IBinder
import android.util.Log
import androidx.core.app.NotificationCompat
import rikka.shizuku.Shizuku

class NavForegroundService : Service() {

    companion object {
        private const val TAG = "NavFgService"
        private const val CHANNEL_ID = "apillar_nav_channel"
        private const val NOTIF_ID = 1001

        const val ACTION_START_SHIZUKU = "com.apillar.navstreamer.START_SHIZUKU"
        const val ACTION_START_FALLBACK = "com.apillar.navstreamer.START_FALLBACK"
        const val ACTION_SET_SCREEN_OFF = "com.apillar.navstreamer.SET_SCREEN_OFF"
        const val ACTION_LAUNCH_MAPS = "com.apillar.navstreamer.LAUNCH_MAPS"
        const val ACTION_STOP = "com.apillar.navstreamer.STOP"

        const val EXTRA_DPI = "dpi"
        const val EXTRA_SCREEN_OFF = "screen_off"
        const val EXTRA_RESULT_CODE = "result_code"
        const val EXTRA_RESULT_DATA = "result_data"

        const val NAV_W = 1024
        const val NAV_H = 600

        @Volatile
        var runningMode: String = "IDLE" // IDLE | SHIZUKU | FALLBACK

        @Volatile
        var latestStatusText: String = "未啟動"

        @Volatile
        private var instance: NavForegroundService? = null

        fun queryStatusJson(): String {
            val svc = instance ?: return "{\"mode\":\"IDLE\"}"
            return svc.buildStatusJson()
        }
    }

    private var userService: INavUserService? = null
    private var userServiceArgs: Shizuku.UserServiceArgs? = null
    private var bindingInProgress = false
    private var pendingDpi = 160
    private var pendingScreenOff = false

    // MediaProjection fallback state
    private var mediaProjection: MediaProjection? = null
    private var fallbackVirtualDisplay: VirtualDisplay? = null
    private var fallbackStreamer: AdaptiveJpegStreamer? = null

    private val shizukuConn = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, binder: IBinder?) {
            bindingInProgress = false
            if (binder == null || !binder.pingBinder()) {
                Log.e(TAG, "Shizuku UserService binder dead")
                return
            }
            userService = INavUserService.Stub.asInterface(binder)
            try {
                userService?.startSession(NAV_W, NAV_H, pendingDpi, pendingScreenOff)
                runningMode = "SHIZUKU"
                latestStatusText = "Shizuku 虛擬螢幕運行中 (${NAV_W}x${NAV_H} @ ${pendingDpi}dpi)"
                updateNotification(latestStatusText)
            } catch (e: Exception) {
                Log.e(TAG, "startSession IPC failed: ${e.message}", e)
                latestStatusText = "Shizuku 啟動失敗: ${e.message}"
                stopEverything()
            }
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            Log.w(TAG, "Shizuku UserService disconnected")
            bindingInProgress = false
            userService = null
            if (runningMode == "SHIZUKU") {
                runningMode = "IDLE"
                latestStatusText = "Shizuku 服務已中斷"
            }
        }
    }

    override fun onCreate() {
        super.onCreate()
        instance = this
        createNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_START_SHIZUKU -> {
                pendingDpi = intent.getIntExtra(EXTRA_DPI, 160)
                pendingScreenOff = intent.getBooleanExtra(EXTRA_SCREEN_OFF, false)
                startAsForeground("啟動 Shizuku 1024×600 虛擬螢幕...", false)
                startShizukuSession()
            }
            ACTION_START_FALLBACK -> {
                pendingDpi = intent.getIntExtra(EXTRA_DPI, 160)
                val code = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
                val data = if (Build.VERSION.SDK_INT >= 33) {
                    intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(EXTRA_RESULT_DATA)
                }
                startAsForeground("啟動 MediaProjection 純顯示模式...", true)
                if (code == Activity.RESULT_OK && data != null) {
                    startFallbackSession(code, data, pendingDpi)
                } else {
                    stopEverything()
                }
            }
            ACTION_SET_SCREEN_OFF -> {
                val off = intent.getBooleanExtra(EXTRA_SCREEN_OFF, false)
                pendingScreenOff = off
                try {
                    userService?.setPhysicalScreenOff(off)
                } catch (e: Exception) {
                    Log.w(TAG, "setPhysicalScreenOff error: ${e.message}")
                }
            }
            ACTION_LAUNCH_MAPS -> {
                try {
                    userService?.launchGoogleMaps()
                } catch (e: Exception) {
                    Log.w(TAG, "launchGoogleMaps error: ${e.message}")
                }
            }
            ACTION_STOP -> {
                stopEverything()
                stopSelf()
            }
        }
        return START_NOT_STICKY
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onDestroy() {
        stopEverything()
        instance = null
        super.onDestroy()
    }

    private fun startAsForeground(text: String, useMediaProjectionType: Boolean) {
        val notif = buildNotification(text)
        if (Build.VERSION.SDK_INT >= 29 && useMediaProjectionType) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION)
        } else {
            startForeground(NOTIF_ID, notif)
        }
    }

    private fun startShizukuSession() {
        stopFallbackSession()
        if (userService != null) {
            try {
                userService?.startSession(NAV_W, NAV_H, pendingDpi, pendingScreenOff)
                runningMode = "SHIZUKU"
                return
            } catch (e: Exception) {
                Log.w(TAG, "Rebinding UserService: ${e.message}")
                userService = null
            }
        }

        if (bindingInProgress) {
            return
        }
        bindingInProgress = true
        val args = Shizuku.UserServiceArgs(ComponentName(this, NavUserService::class.java))
            .daemon(false)
            .processNameSuffix("nav_vd_service")
            .debuggable(true)
            .version(2)
        userServiceArgs = args
        try {
            Shizuku.bindUserService(args, shizukuConn)
        } catch (e: Exception) {
            bindingInProgress = false
            Log.e(TAG, "Shizuku.bindUserService failed: ${e.message}", e)
            latestStatusText = "無法綁定 Shizuku: ${e.message}"
            stopEverything()
        }
    }

    private fun startFallbackSession(resultCode: Int, data: Intent, dpi: Int) {
        stopShizukuSession()
        try {
            val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
            val mp = mpm.getMediaProjection(resultCode, data)
            mediaProjection = mp

            val streamer = AdaptiveJpegStreamer(NAV_W, NAV_H)
            val surface = streamer.start()
            fallbackStreamer = streamer

            fallbackVirtualDisplay = mp.createVirtualDisplay(
                "APillarNavFallback",
                NAV_W, NAV_H, dpi,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                surface, null, null
            )
            runningMode = "FALLBACK"
            latestStatusText = "MediaProjection 純顯示運行中 (TCP :5000)"
            updateNotification(latestStatusText)
        } catch (e: Exception) {
            Log.e(TAG, "Fallback start failed: ${e.message}", e)
            latestStatusText = "MediaProjection 啟動失敗: ${e.message}"
            stopEverything()
        }
    }

    private fun stopShizukuSession() {
        try {
            userService?.stopSession()
        } catch (_: Exception) {
        }
        val args = userServiceArgs
        if (args != null) {
            try {
                Shizuku.unbindUserService(args, shizukuConn, true)
            } catch (_: Exception) {
            }
            userServiceArgs = null
        }
        userService = null
    }

    private fun stopFallbackSession() {
        try {
            fallbackVirtualDisplay?.release()
        } catch (_: Exception) {
        }
        fallbackVirtualDisplay = null
        try {
            fallbackStreamer?.stop()
        } catch (_: Exception) {
        }
        fallbackStreamer = null
        try {
            mediaProjection?.stop()
        } catch (_: Exception) {
        }
        mediaProjection = null
    }

    private fun stopEverything() {
        stopShizukuSession()
        stopFallbackSession()
        runningMode = "IDLE"
        latestStatusText = "已停止"
    }

    private fun buildStatusJson(): String {
        if (runningMode == "SHIZUKU") {
            return try {
                userService?.statusJson ?: "{\"mode\":\"SHIZUKU\",\"active\":false}"
            } catch (e: Exception) {
                "{\"mode\":\"SHIZUKU\",\"err\":\"${e.message}\"}"
            }
        }
        if (runningMode == "FALLBACK") {
            val s = fallbackStreamer
            val conn = s?.isClientConnected == true
            val ip = s?.clientIp ?: ""
            val fps = s?.fps ?: 0
            val kbps = s?.kbps ?: 0
            val q = s?.lastQuality ?: 0
            return "{\"mode\":\"FALLBACK\",\"active\":true,\"connected\":$conn,\"ip\":\"$ip\",\"fps\":$fps,\"kbps\":$kbps,\"q\":$q}"
        }
        return "{\"mode\":\"IDLE\",\"active\":false}"
    }

    private fun createNotificationChannel() {
        val nm = getSystemService(NotificationManager::class.java)
        val ch = NotificationChannel(
            CHANNEL_ID,
            "A-Pillar 導航投屏服務",
            NotificationManager.IMPORTANCE_LOW
        )
        nm.createNotificationChannel(ch)
    }

    private fun buildNotification(text: String): Notification {
        val openIntent = PendingIntent.getActivity(
            this, 0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE
        )
        val stopIntent = PendingIntent.getService(
            this, 1,
            Intent(this, NavForegroundService::class.java).setAction(ACTION_STOP),
            PendingIntent.FLAG_IMMUTABLE
        )
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle("A-Pillar Nav Streamer")
            .setContentText(text)
            .setSmallIcon(android.R.drawable.ic_menu_directions)
            .setContentIntent(openIntent)
            .addAction(android.R.drawable.ic_media_pause, "停止", stopIntent)
            .setOngoing(true)
            .build()
    }

    private fun updateNotification(text: String) {
        val nm = getSystemService(NotificationManager::class.java)
        nm.notify(NOTIF_ID, buildNotification(text))
    }
}
