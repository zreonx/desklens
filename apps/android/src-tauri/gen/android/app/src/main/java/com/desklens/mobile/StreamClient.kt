package com.desklens.mobile

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import androidx.core.content.ContextCompat
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.io.EOFException
import java.io.IOException
import java.net.InetSocketAddress
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.UUID
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

object StreamClient {
    const val CHANNEL_CONTROL = 0
    const val CHANNEL_CAMERA_VIDEO = 1
    const val CHANNEL_MICROPHONE_AUDIO = 3
    const val FLAG_KEYFRAME = 0x0001
    const val FLAG_MIRROR_X = 0x0008
    private val MAGIC = byteArrayOf('D'.code.toByte(), 'L'.code.toByte(), 'N'.code.toByte(), 'S'.code.toByte())

    interface Listener {
        fun onEvent(event: JSONObject)
    }

    @Volatile private var listener: Listener? = null
    @Volatile private var appContext: Context? = null
    private val connected = AtomicBoolean(false)
    private val writeLock = Object()
    private val seqGen = AtomicInteger(0)
    private val videoHdr = ByteArray(28)
    private val audioHdr = ByteArray(28)
    private val ctrlHdr = ByteArray(24)
    private val controlExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "DeskLensCtrl").apply { isDaemon = true }
    }

    private var socket: Socket? = null
    private var outStream: BufferedOutputStream? = null
    private var readerThread: Thread? = null

    private var desiredWidth = 1280
    private var desiredHeight = 720
    private var desiredFps = 30
    private var desiredFacing = "back"
    @Volatile private var desiredMicEnabled = false

    fun setListener(ctx: Context, l: Listener?) {
        appContext = ctx.applicationContext
        listener = l
    }

    fun isConnected(): Boolean = connected.get()

    fun setDesiredMicEnabled(enabled: Boolean) {
        desiredMicEnabled = enabled
    }

    fun connect(host: String, port: Int, width: Int, height: Int, fps: Int, facing: String, micEnabled: Boolean = desiredMicEnabled) {
        disconnect(null)
        desiredWidth = width
        desiredHeight = height
        desiredFps = fps
        desiredFacing = if (facing == "front") "front" else "back"
        desiredMicEnabled = micEnabled

        readerThread = Thread({
            try {
                val sock = Socket()
                sock.tcpNoDelay = true
                sock.trafficClass = 0x10 // IPTOS_LOWDELAY
                sock.sendBufferSize = 256 * 1024
                sock.connect(InetSocketAddress(host, port), 4000)
                socket = sock
                outStream = BufferedOutputStream(sock.getOutputStream(), 65536)
                val dis = DataInputStream(BufferedInputStream(sock.getInputStream(), 65536))
                connected.set(true)

                val hello = JSONObject()
                    .put("type", "hello")
                    .put("device_id", Build.MODEL + "-" + UUID.randomUUID().toString().take(8))
                    .put("device_name", Build.MANUFACTURER + " " + Build.MODEL)
                    .put("model", Build.MODEL)
                    .put("app_version", BuildConfig.VERSION_NAME)
                sendControl(hello)

                while (connected.get()) {
                    val hdr = ByteArray(24)
                    dis.readFully(hdr)
                    if (hdr[0] != MAGIC[0] || hdr[1] != MAGIC[1] || hdr[2] != MAGIC[2] || hdr[3] != MAGIC[3]) {
                        break
                    }
                    val bb = ByteBuffer.wrap(hdr).order(ByteOrder.BIG_ENDIAN)
                    val channel = hdr[5].toInt() and 0xFF
                    val payloadLen = bb.getInt(20)
                    if (payloadLen < 0 || payloadLen > 8 * 1024 * 1024) break
                    val payload = ByteArray(payloadLen)
                    if (payloadLen > 0) dis.readFully(payload)

                    if (channel == CHANNEL_CONTROL) {
                        val json = JSONObject(String(payload, Charsets.UTF_8))
                        handleControl(json)
                    }
                }
            } catch (_: EOFException) {
                emitDisconnected("Disconnected from host")
            } catch (e: Exception) {
                emitError(e.message ?: "Connection failed")
            } finally {
                cleanupSocket()
            }
        }, "DeskLensReader").apply { start() }
    }

    private fun handleControl(msg: JSONObject) {
        when (msg.optString("type")) {
            "auth_challenge" -> {
                val requirePwd = msg.optBoolean("require_password", false)
                if (requirePwd) {
                    emit(JSONObject()
                        .put("type", "auth_required")
                        .put("nonce_hex", msg.optString("nonce_hex"))
                        .put("host_name", msg.optString("host_name", "Desktop")))
                }
            }
            "auth_result" -> {
                val accepted = msg.optBoolean("accepted", false)
                if (accepted) {
                    emit(JSONObject().put("type", "connected"))
                    appContext?.let { ctx ->
                        DeskLensForegroundService.start(ctx)
                        CameraEngine.start(ctx, desiredFacing, desiredWidth, desiredHeight, desiredFps)
                        if (desiredMicEnabled && ContextCompat.checkSelfPermission(ctx, Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
                            AudioEngine.start(ctx)
                        }
                    }
                } else {
                    emitError(msg.optString("reason", "Rejected by desktop"))
                    disconnect(null)
                }
            }
            "mic_control" -> {
                val enabled = msg.optBoolean("enabled", false)
                desiredMicEnabled = enabled
                var activeState = false
                if (enabled) {
                    val ctx = appContext
                    if (ctx != null && ContextCompat.checkSelfPermission(ctx, Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
                        activeState = AudioEngine.start(ctx)
                    } else {
                        desiredMicEnabled = false
                    }
                } else {
                    AudioEngine.stop()
                }
                emit(JSONObject().put("type", "mic_control").put("enabled", activeState))
            }
            "camera_control" -> {
                val newW = if (msg.has("width") && !msg.isNull("width")) msg.getInt("width") else desiredWidth
                val newH = if (msg.has("height") && !msg.isNull("height")) msg.getInt("height") else desiredHeight
                val newFps = if (msg.has("fps") && !msg.isNull("fps")) msg.getInt("fps") else desiredFps
                val newFacing = if (msg.has("facing") && !msg.isNull("facing")) msg.getString("facing") else desiredFacing
                val geomChanged = newW != desiredWidth || newH != desiredHeight || newFps != desiredFps || newFacing != desiredFacing
                desiredWidth = newW
                desiredHeight = newH
                desiredFps = newFps
                desiredFacing = newFacing
                if (geomChanged) {
                    appContext?.let { ctx ->
                        CameraEngine.reconfigure(ctx, desiredFacing, desiredWidth, desiredHeight, desiredFps)
                    }
                }
                if (msg.has("torch") && !msg.isNull("torch")) {
                    CameraEngine.setFlash(msg.getBoolean("torch"))
                }
                if (msg.optBoolean("request_keyframe", false)) {
                    CameraEngine.requestKeyframe()
                }
                emit(JSONObject()
                    .put("type", "remote_control")
                    .put("width", desiredWidth)
                    .put("height", desiredHeight)
                    .put("fps", desiredFps)
                    .put("facing", desiredFacing)
                    .also { if (msg.has("torch") && !msg.isNull("torch")) it.put("torch", msg.getBoolean("torch")) })
            }
        }
    }

    fun submitPasswordProof(proofHex: String) {
        sendControl(JSONObject().put("type", "auth_response").put("proof_hex", proofHex))
    }

    fun sendControl(json: JSONObject) {
        val bytes = json.toString().toByteArray(Charsets.UTF_8)
        controlExecutor.execute {
            sendRawFrame(CHANNEL_CONTROL, 0, seqGen.incrementAndGet().toLong(), 0L, bytes)
        }
    }

    fun sendCameraFrame(
        isKey: Boolean,
        rotDeg: Int,
        mirrorX: Boolean,
        seq: Long,
        tsUs: Long,
        width: Int,
        height: Int,
        spsPps: ByteArray?,
        nal: ByteArray
    ) {
        val os = outStream ?: return
        val rotBits = when ((rotDeg % 360 + 360) % 360) {
            90 -> 1
            180 -> 2
            270 -> 3
            else -> 0
        }
        var flags = if (isKey) FLAG_KEYFRAME else 0
        flags = flags or ((rotBits shl 1) and 0x0006)
        if (mirrorX) flags = flags or FLAG_MIRROR_X

        val spsLen = spsPps?.size ?: 0
        val payloadSize = 4 + spsLen + nal.size

        synchronized(writeLock) {
            try {
                ByteBuffer.wrap(videoHdr).order(ByteOrder.BIG_ENDIAN).apply {
                    put(MAGIC)
                    put(1.toByte())
                    put(CHANNEL_CAMERA_VIDEO.toByte())
                    putShort(flags.toShort())
                    putInt(seq.toInt())
                    putLong(tsUs)
                    putInt(payloadSize)
                    putShort(width.toShort())
                    putShort(height.toShort())
                }
                os.write(videoHdr)
                if (spsPps != null) os.write(spsPps)
                os.write(nal)
                os.flush()
            } catch (_: IOException) {
                cleanupSocket()
                emitDisconnected("Connection lost")
            }
        }
    }

    fun sendAudioFrame(sampleRate: Int, channels: Int, pcm: ByteArray, len: Int) {
        val os = outStream ?: return
        if (!connected.get() || len <= 0) return
        val seq = seqGen.incrementAndGet()
        val tsUs = System.nanoTime() / 1000L
        val payloadSize = 4 + len

        synchronized(writeLock) {
            try {
                ByteBuffer.wrap(audioHdr).order(ByteOrder.BIG_ENDIAN).apply {
                    put(MAGIC)
                    put(1.toByte())
                    put(CHANNEL_MICROPHONE_AUDIO.toByte())
                    putShort(0)
                    putInt(seq)
                    putLong(tsUs)
                    putInt(payloadSize)
                    putShort(sampleRate.toShort())
                    put(channels.toByte())
                    put(0.toByte())
                }
                os.write(audioHdr)
                os.write(pcm, 0, len)
                os.flush()
            } catch (_: IOException) {
                cleanupSocket()
                emitDisconnected("Connection lost")
            }
        }
    }

    private fun sendRawFrame(channel: Int, flags: Int, seq: Long, tsUs: Long, payload: ByteArray) {
        val os = outStream ?: return
        if (!connected.get()) return
        synchronized(writeLock) {
            try {
                ByteBuffer.wrap(ctrlHdr).order(ByteOrder.BIG_ENDIAN).apply {
                    put(MAGIC)
                    put(1.toByte())
                    put(channel.toByte())
                    putShort(flags.toShort())
                    putInt(seq.toInt())
                    putLong(tsUs)
                    putInt(payload.size)
                }
                os.write(ctrlHdr)
                os.write(payload)
                os.flush()
            } catch (_: IOException) {
                cleanupSocket()
                emitDisconnected("Connection lost")
            }
        }
    }

    fun disconnect(reason: String?) {
        connected.set(false)
        AudioEngine.stop()
        appContext?.let { ctx ->
            CameraEngine.stop(ctx)
            DeskLensForegroundService.stop(ctx)
        }
        cleanupSocket()
        if (reason != null) {
            emitDisconnected(reason)
        }
    }

    private fun cleanupSocket() {
        connected.set(false)
        try { socket?.close() } catch (_: Exception) {}
        socket = null
        outStream = null
    }

    private fun emit(obj: JSONObject) {
        listener?.onEvent(obj)
    }

    private fun emitDisconnected(reason: String) {
        emit(JSONObject().put("type", "disconnected").put("reason", reason))
    }

    private fun emitError(message: String) {
        emit(JSONObject().put("type", "error").put("message", message))
    }
}
