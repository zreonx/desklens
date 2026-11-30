package com.desklens.mobile

import android.content.Context
import android.graphics.Matrix
import android.graphics.RectF
import android.graphics.SurfaceTexture
import android.hardware.display.DisplayManager
import android.os.Build
import android.view.Display
import android.view.Surface
import android.view.TextureView
import android.view.WindowManager

class NormalizedCameraTextureView(context: Context) : TextureView(context),
    TextureView.SurfaceTextureListener,
    CameraEngine.PreviewListener {

    private var previewSurface: Surface? = null
    private var videoWidth = 1280
    private var videoHeight = 720
    private var sensorOrientation = 90
    private var isFront = false

    init {
        isOpaque = false
        keepScreenOn = true
        surfaceTextureListener = this
        CameraEngine.setPreviewListener(this)
    }

    override fun onSurfaceTextureAvailable(surface: SurfaceTexture, width: Int, height: Int) {
        surface.setDefaultBufferSize(videoWidth, videoHeight)
        previewSurface?.release()
        previewSurface = Surface(surface)
        configureTransform(width, height)
        CameraEngine.attachPreviewSurface(previewSurface)
    }

    override fun onSurfaceTextureSizeChanged(surface: SurfaceTexture, width: Int, height: Int) {
        surface.setDefaultBufferSize(videoWidth, videoHeight)
        configureTransform(width, height)
    }

    override fun onSurfaceTextureDestroyed(surface: SurfaceTexture): Boolean {
        CameraEngine.attachPreviewSurface(null)
        previewSurface?.release()
        previewSurface = null
        return true
    }

    override fun onSurfaceTextureUpdated(surface: SurfaceTexture) {}

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        configureTransform(w, h)
    }

    override fun onCameraConfigChanged(width: Int, height: Int, sensorOrientation: Int, isFront: Boolean) {
        post {
            this.videoWidth = width.coerceAtLeast(1)
            this.videoHeight = height.coerceAtLeast(1)
            this.sensorOrientation = sensorOrientation
            this.isFront = isFront
            surfaceTexture?.setDefaultBufferSize(this.videoWidth, this.videoHeight)
            configureTransform(this.width, this.height)
        }
    }

    fun refreshTransform() {
        post {
            configureTransform(width, height)
        }
    }

    private fun displayRotation(): Int {
        this.display?.let { return it.rotation }
        val dm = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        dm?.getDisplay(Display.DEFAULT_DISPLAY)?.let { return it.rotation }
        return try {
            @Suppress("DEPRECATION")
            (context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager)?.defaultDisplay?.rotation
                ?: Surface.ROTATION_0
        } catch (_: Exception) {
            Surface.ROTATION_0
        }
    }

    private fun configureTransform(viewW: Int, viewH: Int) {
        if (viewW <= 0 || viewH <= 0 || videoWidth <= 0 || videoHeight <= 0) return
        val rot = displayRotation()
        val matrix = Matrix()
        val vw = viewW.toFloat()
        val vh = viewH.toFloat()
        val cx = vw / 2f
        val cy = vh / 2f

        if (rot == Surface.ROTATION_90 || rot == Surface.ROTATION_270) {
            val uprightW = videoWidth.toFloat()
            val uprightH = videoHeight.toFloat()
            val scale = minOf(vw / uprightW, vh / uprightH)
            val fittedW = uprightW * scale
            val fittedH = uprightH * scale
            val viewRect = RectF(0f, 0f, vw, vh)
            val bufRect = RectF(0f, 0f, fittedH, fittedW)
            bufRect.offset(cx - bufRect.centerX(), cy - bufRect.centerY())
            matrix.setRectToRect(viewRect, bufRect, Matrix.ScaleToFit.FILL)
            matrix.postRotate(90f * (rot - 2), cx, cy)
        } else {
            val sensorSwapped = (sensorOrientation == 90 || sensorOrientation == 270)
            val uprightW = if (sensorSwapped) videoHeight.toFloat() else videoWidth.toFloat()
            val uprightH = if (sensorSwapped) videoWidth.toFloat() else videoHeight.toFloat()
            val scale = minOf(vw / uprightW, vh / uprightH)
            val fittedW = uprightW * scale
            val fittedH = uprightH * scale
            matrix.setScale(fittedW / vw, fittedH / vh, cx, cy)
            if (rot == Surface.ROTATION_180) {
                matrix.postRotate(180f, cx, cy)
            }
        }
        setTransform(matrix)
    }
}
