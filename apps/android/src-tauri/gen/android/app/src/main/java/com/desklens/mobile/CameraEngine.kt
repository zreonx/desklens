package com.desklens.mobile

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.SurfaceTexture
import android.hardware.display.DisplayManager
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CameraMetadata
import android.hardware.camera2.CaptureRequest
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.Process
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.Display
import android.view.Surface
import android.view.WindowManager
import org.json.JSONObject
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.abs

object CameraEngine {
    private const val TAG = "DeskLensCamera"

    interface PreviewListener {
        fun onCameraConfigChanged(width: Int, height: Int, sensorOrientation: Int, isFront: Boolean)
    }

    private data class QueuedFrame(
        val isKey: Boolean,
        val seq: Long,
        val tsUs: Long,
        val rotDeg: Int,
        val mirrorX: Boolean,
        val spsPps: ByteArray?,
        val nal: ByteArray
    )

    private val streaming = AtomicBoolean(false)
    private var bgThread: HandlerThread? = null
    private var bgHandler: Handler? = null
    private var cameraDevice: CameraDevice? = null
    private var cameraChars: CameraCharacteristics? = null
    private var captureSession: CameraCaptureSession? = null
    private var encoder: MediaCodec? = null
    private var encoderSurface: Surface? = null
    @Volatile private var previewSurface: Surface? = null
    @Volatile private var previewListener: PreviewListener? = null
    private var drainThread: Thread? = null
    private var senderThread: Thread? = null
    private val senderLock = Object()
    private var pendingFrame: QueuedFrame? = null
    private var waitingForKeyframe = false

    private var activeFacing: String = "back"
    private var activeFlash: Boolean = false
    private var activeWidth = 1280
    private var activeHeight = 720
    private var previewWidth = 1280
    private var previewHeight = 720
    private var activeFps = 30
    private var activeSensorOrientation = 90
    private val physicalTiltDeg = AtomicInteger(0)
    @Volatile private var rotationMode: String = "auto"
    private val frameCounter = AtomicLong(0)
    @Volatile private var cachedCodecConfig: ByteArray? = null

    fun setPreviewListener(listener: PreviewListener?) {
        previewListener = listener
        listener?.onCameraConfigChanged(previewWidth, previewHeight, activeSensorOrientation, activeFacing == "front")
    }

    fun attachPreviewSurface(surface: Surface?) {
        previewSurface = surface
        val cam = cameraDevice
        val handler = bgHandler
        if (cam != null && handler != null && surface != null && surface.isValid) {
            handler.post { reconfigureCaptureSession() }
        }
    }

    fun setPhysicalTiltDeg(tiltDeg: Int) {
        val norm = ((tiltDeg % 360) + 360) % 360
        physicalTiltDeg.set(norm)
    }

    fun setDisplayRotationFallback(surfaceRotation: Int) {
        // OrientationEventListener yields: 0 = upright portrait, 270 = landscape left, 90 = landscape right.
        val mapped = when (surfaceRotation) {
            Surface.ROTATION_90 -> 270
            Surface.ROTATION_180 -> 180
            Surface.ROTATION_270 -> 90
            else -> 0
        }
        physicalTiltDeg.set(mapped)
    }

    fun setRotationMode(mode: String) {
        rotationMode = mode
        if (streaming.get()) {
            requestKeyframe()
        }
    }

    fun getRotationMode(): String = rotationMode

    fun getActiveStreamRotationDeg(): Int = computeStreamRotationDeg()

    private fun computeStreamRotationDeg(): Int {
        when (rotationMode) {
            "0" -> return 0
            "90" -> return 90
            "180" -> return 180
            "270" -> return 270
        }
        val displayRot = when (physicalTiltDeg.get()) {
            270 -> 90
            180 -> 180
            90 -> 270
            else -> 0
        }
        return if (activeFacing == "front") {
            (activeSensorOrientation + displayRot) % 360
        } else {
            (activeSensorOrientation - displayRot + 360) % 360
        }
    }

