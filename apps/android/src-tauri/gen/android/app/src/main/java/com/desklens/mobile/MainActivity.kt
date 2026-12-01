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
import android.view.Display
import android.view.OrientationEventListener
import android.view.Surface
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.webkit.JavascriptInterface
import android.webkit.WebView
import android.widget.FrameLayout
import androidx.activity.SystemBarStyle
import androidx.activity.enableEdgeToEdge
import androidx.core.content.ContextCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import org.json.JSONObject
import java.util.concurrent.Executors

class MainActivity : TauriActivity() {
    private var rootContainer: FrameLayout? = null
    private var previewView: NormalizedCameraTextureView? = null
    private var webViewRef: WebView? = null
    private var pendingActionAfterPermission: (() -> Unit)? = null
    private var displayListener: DisplayManager.DisplayListener? = null
    private var orientationListener: OrientationEventListener? = null
    private var lastTiltBucket: Int = 0
    private val ioExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "DeskLensBridge").apply { isDaemon = true }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        val bgDark = Color.parseColor("#0B0F17")
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.dark(bgDark),
            navigationBarStyle = SystemBarStyle.dark(bgDark)
        )
        super.onCreate(savedInstanceState)
        window.decorView.setBackgroundColor(bgDark)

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
        val dm = getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        dm?.getDisplay(Display.DEFAULT_DISPLAY)?.let { return it.rotation }
        return try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                display?.rotation ?: Surface.ROTATION_0
            } else {
                @Suppress("DEPRECATION")
                (getSystemService(Context.WINDOW_SERVICE) as? WindowManager)?.defaultDisplay?.rotation
                    ?: Surface.ROTATION_0
            }
        } catch (_: Exception) {
            Surface.ROTATION_0
        }
    }

    private fun syncViewsOnRotate() {
        if (orientationListener?.canDetectOrientation() != true) {
            CameraEngine.setDisplayRotationFallback(currentDisplayRotation())
        }
        previewView?.refreshTransform()
        emitRotationState()
        val target: ViewGroup? = rootContainer ?: (webViewRef?.parent as? ViewGroup)
        target?.let { ViewCompat.requestApplyInsets(it) }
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

    private fun installSafeAreaInsets(container: ViewGroup) {
        ViewCompat.setOnApplyWindowInsetsListener(container) { v, windowInsets ->
            val sysBars = windowInsets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            val ime = windowInsets.getInsets(WindowInsetsCompat.Type.ime())
            v.setPadding(sysBars.left, sysBars.top, sysBars.right, maxOf(sysBars.bottom, ime.bottom))
            WindowInsetsCompat.CONSUMED
        }
        container.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) {
                ViewCompat.requestApplyInsets(v)
            }
            override fun onViewDetachedFromWindow(v: View) {}
        })
        if (container.isAttachedToWindow) {
            ViewCompat.requestApplyInsets(container)
        }
    }

    override fun setContentView(view: View?) {
        if (view is WebView) {
            val bgDark = Color.parseColor("#0B0F17")
            val container = FrameLayout(this).apply {
                setBackgroundColor(bgDark)
                layoutParams = ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT
                )
            }

            val camView = previewView ?: NormalizedCameraTextureView(this).also { previewView = it }
            (camView.parent as? ViewGroup)?.removeView(camView)
            container.addView(
                camView,
                0,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT
                )
            )

            (view.parent as? ViewGroup)?.removeView(view)
            view.setBackgroundColor(Color.TRANSPARENT)
            container.addView(
                view,
                1,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT
                )
            )

            rootContainer = container
            installSafeAreaInsets(container)
            super.setContentView(container)
        } else {
            super.setContentView(view)
        }
    }

    override fun onResume() {
        super.onResume()
        rootContainer?.let { ViewCompat.requestApplyInsets(it) }
    }

    @SuppressLint("SetJavaScriptEnabled", "AddJavascriptInterface")
    override fun onWebViewCreate(webView: WebView) {
        super.onWebViewCreate(webView)
        webViewRef = webView
        webView.setBackgroundColor(Color.TRANSPARENT)
        webView.addJavascriptInterface(Bridge(), "DeskLensNative")
        (webView.parent as? ViewGroup)?.let { parent ->
            installSafeAreaInsets(parent)
        }
    }

    override fun onDestroy() {
        orientationListener?.disable()
        val dm = getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        displayListener?.let { dm?.unregisterDisplayListener(it) }
        StreamClient.disconnect(null)
        ioExecutor.shutdownNow()
        super.onDestroy()
    }

    private fun emitMicState(enabled: Boolean) {
        val payload = JSONObject()
            .put("type", "mic_state")
            .put("enabled", enabled)
        runOnUiThread {
            webViewRef?.evaluateJavascript("window.__onDeskLensEvent && window.__onDeskLensEvent($payload);", null)
        }
    }

    private fun runWithCameraPermission(includeMic: Boolean, action: () -> Unit) {
        val needPerms = mutableListOf<String>()
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            needPerms.add(Manifest.permission.CAMERA)
        }
        if (includeMic && ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            needPerms.add(Manifest.permission.RECORD_AUDIO)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            needPerms.add(Manifest.permission.POST_NOTIFICATIONS)
        }
        if (needPerms.isEmpty()) {
            action()
            return
        }
        pendingActionAfterPermission = action
        requestPermissions(needPerms.toTypedArray()) { ok ->
            val cb = pendingActionAfterPermission
            pendingActionAfterPermission = null
            if (ok == true) {
                cb?.invoke()
            } else {
                val camGranted = ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) ==
                    PackageManager.PERMISSION_GRANTED
                if (camGranted) {
                    StreamClient.setDesiredMicEnabled(false)
                    emitMicState(false)
                    cb?.invoke()
                } else {
                    val err = JSONObject().put("type", "error").put("message", "Camera permission required")
                    runOnUiThread {
                        webViewRef?.evaluateJavascript("window.__onDeskLensEvent && window.__onDeskLensEvent($err);", null)
                    }
                }
            }
        }
    }

    private fun runWithMicPermission(action: (Boolean) -> Unit) {
        val granted = ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) ==
            PackageManager.PERMISSION_GRANTED
        if (granted) {
            action(true)
            return
        }
        requestPermissions(arrayOf(Manifest.permission.RECORD_AUDIO)) { ok ->
            action(ok == true)
        }
    }

    inner class Bridge {
        @JavascriptInterface
        fun connect(host: String, port: Int, width: Int, height: Int, fps: Int, facing: String) {
            connect(host, port, width, height, fps, facing, false)
        }

        @JavascriptInterface
        fun connect(host: String, port: Int, width: Int, height: Int, fps: Int, facing: String, micEnabled: Boolean) {
            runOnUiThread {
                StreamClient.setDesiredMicEnabled(micEnabled)
                runWithCameraPermission(micEnabled) {
                    if (orientationListener?.canDetectOrientation() != true) {
                        CameraEngine.setDisplayRotationFallback(currentDisplayRotation())
                    }
                    StreamClient.connect(host, port, width, height, fps, facing, micEnabled)
                    emitRotationState()
                }
            }
        }

        @JavascriptInterface
        fun setMicEnabled(enabled: Boolean) {
            runOnUiThread {
                if (!enabled) {
                    StreamClient.setDesiredMicEnabled(false)
                    emitMicState(false)
                    ioExecutor.execute {
                        AudioEngine.stop()
                    }
                    return@runOnUiThread
                }
                runWithMicPermission { granted ->
                    if (granted) {
                        StreamClient.setDesiredMicEnabled(true)
                        if (StreamClient.isConnected()) {
                            DeskLensForegroundService.start(this@MainActivity)
                            ioExecutor.execute {
                                val started = AudioEngine.start(this@MainActivity)
                                if (!started) {
                                    StreamClient.setDesiredMicEnabled(false)
                                }
                                emitMicState(started)
                            }
                        } else {
                            emitMicState(true)
                        }
                    } else {
                        StreamClient.setDesiredMicEnabled(false)
                        emitMicState(false)
                        val err = JSONObject().put("type", "error").put("message", "Microphone permission required")
                        webViewRef?.evaluateJavascript("window.__onDeskLensEvent && window.__onDeskLensEvent($err);", null)
                    }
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
