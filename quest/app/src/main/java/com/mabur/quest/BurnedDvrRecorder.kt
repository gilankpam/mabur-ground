package com.mabur.quest

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.media.MediaMuxer
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.util.Log
import android.view.Surface
import kotlin.math.max

class BurnedDvrRecorder(private val dvrStore: LocalDvrStore) {
    data class StartResult(val surface: Surface, val width: Int, val height: Int, val fileName: String)

    companion object {
        private const val TAG = "mabur_burndvr"
    }

    private val lock = Any()
    private var codec: MediaCodec? = null
    private var inputSurface: Surface? = null
    private var muxer: MediaMuxer? = null
    private var pfd: ParcelFileDescriptor? = null
    private var outputUri: Uri? = null
    private var drainThread: Thread? = null
    private var activeFileName: String = ""

    @Volatile private var running = false
    @Volatile private var stopRequested = false
    @Volatile private var muxerStarted = false
    @Volatile private var bytesWritten = 0L
    @Volatile private var drainError: String? = null

    fun isRunning(): Boolean = running

    fun start(fileName: String, reqWidth: Int, reqHeight: Int): StartResult {
        synchronized(lock) {
            if (running) {
                throw IllegalStateException("Burned DVR already recording")
            }
            val rawW = if (reqWidth > 0) reqWidth else 1280
            val rawH = if (reqHeight > 0) reqHeight else 720
            val w = (((rawW + 8) / 16) * 16).coerceIn(640, 1920)
            val h = (((rawH + 8) / 16) * 16).coerceIn(360, 1080)

            val uri = dvrStore.createMediaStoreEntry(fileName)
                ?: throw IllegalStateException("Failed to create MediaStore MP4 entry")
            val desc = try {
                dvrStore.openParcelFileDescriptor(uri)
            } catch (e: Exception) {
                dvrStore.finishMediaStoreEntry(uri, false)
                throw e
            }
            if (desc == null) {
                dvrStore.finishMediaStoreEntry(uri, false)
                throw IllegalStateException("Failed to open output file descriptor")
            }

            val m = try {
                MediaMuxer(desc.fileDescriptor, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
            } catch (e: Exception) {
                try { desc.close() } catch (_: Exception) {}
                dvrStore.finishMediaStoreEntry(uri, false)
                throw e
            }

            val (enc, surf) = configureEncoder(w, h)
            outputUri = uri
            pfd = desc
            muxer = m
            codec = enc
            inputSurface = surf
            activeFileName = fileName
            muxerStarted = false
            bytesWritten = 0L
            drainError = null
            stopRequested = false
            running = true

            enc.start()
            val th = Thread({ drainLoop(enc, m) }, "BurnedDvrDrain")
            drainThread = th
            th.start()
            Log.i(TAG, "Started burned-OSD DVR ${w}x${h} -> $fileName")
            return StartResult(surf, w, h, fileName)
        }
    }

    fun stop(onDetachSurface: () -> Unit): Triple<String, Long, String?> {
        val enc: MediaCodec?
        val surf: Surface?
        val m: MediaMuxer?
        val desc: ParcelFileDescriptor?
        val uri: Uri?
        val th: Thread?
        val finishedName: String
        synchronized(lock) {
            if (!running && codec == null) {
                onDetachSurface()
                return Triple("", 0L, null)
            }
            stopRequested = true
            enc = codec
            surf = inputSurface
            m = muxer
            desc = pfd
            uri = outputUri
            th = drainThread
            finishedName = activeFileName
            codec = null
            inputSurface = null
            muxer = null
            pfd = null
            outputUri = null
            drainThread = null
            activeFileName = ""
            running = false
        }

        try { onDetachSurface() } catch (e: Exception) { Log.w(TAG, "onDetachSurface error", e) }
        try { enc?.signalEndOfInputStream() } catch (_: Exception) {}
        try { th?.join(2500) } catch (_: InterruptedException) {}

        var finalBytes = bytesWritten
        val commit = muxerStarted && finalBytes > 0L
        if (m != null) {
            try { if (muxerStarted) m.stop() } catch (e: Exception) { Log.w(TAG, "muxer.stop error", e) }
            try { m.release() } catch (_: Exception) {}
        }
        if (enc != null) {
            try { enc.stop() } catch (_: Exception) {}
            try { enc.release() } catch (_: Exception) {}
        }
        try { surf?.release() } catch (_: Exception) {}
        if (desc != null && commit) {
            try { finalBytes = max(finalBytes, desc.statSize) } catch (_: Exception) {}
        }
        try { desc?.close() } catch (_: Exception) {}
        if (uri != null) {
            dvrStore.finishMediaStoreEntry(uri, commit)
        }
        Log.i(TAG, "Stopped burned-OSD DVR $finishedName bytes=$finalBytes commit=$commit")
        return Triple(finishedName, if (commit) finalBytes else 0L, drainError)
    }

    private fun configureEncoder(w: Int, h: Int): Pair<MediaCodec, Surface> {
        val candidates = listOf(
            Triple(MediaFormat.MIMETYPE_VIDEO_HEVC, 18_000_000, 60),
            Triple(MediaFormat.MIMETYPE_VIDEO_AVC, 20_000_000, 60)
        )
        var lastErr: Exception? = null
        for ((mime, bitrate, fps) in candidates) {
            var c: MediaCodec? = null
            try {
                c = MediaCodec.createEncoderByType(mime)
                val fmt = MediaFormat.createVideoFormat(mime, w, h).apply {
                    setInteger(
                        MediaFormat.KEY_COLOR_FORMAT,
                        MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface
                    )
                    setInteger(MediaFormat.KEY_BIT_RATE, bitrate)
                    setInteger(MediaFormat.KEY_FRAME_RATE, fps)
                    setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
                }
                c.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                val s = c.createInputSurface()
                return Pair(c, s)
            } catch (e: Exception) {
                lastErr = e
                Log.w(TAG, "Encoder $mime ${w}x${h} failed: ${e.message}")
                try { c?.release() } catch (_: Exception) {}
            }
        }
        throw lastErr ?: IllegalStateException("No hardware video encoder available")
    }

    private fun drainLoop(enc: MediaCodec, m: MediaMuxer) {
        val info = MediaCodec.BufferInfo()
        var trackIdx = -1
        var lastPtsUs = -1L
        var basePtsUs = -1L

        try {
            while (true) {
                val outIdx = enc.dequeueOutputBuffer(info, 10_000)
                when {
                    outIdx == MediaCodec.INFO_TRY_AGAIN_LATER -> {
                        if (stopRequested) break
                    }
                    outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                        if (!muxerStarted) {
                            trackIdx = m.addTrack(enc.outputFormat)
                            m.start()
                            muxerStarted = true
                        }
                    }
                    outIdx >= 0 -> {
                        val buf = enc.getOutputBuffer(outIdx)
                        if (buf != null && (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0 &&
                            info.size > 0 && muxerStarted && trackIdx >= 0
                        ) {
                            buf.position(info.offset)
                            buf.limit(info.offset + info.size)
                            if (basePtsUs < 0L) basePtsUs = info.presentationTimeUs
                            var ptsUs = max(0L, info.presentationTimeUs - basePtsUs)
                            if (ptsUs <= lastPtsUs) ptsUs = lastPtsUs + 1L
                            lastPtsUs = ptsUs
                            info.presentationTimeUs = ptsUs
                            m.writeSampleData(trackIdx, buf, info)
                            bytesWritten += info.size.toLong()
                        }
                        val eos = (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0
                        enc.releaseOutputBuffer(outIdx, false)
                        if (eos) break
                    }
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "Burned DVR encoder drain error", e)
            drainError = e.message ?: "encoder error"
        }
    }
}