    private fun readDeviceRotation(context: Context): Int {
        val dm = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        dm?.getDisplay(Display.DEFAULT_DISPLAY)?.let { return it.rotation }
        return try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                context.display?.rotation ?: Surface.ROTATION_0
            } else {
                @Suppress("DEPRECATION")
                (context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager)?.defaultDisplay?.rotation
                    ?: Surface.ROTATION_0
            }
        } catch (_: Exception) {
            Surface.ROTATION_0
        }
    }

    private fun defaultBitrateKbps(width: Int, fps: Int): Int {
        return when {
            width >= 1920 && fps >= 60 -> 8500
            width >= 1920 -> 5500
            width >= 1280 && fps >= 60 -> 4800
            width >= 1280 -> 3000
            fps >= 60 -> 2400
            else -> 1500
        }
    }

    private fun selectStandardCameraId(mgr: CameraManager, targetLens: Int): String? {
        val preferredDefault = if (targetLens == CameraCharacteristics.LENS_FACING_FRONT) "1" else "0"
        val candidates = mgr.cameraIdList.filter { id ->
            val chars = mgr.getCameraCharacteristics(id)
            val facingMatch = chars.get(CameraCharacteristics.LENS_FACING) == targetLens
            val caps = chars.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES) ?: intArrayOf()
            val backwardCompat = caps.contains(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE)
            facingMatch && backwardCompat
        }
        if (candidates.contains(preferredDefault)) return preferredDefault
        return candidates.minByOrNull { id ->
            val fl = mgr.getCameraCharacteristics(id)
                .get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)
                ?.firstOrNull() ?: 4.5f
            abs(fl - 4.5f)
        } ?: mgr.cameraIdList.firstOrNull()
    }

    private fun chooseEncoderSize(chars: CameraCharacteristics, targetW: Int, targetH: Int): Size {
        val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: return Size(targetW, targetH)
        val rawChoices = map.getOutputSizes(MediaCodec::class.java)
            ?: map.getOutputSizes(SurfaceTexture::class.java)
            ?: return Size(targetW, targetH)
        val valid = rawChoices.filter { s ->
            (s.width % 2 == 0) && (s.height % 2 == 0) &&
                s.width in 320..1920 && s.height in 240..1080
        }
        val pool = if (valid.isNotEmpty()) valid else rawChoices.toList()
        pool.firstOrNull { it.width == targetW && it.height == targetH }?.let { return it }
        return pool.minByOrNull { abs(it.width - targetW) + abs(it.height - targetH) }
            ?: Size(targetW, targetH)
    }

    private fun choosePreviewSize(chars: CameraCharacteristics, targetW: Int, targetH: Int): Size {
        val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: return Size(targetW, targetH)
        val choices = map.getOutputSizes(SurfaceTexture::class.java) ?: return Size(targetW, targetH)
        val targetRatio = targetW.toFloat() / targetH.toFloat()
        val sameAspect = choices.filter { s ->
            abs((s.width.toFloat() / s.height.toFloat()) - targetRatio) < 0.08f &&
                s.width <= 1920 && s.height <= 1080
        }
        val pool = if (sameAspect.isNotEmpty()) sameAspect else choices.filter { it.width <= 1920 }
        return pool.minByOrNull { abs(it.width - targetW) + abs(it.height - targetH) } ?: Size(targetW, targetH)
    }

    private fun activeTargets(): List<Surface> = buildList {
        encoderSurface?.let { if (it.isValid) add(it) }
        previewSurface?.let { if (it.isValid) add(it) }
    }

    private fun buildCaptureRequest(camera: CameraDevice, targets: List<Surface>, flashTorch: Boolean): CaptureRequest.Builder {
        val chars = cameraChars
        return camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
            for (t in targets) addTarget(t)
            set(CaptureRequest.CONTROL_MODE, CameraMetadata.CONTROL_MODE_AUTO)
            set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO)
            set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON)
            set(CaptureRequest.CONTROL_AWB_MODE, CaptureRequest.CONTROL_AWB_MODE_AUTO)
            set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE, CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_OFF)
            set(CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE, CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE_OFF)
            set(CaptureRequest.EDGE_MODE, CaptureRequest.EDGE_MODE_FAST)
            set(CaptureRequest.NOISE_REDUCTION_MODE, CaptureRequest.NOISE_REDUCTION_MODE_FAST)
            set(CaptureRequest.COLOR_CORRECTION_ABERRATION_MODE, CaptureRequest.COLOR_CORRECTION_ABERRATION_MODE_FAST)

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                val zoomRange = chars?.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE)
                if (zoomRange != null) {
                    set(CaptureRequest.CONTROL_ZOOM_RATIO, 1.0f.coerceIn(zoomRange.lower, zoomRange.upper))
                }
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                val dcModes = chars?.get(CameraCharacteristics.DISTORTION_CORRECTION_AVAILABLE_MODES) ?: intArrayOf()
                when {
                    dcModes.contains(CaptureRequest.DISTORTION_CORRECTION_MODE_HIGH_QUALITY) ->
                        set(CaptureRequest.DISTORTION_CORRECTION_MODE, CaptureRequest.DISTORTION_CORRECTION_MODE_HIGH_QUALITY)
                    dcModes.contains(CaptureRequest.DISTORTION_CORRECTION_MODE_FAST) ->
                        set(CaptureRequest.DISTORTION_CORRECTION_MODE, CaptureRequest.DISTORTION_CORRECTION_MODE_FAST)
                }
            }
            val fpsRanges = chars?.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)
            val chosenRange = fpsRanges?.firstOrNull { it.lower == activeFps && it.upper == activeFps }
                ?: fpsRanges?.filter { it.upper <= activeFps }?.maxByOrNull { it.upper * 100 + it.lower }
            if (chosenRange != null) {
                set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(chosenRange.lower, chosenRange.upper))
            }
            set(
                CaptureRequest.FLASH_MODE,
                if (flashTorch && activeFacing == "back") CaptureRequest.FLASH_MODE_TORCH else CaptureRequest.FLASH_MODE_OFF
            )
        }
    }

    private fun reconfigureCaptureSession() {
        val cam = cameraDevice ?: return
        val targets = activeTargets()
        if (targets.isEmpty()) return
        try {
            captureSession?.close()
        } catch (_: Exception) {}
        captureSession = null
        try {
            val builder = buildCaptureRequest(cam, targets, activeFlash)
            cam.createCaptureSession(targets, object : CameraCaptureSession.StateCallback() {
                override fun onConfigured(session: CameraCaptureSession) {
                    captureSession = session
                    try {
                        session.setRepeatingRequest(builder.build(), null, bgHandler)
                    } catch (e: Exception) {
                        Log.w(TAG, "setRepeatingRequest failed: ${e.message}")
                    }
                }
                override fun onConfigureFailed(session: CameraCaptureSession) {
                    Log.w(TAG, "CameraCaptureSession configure failed")
                }
            }, bgHandler)
        } catch (e: Exception) {
            Log.w(TAG, "reconfigureCaptureSession error: ${e.message}")
        }
    }

    private fun createConfiguredEncoder(width: Int, height: Int, fps: Int, bitrateKbps: Int): MediaCodec {
        val buildFormat = { includeBaselineProfile: Boolean ->
            MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, bitrateKbps * 1000)
                setInteger(MediaFormat.KEY_FRAME_RATE, fps)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
                setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
                setInteger(MediaFormat.KEY_PRIORITY, 0)
                setInteger(MediaFormat.KEY_OPERATING_RATE, fps)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
                }
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                }
                if (includeBaselineProfile) {
                    setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline)
                }
            }
        }
        val mc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        try {
            mc.configure(buildFormat(true), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        } catch (_: Exception) {
            mc.configure(buildFormat(false), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        }
        return mc
    }

    @SuppressLint("MissingPermission")
    fun start(context: Context, facing: String, width: Int, height: Int, fps: Int) {
        stop(context)
        if (physicalTiltDeg.get() == 0) {
            setDisplayRotationFallback(readDeviceRotation(context))
        }
        cachedCodecConfig = null
        synchronized(senderLock) {
            pendingFrame = null
            waitingForKeyframe = false
        }
        activeFacing = if (facing == "front") "front" else "back"
        if (activeFacing == "front") activeFlash = false
        activeFps = fps

        val mgr = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val targetLens = if (activeFacing == "front") CameraCharacteristics.LENS_FACING_FRONT else CameraCharacteristics.LENS_FACING_BACK
        val camId = selectStandardCameraId(mgr, targetLens) ?: run {
            streaming.set(false)
            return
        }
        val chars = mgr.getCameraCharacteristics(camId)
        cameraChars = chars
        activeSensorOrientation = chars.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: if (activeFacing == "front") 270 else 90

        val encSize = chooseEncoderSize(chars, width, height)
        var actualW = encSize.width
        var actualH = encSize.height
        var bitrateKbps = defaultBitrateKbps(actualW, fps)

        val mc = try {
            createConfiguredEncoder(actualW, actualH, fps, bitrateKbps)
        } catch (_: Exception) {
            val fallback = chooseEncoderSize(chars, 640, 480)
            actualW = fallback.width
            actualH = fallback.height
            bitrateKbps = defaultBitrateKbps(actualW, fps)
            createConfiguredEncoder(actualW, actualH, fps, bitrateKbps)
        }

        activeWidth = actualW
        activeHeight = actualH
        streaming.set(true)

        val thread = HandlerThread("DeskLensCam", Process.THREAD_PRIORITY_DISPLAY).apply { start() }
        bgThread = thread
        bgHandler = Handler(thread.looper)

        val surface = mc.createInputSurface()
        mc.start()
        encoder = mc
        encoderSurface = surface

        StreamClient.sendControl(
            JSONObject()
                .put("type", "camera_start")
                .put("width", actualW)
                .put("height", actualH)
                .put("fps", fps)
                .put("facing", activeFacing)
        )

        startSenderLoop(actualW, actualH)
        startEncoderDrainLoop(mc)

        val pSize = choosePreviewSize(chars, actualW, actualH)
        previewWidth = pSize.width
        previewHeight = pSize.height
        previewListener?.onCameraConfigChanged(previewWidth, previewHeight, activeSensorOrientation, activeFacing == "front")

        mgr.openCamera(camId, object : CameraDevice.StateCallback() {
            override fun onOpened(camera: CameraDevice) {
                cameraDevice = camera
                reconfigureCaptureSession()
            }
            override fun onDisconnected(camera: CameraDevice) { camera.close() }
            override fun onError(camera: CameraDevice, error: Int) { camera.close() }
        }, bgHandler)
    }

    fun reconfigure(context: Context, facing: String = activeFacing, width: Int = activeWidth, height: Int = activeHeight, fps: Int = activeFps) {
        if (!streaming.get()) return
        start(context, facing, width, height, fps)
    }

    fun setFlash(enabled: Boolean) {
        activeFlash = enabled && activeFacing == "back"
        val cam = cameraDevice ?: return
        val session = captureSession ?: return
        val targets = activeTargets()
        if (targets.isEmpty()) return
        val builder = buildCaptureRequest(cam, targets, activeFlash)
        try {
            session.setRepeatingRequest(builder.build(), null, bgHandler)
        } catch (_: Exception) {}
    }

    fun requestKeyframe() {
        val mc = encoder ?: return
        try {
            val params = Bundle().apply {
                putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0)
            }
            mc.setParameters(params)
        } catch (_: Exception) {}
    }

    fun stop(context: Context) {
        val wasStreaming = streaming.getAndSet(false)
        synchronized(senderLock) {
            pendingFrame = null
            senderLock.notifyAll()
        }
        try { senderThread?.join(200) } catch (_: Exception) {}
        try { captureSession?.close() } catch (_: Exception) {}
        try { cameraDevice?.close() } catch (_: Exception) {}
        try { encoder?.stop() } catch (_: Exception) {}
        try { encoder?.release() } catch (_: Exception) {}
        try { encoderSurface?.release() } catch (_: Exception) {}
        try { bgThread?.quitSafely() } catch (_: Exception) {}
        captureSession = null
        cameraDevice = null
        cameraChars = null
        encoder = null
        encoderSurface = null
        senderThread = null
        drainThread = null
        bgThread = null
        bgHandler = null
        if (wasStreaming) {
            StreamClient.sendControl(JSONObject().put("type", "camera_stop"))
        }
    }

    private fun startSenderLoop(width: Int, height: Int) {
        senderThread = Thread({
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY)
            while (streaming.get()) {
                val frame = synchronized(senderLock) {
                    while (pendingFrame == null && streaming.get()) {
                        senderLock.wait(250)
                    }
                    val f = pendingFrame
                    pendingFrame = null
                    f
                } ?: continue

                StreamClient.sendCameraFrame(
                    frame.isKey,
                    frame.rotDeg,
                    frame.mirrorX,
                    frame.seq,
                    frame.tsUs,
                    width,
                    height,
                    frame.spsPps,
                    frame.nal
                )
            }
        }, "DeskLensSender").apply { start() }
    }

    private fun startEncoderDrainLoop(mc: MediaCodec) {
        drainThread = Thread({
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY)
            val info = MediaCodec.BufferInfo()
            while (streaming.get()) {
                val outIdx = try {
                    mc.dequeueOutputBuffer(info, 4_000)
                } catch (_: Exception) {
                    break
                }
                if (outIdx >= 0) {
                    val buf = mc.getOutputBuffer(outIdx)
                    if (buf != null && info.size > 0) {
                        val nal = ByteArray(info.size)
                        buf.position(info.offset)
                        buf.limit(info.offset + info.size)
                        buf.get(nal)

                        if ((info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                            cachedCodecConfig = nal
                        } else {
                            val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0
                            val seq = frameCounter.incrementAndGet()
                            val tsUs = System.nanoTime() / 1000L
                            val rotDeg = computeStreamRotationDeg()
                            val mirrorX = (activeFacing == "front")
                            val spsPps = if (isKey) cachedCodecConfig else null

                            var needSyncFrame = false
                            synchronized(senderLock) {
                                if (waitingForKeyframe && !isKey) {
                                    // Drop predicted frames until keyframe recovers
                                } else {
                                    if (isKey) waitingForKeyframe = false
                                    val prev = pendingFrame
                                    if (prev != null && !isKey) {
                                        pendingFrame = null
                                        waitingForKeyframe = true
                                        needSyncFrame = true
                                    } else {
                                        pendingFrame = QueuedFrame(isKey, seq, tsUs, rotDeg, mirrorX, spsPps, nal)
                                    }
                                    senderLock.notifyAll()
                                }
                            }
                            if (needSyncFrame) requestKeyframe()
                        }
                    }
                    mc.releaseOutputBuffer(outIdx, false)
                }
            }
        }, "DeskLensEncDrain").apply { start() }
    }
}
