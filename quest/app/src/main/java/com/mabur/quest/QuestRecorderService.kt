package com.mabur.quest

import android.app.Activity
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.MediaRecorder
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.net.Uri
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.ParcelFileDescriptor
import android.util.Log

class QuestRecorderService : Service() {
    interface StateListener {
        fun onQuestRecState(
            recording: Boolean,
            starting: Boolean,
            startedAtMs: Long,
            fileName: String,
            error: String?
        )
    }

    companion object {
        const val ACTION_START = "com.mabur.quest.action.QUEST_REC_START"
        const val ACTION_STOP = "com.mabur.quest.action.QUEST_REC_STOP"
        const val EXTRA_RESULT_CODE = "resultCode"
        const val EXTRA_RESULT_DATA = "resultData"
        const val EXTRA_FILE_NAME = "fileName"

        private const val TAG = "mabur_qrec"
        private const val CHANNEL_ID = "mabur_quest_rec"
        private const val NOTIF_ID = 4102

        @Volatile var listener: StateListener? = null
        @Volatile var isRecording: Boolean = false
        @Volatile var startedAtMs: Long = 0L
        @Volatile var activeFileName: String = ""
    }

    private val mainHandler = Handler(Looper.getMainLooper())
    private val stateLock = Any()
    private var mediaProjection: MediaProjection? = null
    private var virtualDisplay: VirtualDisplay? = null
    private var mediaRecorder: MediaRecorder? = null
    private var outputPfd: ParcelFileDescriptor? = null
    private var outputUri: Uri? = null
    private var dvrStore: LocalDvrStore? = null
    private var projectionCallback: MediaProjection.Callback? = null

    override fun onCreate() {
        super.onCreate()
        dvrStore = LocalDvrStore(this)
        ensureChannel()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_START -> {
                val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
                val resultData: Intent? = if (Build.VERSION.SDK_INT >= 33) {
                    intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(EXTRA_RESULT_DATA)
                }
                val fileName = intent.getStringExtra(EXTRA_FILE_NAME) ?: "quest-rec.mp4"
                if (resultCode != Activity.RESULT_OK || resultData == null) {
                    notifyState(false, false, 0L, "", "Quest screen capture permission denied.")
                    stopSelf()
                    return START_NOT_STICKY
                }
                startRecording(resultCode, resultData, fileName)
            }
            ACTION_STOP -> stopRecording(null)
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        stopRecording(null)
        super.onDestroy()
    }

    private fun ensureChannel() {
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        val ch = NotificationChannel(
            CHANNEL_ID,
            "MaburXR Quest Recording",
            NotificationManager.IMPORTANCE_LOW
        )
        nm.createNotificationChannel(ch)
    }

    private fun buildNotification(): Notification {
        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("MaburXR Quest Recording")
            .setContentText("Recording headset view to Oculus/VideoShots/MaburXR")
            .setSmallIcon(android.R.drawable.presence_video_online)
            .setOngoing(true)
            .build()
    }

