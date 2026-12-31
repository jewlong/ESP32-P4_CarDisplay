package com.apillar.navstreamer

import android.Manifest
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.Button
import android.widget.RadioGroup
import android.widget.TextView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.widget.SwitchCompat
import androidx.core.content.ContextCompat
import org.json.JSONObject
import rikka.shizuku.Shizuku

class MainActivity : AppCompatActivity() {

    private lateinit var tvShizukuStatus: TextView
    private lateinit var tvTelemetry: TextView
    private lateinit var rgDpi: RadioGroup
    private lateinit var swScreenOff: SwitchCompat
    private lateinit var btnStartStop: Button
    private lateinit var btnLaunchMaps: Button

    private val uiHandler = Handler(Looper.getMainLooper())
    private val pollRunnable = object : Runnable {
        override fun run() {
            refreshUi()
            uiHandler.postDelayed(this, 500)
        }
    }

    private val shizukuPermListener = Shizuku.OnRequestPermissionResultListener { _, _ ->
        refreshUi()
    }

    private val mediaProjectionLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { res ->
        if (res.resultCode == RESULT_OK && res.data != null) {
            val intent = Intent(this, NavForegroundService::class.java).apply {
                action = NavForegroundService.ACTION_START_FALLBACK
                putExtra(NavForegroundService.EXTRA_DPI, getSelectedDpi())
                putExtra(NavForegroundService.EXTRA_RESULT_CODE, res.resultCode)
                putExtra(NavForegroundService.EXTRA_RESULT_DATA, res.data)
            }
            ContextCompat.startForegroundService(this, intent)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)

        tvShizukuStatus = findViewById(R.id.tvShizukuStatus)
        tvTelemetry = findViewById(R.id.tvTelemetry)
        rgDpi = findViewById(R.id.rgDpi)
        swScreenOff = findViewById(R.id.swScreenOff)
        btnStartStop = findViewById(R.id.btnStartStop)
        btnLaunchMaps = findViewById(R.id.btnLaunchMaps)

        Shizuku.addRequestPermissionResultListener(shizukuPermListener)

        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 100)
        }

        btnStartStop.setOnClickListener {
            if (NavForegroundService.runningMode != "IDLE") {
                val stop = Intent(this, NavForegroundService::class.java)
                    .setAction(NavForegroundService.ACTION_STOP)
                startService(stop)
            } else {
                startStreaming()
            }
        }

        btnLaunchMaps.setOnClickListener {
            if (NavForegroundService.runningMode == "SHIZUKU") {
                val intent = Intent(this, NavForegroundService::class.java)
                    .setAction(NavForegroundService.ACTION_LAUNCH_MAPS)
                startService(intent)
            }
        }

        swScreenOff.setOnCheckedChangeListener { _, isChecked ->
            if (isChecked) {
                swScreenOff.isChecked = false
                startActivity(Intent(this, BlackoutActivity::class.java))
            }
        }
    }

    override fun onResume() {
        super.onResume()
        uiHandler.post(pollRunnable)
    }

    override fun onPause() {
        super.onPause()
        uiHandler.removeCallbacks(pollRunnable)
    }

    override fun onDestroy() {
        Shizuku.removeRequestPermissionResultListener(shizukuPermListener)
        super.onDestroy()
    }

    private fun isShizukuReady(): Boolean {
        return try {
            Shizuku.pingBinder() &&
                Shizuku.checkSelfPermission() == PackageManager.PERMISSION_GRANTED
        } catch (_: Throwable) {
            false
        }
    }

    private fun startStreaming() {
        val shizukuAlive = try {
            Shizuku.pingBinder()
        } catch (_: Throwable) {
            false
        }

        if (shizukuAlive) {
            if (Shizuku.checkSelfPermission() != PackageManager.PERMISSION_GRANTED) {
                Shizuku.requestPermission(200)
                return
            }
            val intent = Intent(this, NavForegroundService::class.java).apply {
                action = NavForegroundService.ACTION_START_SHIZUKU
                putExtra(NavForegroundService.EXTRA_DPI, getSelectedDpi())
                putExtra(NavForegroundService.EXTRA_SCREEN_OFF, false)
            }
            ContextCompat.startForegroundService(this, intent)
        } else {
            // Outdoor reboot fallback: MediaProjection view-only mode on TCP :5000
            val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
            mediaProjectionLauncher.launch(mpm.createScreenCaptureIntent())
        }
    }

    private fun getSelectedDpi(): Int {
        return when (rgDpi.checkedRadioButtonId) {
            R.id.rbDpi180 -> 180
            R.id.rbDpi200 -> 200
            else -> 160
        }
    }

    private fun refreshUi() {
        val shizukuAlive = try {
            Shizuku.pingBinder()
        } catch (_: Throwable) {
            false
        }
        val shizukuGranted = shizukuAlive && try {
            Shizuku.checkSelfPermission() == PackageManager.PERMISSION_GRANTED
        } catch (_: Throwable) {
            false
        }

        tvShizukuStatus.text = when {
            shizukuGranted -> "Shizuku：已連線且授權（Phase 2 完整模式：虛擬螢幕 + 多點觸控 + 偽息屏）"
            shizukuAlive -> "Shizuku：已啟動，請按「啟動導航投屏」授與權限"
            else -> "Shizuku：未啟動（將降級為 MediaProjection 純顯示模式）"
        }

        val mode = NavForegroundService.runningMode
        btnStartStop.text = if (mode == "IDLE") "啟動導航投屏 (TCP :5000)" else "停止導航投屏"
        btnLaunchMaps.isEnabled = (mode == "SHIZUKU")
        swScreenOff.isEnabled = shizukuAlive

        val raw = NavForegroundService.queryStatusJson()
        try {
            val j = JSONObject(raw)
            val active = j.optBoolean("active", false)
            val dispId = j.optInt("displayId", -1)
            val conn = j.optBoolean("connected", false)
            val ip = j.optString("ip", "")
            val fps = j.optInt("fps", 0)
            val kbps = j.optInt("kbps", 0)
            val q = j.optInt("q", 0)
            val err = j.optString("err", "")

            val sb = StringBuilder()
            sb.append("狀態：").append(mode).append(if (active) " (運行中)" else " (待命)").append("\n")
            if (dispId >= 0) sb.append("虛擬螢幕 ID：").append(dispId).append(" (1024×600)\n")
            sb.append("ESP32-P4：").append(if (conn) "已連線 ($ip)" else "等待連線 (:5000 / UDP :5001)").append("\n")
            sb.append("串流：").append(fps).append(" fps | ").append(kbps).append(" kbps | Q=").append(q)
            if (err.isNotEmpty()) sb.append("\n錯誤：").append(err)
            tvTelemetry.text = sb.toString()
        } catch (_: Exception) {
            tvTelemetry.text = NavForegroundService.latestStatusText
        }
    }
}
