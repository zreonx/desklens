package com.desklens.mobile

import android.annotation.SuppressLint
import android.content.Context
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import android.os.Process
import android.util.Log
import org.json.JSONObject
import java.util.concurrent.atomic.AtomicBoolean

object AudioEngine {
    private const val TAG = "DeskLensAudio"
    private const val SAMPLE_RATE = 48000
    private const val CHANNELS = 1
    private const val FRAME_BYTES = 1920 // 20 ms @ 48 kHz mono 16-bit PCM

    private val stateLock = Object()
    private val running = AtomicBoolean(false)
    private var captureThread: Thread? = null
    @Volatile private var recorder: AudioRecord? = null

    fun isRunning(): Boolean = running.get()

    @SuppressLint("MissingPermission")
    fun start(context: Context): Boolean = synchronized(stateLock) {
        if (running.get()) return true
        val minBuf = AudioRecord.getMinBufferSize(
            SAMPLE_RATE,
            AudioFormat.CHANNEL_IN_MONO,
            AudioFormat.ENCODING_PCM_16BIT
        )
        if (minBuf <= 0) {
            Log.w(TAG, "AudioRecord invalid minBufferSize=$minBuf")
            return false
        }
        val bufSize = maxOf(minBuf, FRAME_BYTES * 6)

        val rec = createRecorder(MediaRecorder.AudioSource.VOICE_COMMUNICATION, bufSize)
            ?: createRecorder(MediaRecorder.AudioSource.MIC, bufSize)
            ?: return false

        recorder = rec
        running.set(true)

        StreamClient.sendControl(
            JSONObject()
                .put("type", "mic_start")
                .put("sample_rate", SAMPLE_RATE)
                .put("channels", CHANNELS)
        )

        captureThread = Thread({
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO)
            val pcm = ByteArray(FRAME_BYTES)
            try {
                rec.startRecording()
                while (running.get()) {
                    val read = rec.read(pcm, 0, pcm.size)
                    if (read > 0) {
                        StreamClient.sendAudioFrame(SAMPLE_RATE, CHANNELS, pcm, read)
                    } else if (read < 0) {
                        break
                    }
                }
            } catch (e: Exception) {
                Log.w(TAG, "Audio capture loop error: ${e.message}")
            } finally {
                try { rec.stop() } catch (_: Exception) {}
                try { rec.release() } catch (_: Exception) {}
            }
        }, "DeskLensMic").apply { start() }

        val _unused = context
        return true
    }

    @SuppressLint("MissingPermission")
    private fun createRecorder(source: Int, bufSize: Int): AudioRecord? {
        return try {
            val r = AudioRecord(
                source,
                SAMPLE_RATE,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
                bufSize
            )
            if (r.state == AudioRecord.STATE_INITIALIZED) r else {
                r.release()
                null
            }
        } catch (_: Exception) {
            null
        }
    }

    fun stop() = synchronized(stateLock) {
        val wasRunning = running.getAndSet(false)
        try { recorder?.stop() } catch (_: Exception) {}
        try { captureThread?.join(250) } catch (_: Exception) {}
        try { recorder?.release() } catch (_: Exception) {}
        recorder = null
        captureThread = null
        if (wasRunning) {
            StreamClient.sendControl(JSONObject().put("type", "mic_stop"))
        }
    }
}