    private fun startRecording(resultCode: Int, resultData: Intent, fileName: String) {
        synchronized(stateLock) {
            if (isRecording) return

            try {
                val notif = buildNotification()
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    startForeground(
                        NOTIF_ID,
                        notif,
                        ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
                    )
                } else {
                    startForeground(NOTIF_ID, notif)
                }
            } catch (e: Exception) {
                Log.e(TAG, "startForeground failed", e)
                notifyState(false, false, 0L, "", "Failed to start foreground recording service: ${e.message}")
                stopSelf()
                return
            }

            try {
                val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
                val proj = mpm.getMediaProjection(resultCode, resultData)
                    ?: throw IllegalStateException("getMediaProjection returned null")
                mediaProjection = proj

                val cb = object : MediaProjection.Callback() {
                    override fun onStop() {
                        Log.i(TAG, "MediaProjection stopped by system")
                        stopRecording(null)
                    }
                }
                projectionCallback = cb
                proj.registerCallback(cb, mainHandler)

                val store = dvrStore ?: LocalDvrStore(this).also { dvrStore = it }
                val uri = store.createMediaStoreEntry(fileName)
                    ?: throw IllegalStateException("Failed to create MediaStore MP4 entry")
                outputUri = uri
                val pfd = store.openParcelFileDescriptor(uri)
                    ?: throw IllegalStateException("Failed to open output file descriptor")
                outputPfd = pfd

                val (rec, width, height) = prepareRecorderWithFallback(pfd)
                mediaRecorder = rec

                virtualDisplay = proj.createVirtualDisplay(
                    "MaburXR-QuestRec",
                    width,
                    height,
                    320,
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                    rec.surface,
                    null,
                    mainHandler
                ) ?: throw IllegalStateException("createVirtualDisplay returned null")

                rec.start()
                val now = System.currentTimeMillis()
                isRecording = true
                startedAtMs = now
                activeFileName = fileName
                Log.i(TAG, "Started Quest POV recording ${width}x${height} -> $fileName")
                notifyState(true, false, now, fileName, null)
            } catch (e: Exception) {
                Log.e(TAG, "startRecording failed", e)
                cleanupLocked(commitMedia = false)
                isRecording = false
                startedAtMs = 0L
                activeFileName = ""
                stopForeground(STOP_FOREGROUND_REMOVE)
                notifyState(false, false, 0L, "", "Quest recording failed: ${e.message}")
                stopSelf()
            }
        }
    }

    private fun prepareRecorderWithFallback(pfd: ParcelFileDescriptor): Triple<MediaRecorder, Int, Int> {
        val profiles = listOf(
            intArrayOf(1920, 1080, 60, 16_000_000),
            intArrayOf(1280, 720, 30, 8_000_000)
        )
        var lastErr: Exception? = null
        for (p in profiles) {
            val rec = if (Build.VERSION.SDK_INT >= 31) {
                MediaRecorder(this)
            } else {
                @Suppress("DEPRECATION")
                MediaRecorder()
            }
            try {
                rec.setVideoSource(MediaRecorder.VideoSource.SURFACE)
                rec.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4)
                rec.setVideoEncoder(MediaRecorder.VideoEncoder.H264)
                rec.setVideoSize(p[0], p[1])
                rec.setVideoFrameRate(p[2])
                rec.setVideoEncodingBitRate(p[3])
                rec.setOutputFile(pfd.fileDescriptor)
                rec.prepare()
                return Triple(rec, p[0], p[1])
            } catch (e: Exception) {
                lastErr = e
                Log.w(TAG, "Recorder profile ${p[0]}x${p[1]}@${p[2]} failed: ${e.message}")
                try { rec.reset() } catch (_: Exception) {}
                try { rec.release() } catch (_: Exception) {}
            }
        }
        throw lastErr ?: IllegalStateException("Unable to configure MediaRecorder")
    }

    private fun stopRecording(errMsg: String?) {
        val finishedName: String
        val wasRecording: Boolean
        synchronized(stateLock) {
            wasRecording = isRecording || mediaRecorder != null || mediaProjection != null || outputUri != null
            finishedName = activeFileName
            var stopOk = false
            mediaRecorder?.let { rec ->
                if (isRecording) {
                    try {
                        rec.stop()
                        stopOk = true
                    } catch (e: RuntimeException) {
                        Log.w(TAG, "MediaRecorder.stop failed (short recording?): ${e.message}")
                    }
                }
            }
            cleanupLocked(commitMedia = stopOk && errMsg == null)
            isRecording = false
            startedAtMs = 0L
            activeFileName = ""
        }
        stopForeground(STOP_FOREGROUND_REMOVE)
        if (wasRecording) {
            notifyState(false, false, 0L, finishedName, errMsg)
        }
        stopSelf()
    }

    private fun cleanupLocked(commitMedia: Boolean) {
        try { virtualDisplay?.release() } catch (_: Exception) {}
        virtualDisplay = null

        try { mediaRecorder?.reset() } catch (_: Exception) {}
        try { mediaRecorder?.release() } catch (_: Exception) {}
        mediaRecorder = null

        val cb = projectionCallback
        projectionCallback = null
        val proj = mediaProjection
        mediaProjection = null
        if (proj != null) {
            if (cb != null) {
                try { proj.unregisterCallback(cb) } catch (_: Exception) {}
            }
            try { proj.stop() } catch (_: Exception) {}
        }

        try { outputPfd?.close() } catch (_: Exception) {}
        outputPfd = null

        val uri = outputUri
        outputUri = null
        if (uri != null) {
            dvrStore?.finishMediaStoreEntry(uri, commitMedia)
        }
    }

    private fun notifyState(
        recording: Boolean,
        starting: Boolean,
        startedAt: Long,
        fileName: String,
        error: String?
    ) {
        listener?.onQuestRecState(recording, starting, startedAt, fileName, error)
    }
}
