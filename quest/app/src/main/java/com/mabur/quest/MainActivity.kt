package com.mabur.quest

import android.app.Activity
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.SurfaceTexture
import android.media.projection.MediaProjectionConfig
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.Surface
import org.json.JSONObject
import java.io.File
import java.nio.ByteBuffer
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

class MainActivity : Activity(), NativeListener, SettingsPanelView.HostActions {

    private lateinit var bridge: NativeBridge
    private lateinit var usbHelper: UsbCardHelper
    private lateinit var dvrStore: LocalDvrStore
    private lateinit var burnDvr: BurnedDvrRecorder
    private lateinit var droneOta: DroneOtaManager
    private lateinit var settingsPanel: SettingsPanelView

    @Volatile private var nativeHandle: Long = 0L
    private var videoSurfaceTexture: SurfaceTexture? = null
    @Volatile private var videoSurface: Surface? = null
    private val frameAvailable = AtomicBoolean(false)
    private val oesSurfaceAttached = AtomicBoolean(false)
    private val loggedFirstOesFrame = AtomicBoolean(false)
    private val stMatrix = FloatArray(16)

    private var lastSpatialJson: String = JSONObject()
        .put("fpvGoggles", false)
        .put("passthrough", true)
        .put("settingsVisibleInGoggles", true)
        .put("handTrackingEnabled", true)
        .put("disableHandsWhenArmed", true)
        .put("droneArmed", false)
        .put("linkStatsOnFpv", true)
        .put("linkStatsFloating", false)
        .put("screenWidthM", 1.92)
        .put("gogglesFovDeg", 62)
        .put("usbAttached", false)
        .put("usbName", "")
        .toString()

    private var usbAttached = false
    private var usbName = ""
    private var lastCalJson: String? = null
    // Seeded so the Stable label is right before the first native OTA state.
    private var lastOtaJson: String? = JSONObject()
        .put("stableMinor", DroneOtaManager.minorOf(BuildConfig.DRONE_PAIR) ?: JSONObject.NULL)
        .toString()
    private var lastOtaCheckJson: String? = null
    private var lastOtaDownloadJson: String? = null
    private var questRec = false
    private var questRecStarting = false
    private var questRecStartedAt: Long = 0L
    private var questRecError: String? = null
    private var burnDvrOn = false
    private var burnDvrStartedAt: Long = 0L
    private var burnDvrName = ""
    private var burnDvrError: String? = null

    companion object {
        private const val REQ_QUEST_REC = 4101
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        val defaultCfg = File(filesDir, "maburgs.default.toml")
        assets.open("maburgs.default.toml").use { input ->
            defaultCfg.outputStream().use { output -> input.copyTo(output) }
        }
        val gsFontFile = File(filesDir, "gs_osd.gfont")
        val assetFontLen = try {
            assets.openFd("gs_osd.gfont").use { it.length }
        } catch (_: Exception) {
            -1L
        }
        if (!gsFontFile.exists() || (assetFontLen > 0L && gsFontFile.length() != assetFontLen)) {
            assets.open("gs_osd.gfont").use { input ->
                gsFontFile.outputStream().use { output -> input.copyTo(output) }
            }
        }
        val calDir = File(filesDir, "cal").apply { mkdirs() }

        dvrStore = LocalDvrStore(this)
        burnDvr = BurnedDvrRecorder(dvrStore)
        settingsPanel = SettingsPanelView(this, this)
        droneOta = DroneOtaManager(
            this,
            onCheckState = { json ->
                lastOtaCheckJson = json
                settingsPanel.evalHandler("onOtaCheck", JSONObject.quote(json))
            },
            onDownloadState = { json ->
                lastOtaDownloadJson = json
                settingsPanel.evalHandler("onOtaDownload", JSONObject.quote(json))
            },
            onReadyToFlash = { path, shaHex, targetVer ->
                val h = nativeHandle
                Log.i("mabur_ota", "onReadyToFlash(handle=$h, ver=$targetVer, path=$path)")
                if (h != 0L) {
                    bridge.nativeOtaStart(h, path, shaHex, targetVer)
                } else {
                    val errObj = JSONObject()
                        .put("state", "error")
                        .put("done", 0L)
                        .put("total", 0L)
                        .put("targetVersion", targetVer)
                        .put("message", "Native engine not initialized")
                        .toString()
                    lastOtaDownloadJson = errObj
                    settingsPanel.evalHandler("onOtaDownload", JSONObject.quote(errObj))
                }
            }
        )

        questRec = QuestRecorderService.isRecording
        questRecStartedAt = QuestRecorderService.startedAtMs
        QuestRecorderService.listener = object : QuestRecorderService.StateListener {
            override fun onQuestRecState(
                recording: Boolean,
                starting: Boolean,
                startedAtMs: Long,
                fileName: String,
                error: String?
            ) {
                runOnUiThread {
                    val finished = questRec && !recording
                    questRec = recording
                    questRecStarting = starting
                    questRecStartedAt = startedAtMs
                    questRecError = error
                    pushQuestStateToUi()
                    if (finished || (!recording && fileName.isNotEmpty())) {
                        settingsPanel.evalHandler("onRecordings", JSONObject.quote(dvrStore.listJson()))
                    }
                }
            }
        }

        usbHelper = UsbCardHelper(this) { attached, name ->
            usbAttached = attached
            usbName = name
            pushQuestStateToUi()
        }
        usbHelper.start()

        bridge = NativeBridge(this)
        nativeHandle = bridge.nativeInit(
            this, defaultCfg.absolutePath, calDir.absolutePath, gsFontFile.absolutePath
        )
        attachVideoOesSurfaceIfReady()
        loadOsdFont("btfl")
    }

