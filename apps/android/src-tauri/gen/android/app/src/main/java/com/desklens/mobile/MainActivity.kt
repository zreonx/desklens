package com.desklens.mobile

import android.Manifest
import android.annotation.SuppressLint
import android.content.Context
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.Color
import android.hardware.SensorManager
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.OrientationEventListener
import android.view.Surface
import android.view.ViewGroup
import android.view.WindowManager
import android.webkit.JavascriptInterface
import android.webkit.WebView
import androidx.activity.SystemBarStyle
import androidx.activity.enableEdgeToEdge
import androidx.core.content.ContextCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import org.json.JSONObject

class MainActivity : TauriActivity() {
    private var previewView: NormalizedCameraTextureView? = null
    private var webViewRef: WebView? = null
    private var pendingActionAfterPermission: (() -> Unit)? = null
    private var displayListener: DisplayManager.DisplayListener? = null
    private var orientationListener: OrientationEventListener? = null
    private var lastTiltBucket: Int = 0

    override fun onCreate(savedInstanceState: Bundle?) {
        val bgDark = Color.parseColor("#0B0F17")
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.dark(bgDark),
            navigationBarStyle = SystemBarStyle.dark(bgDark)
        )
        super.onCreate(savedInstanceState)

        WindowInsetsControllerCompat(window, window.decorView).apply {
            isAppearanceLightStatusBars = false
            isAppearanceLightNavigationBars = false
        }

        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val dm = getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) {}
            override fun onDisplayRemoved(displayId: Int) {}
            override fun onDisplayChanged(displayId: Int) {
                syncViewsOnRotate()
            }
        }
        displayListener = listener
        dm?.registerDisplayListener(listener, Handler(Looper.getMainLooper()))

        // Detect physical phone tilt even if system Auto-Rotate is turned OFF
        orientationListener = object : OrientationEventListener(this, SensorManager.SENSOR_DELAY_NORMAL) {
            override fun onOrientationChanged(angle: Int) {
                if (angle == ORIENTATION_UNKNOWN) return
                val nextBucket = classifyWithHysteresis(angle, lastTiltBucket)
                if (nextBucket != lastTiltBucket) {
                    lastTiltBucket = nextBucket
                    CameraEngine.setPhysicalTiltDeg(nextBucket)
                    emitRotationState()
                }
            }
        }.also {
            if (it.canDetectOrientation()) it.enable()
        }

        StreamClient.setListener(this, object : StreamClient.Listener {
            override fun onEvent(event: JSONObject) {
                runOnUiThread {
                    val wv = webViewRef ?: return@runOnUiThread
                    wv.evaluateJavascript("window.__onDeskLensEvent && window.__onDeskLensEvent($event);", null)
                }
            }
        })
    }

    private fun classifyWithHysteresis(angle: Int, current: Int): Int {
        // Require crossing +/- 25 deg past 45/135/225/315 boundaries before flipping
        val a = ((angle % 360) + 360) % 360
        return when (current) {
            0 -> when {
                a in 65..115 -> 90
                a in 155..205 -> 180
                a in 245..295 -> 270
                else -> 0
            }
            90 -> when {
                a <= 25 || a >= 335 -> 0
                a in 155..205 -> 180
                a in 245..295 -> 270
                else -> 90
            }
            180 -> when {
                a <= 25 || a >= 335 -> 0
                a in 65..115 -> 90
                a in 245..295 -> 270
                else -> 180
            }
            270 -> when {
                a <= 25 || a >= 335 -> 0
                a in 65..115 -> 90
                a in 155..205 -> 180
                else -> 270
            }
            else -> 0
        }
    }

    private fun currentDisplayRotation(): Int {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display?.rotation ?: Surface.ROTATION_0
        } else {
            @Suppress("DEPRECATION")
            (getSystemService(Context.WINDOW_SERVICE) as? WindowManager)?.defaultDisplay?.rotation
                ?: Surface.ROTATION_0
        }
    }

    private fun syncViewsOnRotate() {
        if (orientationListener?.canDetectOrientation() != true) {
            CameraEngine.setDisplayRotationFallback(currentDisplayRotation())
        }
        previewView?.refreshTransform()
        emitRotationState()
        webViewRef?.parent?.let { p ->
            if (p is ViewGroup) ViewCompat.requestApplyInsets(p)
        }
    }

    private fun emitRotationState() {
        val rot = CameraEngine.getActiveStreamRotationDeg()
        val isPortrait = (rot == 90 || rot == 270)
        val payload = JSONObject()
            .put("type", "rotation_state")
            .put("mode", CameraEngine.getRotationMode())
            .put("stream_rot_deg", rot)
            .put("is_portrait", isPortrait)
        runOnUiThread {
            webViewRef?.evaluateJavascript("window.__onDeskLensEvent && window.__onDeskLensEvent($payload);", null)
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        syncViewsOnRotate()
    }

    @SuppressLint("SetJavaScriptEnabled", "AddJavascriptInterface")
    override fun onWebViewCreate(webView: WebView) {
        super.onWebViewCreate(webView)
        webViewRef = webView
        webView.setBackgroundColor(Color.TRANSPARENT)

        val parent = webView.parent as? ViewGroup
        if (parent != null) {
            parent.setBackgroundColor(Color.parseColor("#0B0F17"))
            if (previewView == null) {
                val camView = NormalizedCameraTextureView(this)
                previewView = camView
                parent.addView(
                    camView,
                    0,
                    ViewGroup.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.MATCH_PARENT
                    )
                )
            }

            // Enforce safe-area padding natively on the parent container so controls NEVER touch
            // the notch/status bar or the bottom navigation bar in portrait or landscape.
            ViewCompat.setOnApplyWindowInsetsListener(parent) { v, windowInsets ->
                val insets = windowInsets.getInsets(
                    WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
                )
                v.setPadding(insets.left, insets.top, insets.right, insets.bottom)
                WindowInsetsCompat.CONSUMED
            }
            ViewCompat.requestApplyInsets(parent)
        }

        webView.addJavascriptInterface(Bridge(), "DeskLensNative")
    }

    override fun onDestroy() {
        orientationListener?.disable()
        val dm = getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        displayListener?.let { dm?.unregisterDisplayListener(it) }
        StreamClient.disconnect(null)
        super.onDestroy()
    }

    private fun runWithCameraPermission(action: () -> Unit) {
        val granted = ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) ==
            PackageManager.PERMISSION_GRANTED
        if (granted) {
            action()
            return
        }
        pendingActionAfterPermission = action
        val perms = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            arrayOf(Manifest.permission.CAMERA, Manifest.permission.POST_NOTIFICATIONS)
        } else {
            arrayOf(Manifest.permission.CAMERA)
        }
        requestPermissions(perms) { ok ->
            val cb = pendingActionAfterPermission
            pendingActionAfterPermission = null
            if (ok == true) {
                cb?.invoke()
            } else {
                val err = JSONObject().put("type", "error").put("message", "Camera permission required")
                runOnUiThread {
                    webViewRef?.evaluateJavascript("window.__onDeskLensEvent && window.__onDeskLensEvent($err);", null)
                }
            }
        }
    }

    inner class Bridge {
        @JavascriptInterface
        fun connect(host: String, port: Int, width: Int, height: Int, fps: Int, facing: String) {
            runOnUiThread {
                runWithCameraPermission {
                    if (orientationListener?.canDetectOrientation() != true) {
                        CameraEngine.setDisplayRotationFallback(currentDisplayRotation())
                    }
                    StreamClient.connect(host, port, width, height, fps, facing)
                    emitRotationState()
                }
            }
        }

        @JavascriptInterface
        fun submitPasswordProof(proofHex: String) {
            StreamClient.submitPasswordProof(proofHex)
        }

        @JavascriptInterface
        fun disconnect() {
            StreamClient.disconnect("Disconnected by user")
        }

        @JavascriptInterface
        fun switchCamera(facing: String) {
            CameraEngine.reconfigure(this@MainActivity, facing = facing)
            emitRotationState()
        }

        @JavascriptInterface
        fun setResolution(width: Int, height: Int, fps: Int) {
            CameraEngine.reconfigure(this@MainActivity, width = width, height = height, fps = fps)
        }

        @JavascriptInterface
        fun setRotationMode(mode: String) {
            CameraEngine.setRotationMode(mode)
            emitRotationState()
        }

        @JavascriptInterface
        fun setTorch(enabled: Boolean) {
            CameraEngine.setFlash(enabled)
        }
    }
}
