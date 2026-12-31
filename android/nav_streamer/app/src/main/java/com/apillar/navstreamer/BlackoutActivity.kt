package com.apillar.navstreamer

import android.os.Bundle
import android.view.GestureDetector
import android.view.MotionEvent
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import androidx.appcompat.app.AppCompatActivity

/**
 * Pure #000000 OLED blackout screen with FLAG_KEEP_SCREEN_ON and minimum brightness.
 * On AMOLED/OLED panels (e.g. Galaxy Note 20), #000000 pixels emit zero light and prevent burn-in,
 * while keeping SurfaceFlinger / Adreno HWC awake so the Shizuku VirtualDisplay never goes black.
 * Double-tap anywhere (or press Back) to exit.
 */
class BlackoutActivity : AppCompatActivity() {

    private lateinit var gestureDetector: GestureDetector

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        val lp = window.attributes
        lp.screenBrightness = 0.01f
        window.attributes = lp

        val blackView = View(this).apply {
            setBackgroundColor(0xFF000000.toInt())
        }
        setContentView(blackView)

        window.insetsController?.let { ctrl ->
            ctrl.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
            ctrl.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }

        gestureDetector = GestureDetector(this, object : GestureDetector.SimpleOnGestureListener() {
            override fun onDoubleTap(e: MotionEvent): Boolean {
                finish()
                return true
            }
        })

        blackView.setOnTouchListener { _, event ->
            gestureDetector.onTouchEvent(event)
            true
        }
    }
}