    override fun onResume() {
        super.onResume()
        if (nativeHandle != 0L) bridge.nativeOnResume(nativeHandle)
        usbHelper.notifyCurrent()
    }

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        setIntent(intent)
        usbHelper.notifyCurrent()
    }

    override fun onPause() {
        super.onPause()
        if (nativeHandle != 0L) bridge.nativeOnPause(nativeHandle)
    }

    override fun onDestroy() {
        stopBurnDvrSync()
        QuestRecorderService.listener = null
        if (QuestRecorderService.isRecording) {
            startService(Intent(this, QuestRecorderService::class.java).apply {
                action = QuestRecorderService.ACTION_STOP
            })
        }
        usbHelper.stop()
        droneOta.shutdown()
        settingsPanel.detach()
        if (nativeHandle != 0L) {
            bridge.nativeSetVideoOesSurface(nativeHandle, null)
        }
        videoSurface?.release()
        videoSurfaceTexture?.release()
        if (nativeHandle != 0L) {
            bridge.nativeDestroy(nativeHandle)
            nativeHandle = 0L
        }
        super.onDestroy()
    }

    private fun loadOsdFont(fontId: String) {
        val safeId = if (fontId.matches(Regex("[a-z0-9_-]{1,32}"))) fontId else "btfl"
        val bmp: Bitmap? = try {
            assets.open("ui/fonts/$safeId.png").use { BitmapFactory.decodeStream(it) }
        } catch (_: Exception) {
            try {
                assets.open("ui/fonts/btfl.png").use { BitmapFactory.decodeStream(it) }
            } catch (_: Exception) {
                null
            }
        }
        if (bmp == null || nativeHandle == 0L) return
        val rgbaBmp = if (bmp.config == Bitmap.Config.ARGB_8888) bmp else bmp.copy(Bitmap.Config.ARGB_8888, false)
        val buf = ByteBuffer.allocate(rgbaBmp.byteCount)
        rgbaBmp.copyPixelsToBuffer(buf)
        bridge.nativeSetOsdAtlasRgba(nativeHandle, rgbaBmp.width, rgbaBmp.height, buf.array())
        if (rgbaBmp !== bmp) rgbaBmp.recycle()
        bmp.recycle()
    }

    private fun appendDynamicQuestFields(obj: JSONObject): JSONObject {
        obj.put("usbAttached", usbAttached)
        obj.put("usbName", usbName)
        obj.put("questRec", questRec)
        obj.put("questRecStarting", questRecStarting)
        obj.put("questRecStartedAt", if (questRecStartedAt > 0L) questRecStartedAt else JSONObject.NULL)
        obj.put("questRecError", questRecError ?: JSONObject.NULL)
        obj.put("burnDvr", burnDvrOn)
        obj.put("burnDvrStartedAt", if (burnDvrStartedAt > 0L) burnDvrStartedAt else JSONObject.NULL)
        obj.put("burnDvrName", burnDvrName)
        obj.put("burnDvrError", burnDvrError ?: JSONObject.NULL)
        return obj
    }

    private fun pushQuestStateToUi() {
        val obj = try { JSONObject(lastSpatialJson) } catch (_: Exception) { JSONObject() }
        appendDynamicQuestFields(obj)
        lastSpatialJson = obj.toString()
        settingsPanel.evalHandler("onQuestState", JSONObject.quote(lastSpatialJson))
    }

    private fun attachVideoOesSurfaceIfReady() {
        val h = nativeHandle
        val s = videoSurface
        if (h != 0L && s != null && oesSurfaceAttached.compareAndSet(false, true)) {
            bridge.nativeSetVideoOesSurface(h, s)
            Log.i("mabur_gl", "attached video OES surface")
        }
    }

    // ---- NativeListener ----

    override fun onVideoTextureReady(oesTexId: Int) {
        val st = SurfaceTexture(oesTexId)
        st.setDefaultBufferSize(1920, 1080)
        st.setOnFrameAvailableListener({ frameAvailable.set(true) }, Handler(Looper.getMainLooper()))
        val s = Surface(st)
        videoSurfaceTexture = st
        videoSurface = s
        oesSurfaceAttached.set(false)
        loggedFirstOesFrame.set(false)
        attachVideoOesSurfaceIfReady()
    }

    override fun onSettingsSurfaceReady(surface: Surface, width: Int, height: Int) {
        settingsPanel.attachSurface(surface, width, height)
    }

    override fun onUiEvents(actions: IntArray, us: FloatArray, vs: FloatArray, scrollYs: FloatArray) {
        settingsPanel.dispatchPointerEvents(actions, us, vs, scrollYs)
    }

    override fun onPollVideoTexture() {
        val st = videoSurfaceTexture ?: return
        if (frameAvailable.getAndSet(false)) {
            st.updateTexImage()
            st.getTransformMatrix(stMatrix)
            if (loggedFirstOesFrame.compareAndSet(false, true)) {
                Log.i("mabur_gl", "first OES video frame latched")
            }
            val h = nativeHandle
            if (h != 0L) {
                bridge.nativeSetVideoFrameInfo(h, true, 0, 0, stMatrix)
            }
        }
    }

    override fun onSpatialStateChanged(
        fpvGoggles: Boolean,
        passthrough: Boolean,
        settingsVisible: Boolean,
        handTrackingEnabled: Boolean,
        disableHandsWhenArmed: Boolean,
        droneArmed: Boolean,
        linkStatsOnFpv: Boolean,
        linkStatsFloating: Boolean,
        screenW: Float,
        gogglesFovDeg: Float,
        displayHz: Float
    ) {
        val obj = JSONObject()
            .put("fpvGoggles", fpvGoggles)
            .put("passthrough", passthrough)
            .put("settingsVisibleInGoggles", settingsVisible)
            .put("handTrackingEnabled", handTrackingEnabled)
            .put("disableHandsWhenArmed", disableHandsWhenArmed)
            .put("droneArmed", droneArmed)
            .put("linkStatsOnFpv", linkStatsOnFpv)
            .put("linkStatsFloating", linkStatsFloating)
            .put("screenWidthM", screenW.toDouble())
            .put("gogglesFovDeg", gogglesFovDeg.toDouble())
            .put("displayHz", displayHz.toDouble())
        appendDynamicQuestFields(obj)
        lastSpatialJson = obj.toString()
        settingsPanel.evalHandler("onQuestState", JSONObject.quote(lastSpatialJson))
    }

    override fun onStats(statsJson: String) {
        settingsPanel.evalHandler("onStats", JSONObject.quote(statsJson))
    }

    override fun onParams(paramsJson: String) {
        settingsPanel.evalHandler("onParams", JSONObject.quote(paramsJson))
    }

    override fun onCalState(calJson: String) {
        lastCalJson = calJson
        settingsPanel.evalHandler("onCalState", JSONObject.quote(calJson))
    }

    override fun onOtaState(otaJson: String) {
        lastOtaJson = JSONObject(otaJson)
            .put("stableMinor", DroneOtaManager.minorOf(BuildConfig.DRONE_PAIR) ?: JSONObject.NULL)
            .toString()
        settingsPanel.evalHandler("onOtaState", JSONObject.quote(lastOtaJson!!))
    }

    override fun onChannel(channel: Int) {
        settingsPanel.evalHandler("onChannel", channel.toString())
    }

    override fun onError(reason: String) {
        val msg = mapCoreError(reason)
        val json = JSONObject().put("state", "error").put("error", msg).toString()
        settingsPanel.evalHandler("onSessionState", JSONObject.quote(json))
    }

    override fun onSessionState(state: String, mode: String, ch: Int, width: Int) {
        if (state == "idle" || state == "error") {
            loggedFirstOesFrame.set(false)
            if (burnDvrOn || burnDvr.isRunning()) stopBurnDvrAsync()
            if (nativeHandle != 0L) bridge.nativeResetVideo(nativeHandle)
            usbHelper.close()
        }
        val obj = JSONObject()
            .put("state", state)
            .put("mode", mode)
            .put("ch", ch)
            .put("w", width)
        if (state == "live") obj.put("startedAt", System.currentTimeMillis())
        settingsPanel.evalHandler("onSessionState", JSONObject.quote(obj.toString()))
    }

    override fun onRecClosed(name: String, bytes: Long, err: Int) {
        if (bytes > 0L && name.isNotEmpty()) {
            Thread {
                dvrStore.publishToGallery(name)
                settingsPanel.evalHandler("onRecordings", JSONObject.quote(dvrStore.listJson()))
                settingsPanel.evalHandler("onRecClosed", "${JSONObject.quote(name)}, $bytes, $err")
            }.start()
        } else {
            settingsPanel.evalHandler("onRecClosed", "${JSONObject.quote(name)}, $bytes, $err")
        }
    }

    // ---- SettingsPanelView.HostActions ----

    override fun connect(mode: String, ch: Int, w: Int, overlayToml: String, relay: String) {
        if (nativeHandle == 0L) return
        Log.i("mabur_usb", "connect requested mode=$mode ch=$ch w=$w relay='${relay}'")
        bridge.nativeResetVideo(nativeHandle)

        val hasRelay = relay.isNotBlank()
        val max = UsbCardHelper.usbMax(mode == "gs", hasRelay)
        if (max == 0) {
            bridge.nativeConnect(nativeHandle, mode, ch, w, overlayToml, relay, intArrayOf())
            return
        }
        onSessionState("connecting", mode, ch, w)
        try {
            usbHelper.requestAndOpenAll(max, hasRelay) { fds, err ->
                if (err != null || !UsbCardHelper.hasRadio(fds.size, hasRelay)) {
                    onError(err ?: "No RTL8812EU/8812AU/8812CU/8821AU card found or USB permission denied.")
                    return@requestAndOpenAll
                }
                bridge.nativeConnect(nativeHandle, mode, ch, w, overlayToml, relay, fds)
            }
        } catch (e: Exception) {
            Log.e("mabur_usb", "connect USB exception", e)
            onError("USB connect failed: ${e.message}")
        }
    }

    override fun disconnect() {
        if (burnDvrOn || burnDvr.isRunning()) stopBurnDvrAsync()
        if (nativeHandle != 0L) bridge.nativeDisconnect(nativeHandle)
    }

    override fun setRec(on: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetVtxRec(nativeHandle, on)
    }

    override fun setLocalRec(name: String) {
        if (nativeHandle == 0L) return
        if (name.isBlank()) {
            bridge.nativeSetLocalRec(nativeHandle, false, "", "")
        } else {
            val f = dvrStore.fileFor(name)
            bridge.nativeSetLocalRec(nativeHandle, true, f.absolutePath, f.name)
        }
    }

    override fun setBurnDvr(name: String) {
        if (nativeHandle == 0L) return
        if (name.isBlank()) {
            stopBurnDvrAsync()
            return
        }
        Thread {
            try {
                if (burnDvr.isRunning()) {
                    stopBurnDvrSync()
                }
                val sz = bridge.nativeGetVideoSize(nativeHandle)
                val res = burnDvr.start(name, sz[0], sz[1])
                bridge.nativeSetBurnDvrSurface(nativeHandle, res.surface, res.width, res.height)
                runOnUiThread {
                    burnDvrOn = true
                    burnDvrStartedAt = System.currentTimeMillis()
                    burnDvrName = res.fileName
                    burnDvrError = null
                    pushQuestStateToUi()
                    settingsPanel.evalHandler("onRecordings", JSONObject.quote(dvrStore.listJson()))
                }
            } catch (e: Exception) {
                runOnUiThread {
                    burnDvrOn = false
                    burnDvrStartedAt = 0L
                    burnDvrName = ""
                    burnDvrError = "Burned DVR failed: ${e.message}"
                    pushQuestStateToUi()
                }
            }
        }.start()
    }

    private fun stopBurnDvrSync() {
        if (!burnDvr.isRunning() && !burnDvrOn) return
        val (finishedName, bytes, errMsg) = burnDvr.stop {
            if (nativeHandle != 0L) {
                bridge.nativeSetBurnDvrSurface(nativeHandle, null, 0, 0)
            }
        }
        burnDvrOn = false
        burnDvrStartedAt = 0L
        burnDvrName = ""
        burnDvrError = errMsg
        if (finishedName.isNotEmpty()) {
            runOnUiThread {
                pushQuestStateToUi()
                settingsPanel.evalHandler("onRecordings", JSONObject.quote(dvrStore.listJson()))
                settingsPanel.evalHandler(
                    "onRecClosed",
                    "${JSONObject.quote(finishedName)}, $bytes, ${if (errMsg != null) 2 else 0}"
                )
            }
        }
    }

    private fun stopBurnDvrAsync() {
        Thread {
            stopBurnDvrSync()
            runOnUiThread { pushQuestStateToUi() }
        }.start()
    }

    override fun setQuestRec(on: Boolean) {
        runOnUiThread {
            if (!on) {
                questRecStarting = false
                pushQuestStateToUi()
                startService(Intent(this, QuestRecorderService::class.java).apply {
                    action = QuestRecorderService.ACTION_STOP
                })
                return@runOnUiThread
            }
            if (questRec || questRecStarting) return@runOnUiThread
            questRecStarting = true
            questRecError = null
            pushQuestStateToUi()
            try {
                val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
                val captureIntent = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                    mpm.createScreenCaptureIntent(MediaProjectionConfig.createConfigForDefaultDisplay())
                } else {
                    mpm.createScreenCaptureIntent()
                }
                @Suppress("DEPRECATION")
                startActivityForResult(captureIntent, REQ_QUEST_REC)
            } catch (e: Exception) {
                questRecStarting = false
                questRecError = "Quest recording unavailable: ${e.message}"
                pushQuestStateToUi()
            }
        }
    }

    @Deprecated("Required for Activity without AppCompat ActivityResultLauncher")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        @Suppress("DEPRECATION")
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != REQ_QUEST_REC) return
        if (resultCode != RESULT_OK || data == null) {
            questRecStarting = false
            questRecError = "Quest recording permission cancelled."
            pushQuestStateToUi()
            return
        }
        val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
        val fileName = "quest-$stamp.mp4"
        val svcIntent = Intent(this, QuestRecorderService::class.java).apply {
            action = QuestRecorderService.ACTION_START
            putExtra(QuestRecorderService.EXTRA_RESULT_CODE, resultCode)
            putExtra(QuestRecorderService.EXTRA_RESULT_DATA, data)
            putExtra(QuestRecorderService.EXTRA_FILE_NAME, fileName)
        }
        startForegroundService(svcIntent)
    }

    override fun paramSet(id: String, text: String) {
        if (nativeHandle != 0L) bridge.nativeParamSet(nativeHandle, id, text)
    }

    override fun paramRefresh() {
        if (nativeHandle != 0L) bridge.nativeParamRefresh(nativeHandle)
    }

    override fun calStart(tokensCsv: String) {
        if (nativeHandle != 0L) bridge.nativeCalStart(nativeHandle, tokensCsv)
    }

    override fun calAbort() {
        if (nativeHandle != 0L) bridge.nativeCalAbort(nativeHandle)
    }

    override fun otaCheck(channel: String, board: String, currentVersion: String) {
        droneOta.checkRelease(channel, board, currentVersion)
    }

    override fun otaStart(binaryUrl: String, sha256Url: String, targetVersion: String) {
        droneOta.startDownloadAndVerify(binaryUrl, sha256Url, targetVersion)
    }

    override fun otaCancel() {
        droneOta.cancel()
        if (nativeHandle != 0L) bridge.nativeOtaCancel(nativeHandle)
    }

    override fun otaRefreshIdent() {
        if (nativeHandle != 0L) bridge.nativeOtaRefreshIdent(nativeHandle)
    }

    override fun setColortrans(on: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetColortrans(nativeHandle, on)
    }

    override fun setOsdFont(id: String) = loadOsdFont(id)

    override fun setPhaseLock(on: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetPhaseLock(nativeHandle, on)
    }

    override fun setFpvGoggles(on: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetFpvGoggles(nativeHandle, on)
    }

    override fun recenterWindows() {
        if (nativeHandle != 0L) bridge.nativeRecenterWindows(nativeHandle)
    }

    override fun setScreenWidth(m: Float) {
        if (nativeHandle != 0L) bridge.nativeSetScreenWidth(nativeHandle, m)
    }

    override fun setGogglesFov(deg: Float) {
        if (nativeHandle != 0L) bridge.nativeSetGogglesFov(nativeHandle, deg)
    }

    override fun setGogglesSettingsVisible(visible: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetSettingsVisibleInGoggles(nativeHandle, visible)
    }

    override fun setHandTracking(enabled: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetHandTracking(nativeHandle, enabled)
    }

    override fun setDisableHandsWhenArmed(enabled: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetDisableHandsWhenArmed(nativeHandle, enabled)
    }

    override fun setLinkStatsOnFpv(enabled: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetLinkStatsOnFpv(nativeHandle, enabled)
    }

    override fun setLinkStatsFloating(enabled: Boolean) {
        if (nativeHandle != 0L) bridge.nativeSetLinkStatsFloating(nativeHandle, enabled)
    }

    override fun requestUsbPermission() {
        try {
            usbHelper.requestAndOpenAll(Int.MAX_VALUE) { fds, err ->
                usbHelper.close()
                usbHelper.notifyCurrent()
                if (fds.isEmpty() && err != null) {
                    Log.w("mabur_usb", "requestUsbPermission: $err")
                }
            }
        } catch (e: Exception) {
            Log.e("mabur_usb", "requestUsbPermission failed", e)
        }
    }

    override fun requestState() {
        pushQuestStateToUi()
        lastCalJson?.let { settingsPanel.evalHandler("onCalState", JSONObject.quote(it)) }
        lastOtaJson?.let { settingsPanel.evalHandler("onOtaState", JSONObject.quote(it)) }
        lastOtaCheckJson?.let { settingsPanel.evalHandler("onOtaCheck", JSONObject.quote(it)) }
        lastOtaDownloadJson?.let { settingsPanel.evalHandler("onOtaDownload", JSONObject.quote(it)) }
        settingsPanel.evalHandler("onRecordings", JSONObject.quote(dvrStore.listJson()))
    }

    override fun listRecordings(): String = dvrStore.listJson()

    override fun deleteRecording(name: String) {
        dvrStore.delete(name)
        settingsPanel.evalHandler("onRecordings", JSONObject.quote(dvrStore.listJson()))
    }

    override fun openRecording(name: String) {
        val loc = dvrStore.displayPath(name)
        copyText(loc)
        runOnUiThread {
            android.widget.Toast.makeText(
                this,
                "Saved at $loc (path copied)",
                android.widget.Toast.LENGTH_LONG
            ).show()
        }
    }

    override fun copyText(text: String) {
        val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        cm.setPrimaryClip(ClipData.newPlainText("mabur stats", text))
    }
}

// "USB card N failed to open: <why>" keeps its card name; <why> maps like any error.
internal fun mapCoreError(reason: String): String {
    val m = Regex("^(USB card \\d+) failed to open: (.*)$").find(reason)
    if (m != null) {
        val why = m.groupValues[2]
        val hint = mapCoreReason(why)
        return if (hint == why) reason else "${m.groupValues[1]}: $hint"
    }
    return mapCoreReason(reason)
}

private fun mapCoreReason(reason: String): String = when {
    reason.contains("claim failed") -> "Card busy or permission denied. Replug the dongle and press Connect."
    reason.contains("card lost") -> "Card lost (unplugged?). Press Connect to restart."
    reason.contains("unsupported chip") -> "Unsupported card chip."
    reason.contains("relay unreachable") -> "CPE relay not reachable — check Wi-Fi and the relay address, then press Connect."
    reason.contains("relay owned") -> "CPE relay is owned by another client. Stop it, wait 2 s, then press Connect."
    reason.contains("relay cannot tune") -> "CPE relay could not tune to this channel/width."
    reason.contains("relay lost") -> "CPE relay connection lost. Press Connect to restart."
    reason.contains("relay taken") -> "Another client took over the CPE relay."
    else -> reason
}
