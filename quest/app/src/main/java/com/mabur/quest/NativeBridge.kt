package com.mabur.quest

import android.view.Surface

interface NativeListener {
    fun onVideoTextureReady(oesTexId: Int)
    fun onSettingsSurfaceReady(surface: Surface, width: Int, height: Int)
    fun onUiEvents(actions: IntArray, us: FloatArray, vs: FloatArray, scrollYs: FloatArray)
    fun onPollVideoTexture()
    fun onSpatialStateChanged(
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
    )
    fun onStats(statsJson: String)
    fun onParams(paramsJson: String)
    fun onCalState(calJson: String)
    fun onOtaState(otaJson: String)
    fun onChannel(channel: Int)
    fun onError(reason: String)
    fun onSessionState(state: String, mode: String, ch: Int, width: Int)
    fun onRecClosed(name: String, bytes: Long, err: Int)
}

class NativeBridge(private val listener: NativeListener) {

    companion object {
        init {
            System.loadLibrary("mabur_quest")
        }
    }

    external fun nativeInit(
        activity: Any,
        defaultConfigPath: String,
        calLogDir: String,
        gsFontPath: String
    ): Long
    external fun nativeDestroy(handle: Long)
    external fun nativeOnResume(handle: Long)
    external fun nativeOnPause(handle: Long)

    external fun nativeSetVideoOesSurface(handle: Long, surface: Surface?)
    external fun nativeSetVideoFrameInfo(
        handle: Long,
        hasPicture: Boolean,
        width: Int,
        height: Int,
        stMatrix: FloatArray
    )
    external fun nativeResetVideo(handle: Long)
    external fun nativeSetColortrans(handle: Long, enabled: Boolean)
    external fun nativeSetBurnDvrSurface(handle: Long, surface: Surface?, width: Int, height: Int)
    external fun nativeGetVideoSize(handle: Long): IntArray
    external fun nativeSetOsdAtlasRgba(handle: Long, width: Int, height: Int, rgba: ByteArray)

    external fun nativeSetFpvGoggles(handle: Long, enabled: Boolean)
    external fun nativeRecenterWindows(handle: Long)
    external fun nativeSetScreenWidth(handle: Long, widthM: Float)
    external fun nativeSetGogglesFov(handle: Long, fovDeg: Float)
    external fun nativeSetSettingsVisibleInGoggles(handle: Long, visible: Boolean)
    external fun nativeSetHandTracking(handle: Long, enabled: Boolean)
    external fun nativeSetDisableHandsWhenArmed(handle: Long, enabled: Boolean)
    external fun nativeSetLinkStatsOnFpv(handle: Long, enabled: Boolean)
    external fun nativeSetLinkStatsFloating(handle: Long, enabled: Boolean)

    external fun nativeConnect(
        handle: Long,
        mode: String,
        ch: Int,
        width: Int,
        overlayToml: String,
        relayAddr: String,
        usbFds: IntArray
    )
    external fun nativeDisconnect(handle: Long)
    external fun nativeSetVtxRec(handle: Long, on: Boolean)
    external fun nativeSetLocalRec(handle: Long, on: Boolean, path: String, fileName: String)
    external fun nativeRequestIdr(handle: Long)
    external fun nativeSetPhaseLock(handle: Long, enabled: Boolean)
    external fun nativeParamRefresh(handle: Long)
    external fun nativeParamSet(handle: Long, id: String, text: String)
    external fun nativeCalStart(handle: Long, tokensCsv: String)
    external fun nativeCalAbort(handle: Long)
    external fun nativeOtaStart(handle: Long, filePath: String, sha256Hex: String, targetVersion: String)
    external fun nativeOtaCancel(handle: Long)
    external fun nativeOtaRefreshIdent(handle: Long)

    // Called from C++ JNI
    fun onNativeVideoTextureReady(oesTexId: Int) = listener.onVideoTextureReady(oesTexId)
    fun onNativeSettingsSurfaceReady(surface: Surface, width: Int, height: Int) =
        listener.onSettingsSurfaceReady(surface, width, height)
    fun onNativeUiEvents(actions: IntArray, us: FloatArray, vs: FloatArray, scrollYs: FloatArray) =
        listener.onUiEvents(actions, us, vs, scrollYs)
    fun onNativePollVideoTexture() = listener.onPollVideoTexture()
    fun onNativeSpatialStateChanged(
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
    ) = listener.onSpatialStateChanged(
        fpvGoggles, passthrough, settingsVisible,
        handTrackingEnabled, disableHandsWhenArmed, droneArmed,
        linkStatsOnFpv, linkStatsFloating,
        screenW, gogglesFovDeg, displayHz
    )

    fun onNativeStats(statsJson: String) = listener.onStats(statsJson)
    fun onNativeParams(paramsJson: String) = listener.onParams(paramsJson)
    fun onNativeCalState(calJson: String) = listener.onCalState(calJson)
    fun onNativeOtaState(otaJson: String) = listener.onOtaState(otaJson)
    fun onNativeChannel(channel: Int) = listener.onChannel(channel)
    fun onNativeError(reason: String) = listener.onError(reason)
    fun onNativeSessionState(state: String, mode: String, ch: Int, width: Int) =
        listener.onSessionState(state, mode, ch, width)
    fun onNativeRecClosed(name: String, bytes: Long, err: Int) =
        listener.onRecClosed(name, bytes, err)
}
