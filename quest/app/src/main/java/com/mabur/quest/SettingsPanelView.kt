package com.mabur.quest

import android.annotation.SuppressLint
import android.app.Presentation
import android.content.Context
import android.graphics.Color
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import android.view.InputDevice
import android.view.MotionEvent
import android.view.Surface
import android.view.ViewGroup
import android.webkit.ConsoleMessage
import android.webkit.JavascriptInterface
import android.webkit.WebChromeClient
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import androidx.webkit.WebViewAssetLoader
import java.util.concurrent.atomic.AtomicReference

class SettingsPanelView(
    private val context: Context,
    private val host: HostActions
) {
    interface HostActions {
        fun connect(mode: String, ch: Int, w: Int, overlayToml: String, relay: String)
        fun disconnect()
        fun setRec(on: Boolean)
        fun setLocalRec(name: String)
        fun setBurnDvr(name: String)
        fun setQuestRec(on: Boolean)
        fun paramSet(id: String, text: String)
        fun paramRefresh()
        fun calStart(tokensCsv: String)
        fun calAbort()
        fun otaCheck(channel: String, board: String, currentVersion: String)
        fun otaStart(binaryUrl: String, sha256Url: String, targetVersion: String)
        fun otaCancel()
        fun otaRefreshIdent()
        fun setColortrans(on: Boolean)
        fun setOsdFont(id: String)
        fun setPhaseLock(on: Boolean)
        fun setFpvGoggles(on: Boolean)
        fun recenterWindows()
        fun setScreenWidth(m: Float)
        fun setGogglesFov(deg: Float)
        fun setGogglesSettingsVisible(visible: Boolean)
        fun setHandTracking(enabled: Boolean)
        fun setDisableHandsWhenArmed(enabled: Boolean)
        fun setLinkStatsOnFpv(enabled: Boolean)
        fun setLinkStatsFloating(enabled: Boolean)
        fun requestUsbPermission()
        fun requestState()
        fun listRecordings(): String
        fun deleteRecording(name: String)
        fun openRecording(name: String)
        fun copyText(text: String)
    }

    private val mainHandler = Handler(Looper.getMainLooper())
    private var virtualDisplay: VirtualDisplay? = null
    private var presentation: Presentation? = null
    private var webView: WebView? = null
    private var panelW = 920
    private var panelH = 1280
    private var pageReady = false
    private var downTimeMs = 0L
    private var lastEventTimeMs = 0L
    private var touchActive = false
    private val pendingHover = AtomicReference<FloatArray?>(null)

    @SuppressLint("SetJavaScriptEnabled")
    fun attachSurface(surface: Surface, width: Int, height: Int) {
        mainHandler.post {
            detachNow()
            Log.i("mabur_ui", "attachSurface ${width}x${height}")
            panelW = width
            panelH = height
            val dm = context.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
            val vd = dm.createVirtualDisplay(
                "mabur-quest-settings",
                width,
                height,
                260,
                surface,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY or
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION
            )
            virtualDisplay = vd

            val pres = Presentation(context, vd.display)
            val wv = WebView(pres.context).apply {
                setBackgroundColor(Color.parseColor("#161826"))
                layoutParams = ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT
                )
                settings.javaScriptEnabled = true
                settings.domStorageEnabled = true
                settings.useWideViewPort = false
                settings.loadWithOverviewMode = false
                settings.cacheMode = WebSettings.LOAD_DEFAULT
                isVerticalScrollBarEnabled = true

                val assetLoader = WebViewAssetLoader.Builder()
                    .addPathHandler("/assets/", WebViewAssetLoader.AssetsPathHandler(context))
                    .build()

                webViewClient = object : WebViewClient() {
                    override fun shouldInterceptRequest(
                        view: WebView?,
                        request: WebResourceRequest
                    ): WebResourceResponse? = assetLoader.shouldInterceptRequest(request.url)

                    override fun onPageFinished(view: WebView?, url: String?) {
                        Log.i("mabur_ui", "onPageFinished $url")
                        pageReady = true
                        host.requestState()
                    }
                }
                webChromeClient = object : WebChromeClient() {
                    override fun onConsoleMessage(cm: ConsoleMessage): Boolean {
                        val msg = "${cm.message()} (${cm.sourceId()}:${cm.lineNumber()})"
                        when (cm.messageLevel()) {
                            ConsoleMessage.MessageLevel.ERROR -> Log.e("mabur_js", msg)
                            ConsoleMessage.MessageLevel.WARNING -> Log.w("mabur_js", msg)
                            else -> Log.i("mabur_js", msg)
                        }
                        return true
                    }
                }
                addJavascriptInterface(JsBridge(host), "MaburQuest")
                loadUrl("https://appassets.androidplatform.net/assets/ui/index.html?quest=1")
            }
            pres.setContentView(wv)
            pres.show()
            webView = wv
            presentation = pres
        }
    }

    fun dispatchPointerEvents(actions: IntArray, us: FloatArray, vs: FloatArray, scrollYs: FloatArray) {
        var hoverOnly = actions.isNotEmpty()
        for (a in actions) {
            if (a != 3) {
                hoverOnly = false
                break
            }
        }
        if (hoverOnly) {
            val last = actions.size - 1
            if (pendingHover.getAndSet(floatArrayOf(us[last], vs[last])) == null) {
                mainHandler.post {
                    val hv = pendingHover.getAndSet(null) ?: return@post
                    if (touchActive) return@post
                    val wv = webView ?: return@post
                    val now = maxOf(SystemClock.uptimeMillis(), lastEventTimeMs + 1L)
                    lastEventTimeMs = now
                    val x = (hv[0] * panelW).coerceIn(0f, panelW.toFloat())
                    val y = (hv[1] * panelH).coerceIn(0f, panelH.toFloat())
                    val ev = MotionEvent.obtain(now, now, MotionEvent.ACTION_HOVER_MOVE, x, y, 0)
                    ev.source = InputDevice.SOURCE_MOUSE
                    wv.dispatchGenericMotionEvent(ev)
                    ev.recycle()
                }
            }
            return
        }

        mainHandler.post {
            val wv = webView ?: return@post
            pendingHover.set(null)
            for (i in actions.indices) {
                val now = maxOf(SystemClock.uptimeMillis(), lastEventTimeMs + 1L)
                lastEventTimeMs = now
                val x = (us[i] * panelW).coerceIn(0f, panelW.toFloat())
                val y = (vs[i] * panelH).coerceIn(0f, panelH.toFloat())
                when (actions[i]) {
                    0 -> { // Down
                        downTimeMs = now
                        touchActive = true
                        val ev = obtainFingerTouchEvent(downTimeMs, now, MotionEvent.ACTION_DOWN, x, y)
                        wv.dispatchTouchEvent(ev)
                        ev.recycle()
                    }
                    1 -> { // Move
                        if (!touchActive) {
                            downTimeMs = now
                            touchActive = true
                            val downEv = obtainFingerTouchEvent(downTimeMs, now, MotionEvent.ACTION_DOWN, x, y)
                            wv.dispatchTouchEvent(downEv)
                            downEv.recycle()
                        } else {
                            val ev = obtainFingerTouchEvent(downTimeMs, now, MotionEvent.ACTION_MOVE, x, y)
                            wv.dispatchTouchEvent(ev)
                            ev.recycle()
                        }
                    }
                    2 -> { // Up
                        if (touchActive) {
                            val ev = obtainFingerTouchEvent(downTimeMs, now, MotionEvent.ACTION_UP, x, y)
                            wv.dispatchTouchEvent(ev)
                            ev.recycle()
                            touchActive = false
                        }
                    }
                    3 -> { // Hover
                        if (!touchActive) {
                            val ev = MotionEvent.obtain(now, now, MotionEvent.ACTION_HOVER_MOVE, x, y, 0)
                            ev.source = InputDevice.SOURCE_MOUSE
                            wv.dispatchGenericMotionEvent(ev)
                            ev.recycle()
                        }
                    }
                    4 -> { // Scroll
                        val props = arrayOf(MotionEvent.PointerProperties().apply {
                            id = 0
                            toolType = MotionEvent.TOOL_TYPE_MOUSE
                        })
                        val coords = arrayOf(MotionEvent.PointerCoords().apply {
                            this.x = x
                            this.y = y
                            setAxisValue(MotionEvent.AXIS_VSCROLL, scrollYs[i])
                        })
                        val ev = MotionEvent.obtain(
                            now, now, MotionEvent.ACTION_SCROLL, 1, props, coords,
                            0, 0, 1f, 1f, 0, 0, InputDevice.SOURCE_CLASS_POINTER, 0
                        )
                        wv.dispatchGenericMotionEvent(ev)
                        ev.recycle()
                    }
                }
            }
        }
    }

    private fun obtainFingerTouchEvent(
        downTime: Long,
        eventTime: Long,
        action: Int,
        x: Float,
        y: Float
    ): MotionEvent {
        val props = arrayOf(MotionEvent.PointerProperties().apply {
            id = 0
            toolType = MotionEvent.TOOL_TYPE_FINGER
        })
        val coords = arrayOf(MotionEvent.PointerCoords().apply {
            this.x = x
            this.y = y
            pressure = if (action == MotionEvent.ACTION_UP) 0f else 1.0f
            size = 0.05f
        })
        return MotionEvent.obtain(
            downTime, eventTime, action, 1, props, coords,
            0, 0, 1f, 1f, 0, 0, InputDevice.SOURCE_TOUCHSCREEN, 0
        )
    }

    fun evalHandler(fn: String, argExpr: String) {
        mainHandler.post {
            if (!pageReady) return@post
            webView?.evaluateJavascript(
                "window.__maburQuest && window.__maburQuest.$fn($argExpr);",
                null
            )
        }
    }

    private fun detachNow() {
        pageReady = false
        touchActive = false
        pendingHover.set(null)
        webView?.destroy()
        webView = null
        presentation?.dismiss()
        presentation = null
        virtualDisplay?.release()
        virtualDisplay = null
    }

    fun detach() {
        mainHandler.post { detachNow() }
    }

    private class JsBridge(private val h: HostActions) {
        @JavascriptInterface fun connect(mode: String, ch: Int, w: Int, overlayToml: String, relay: String) =
            h.connect(mode, ch, w, overlayToml, relay)
        @JavascriptInterface fun disconnect() = h.disconnect()
        @JavascriptInterface fun setRec(on: Boolean) = h.setRec(on)
        @JavascriptInterface fun setLocalRec(name: String) = h.setLocalRec(name)
        @JavascriptInterface fun setBurnDvr(name: String) = h.setBurnDvr(name)
        @JavascriptInterface fun setQuestRec(on: Boolean) = h.setQuestRec(on)
        @JavascriptInterface fun paramSet(id: String, text: String) = h.paramSet(id, text)
        @JavascriptInterface fun paramRefresh() = h.paramRefresh()
        @JavascriptInterface fun calStart(tokensCsv: String) = h.calStart(tokensCsv)
        @JavascriptInterface fun calAbort() = h.calAbort()
        @JavascriptInterface fun otaCheck(channel: String, board: String, currentVersion: String) {
            Log.i("mabur_ota", "js otaCheck(channel=$channel, board=$board, ver=$currentVersion)")
            h.otaCheck(channel, board, currentVersion)
        }
        @JavascriptInterface fun otaStart(binaryUrl: String, sha256Url: String, targetVersion: String) {
            Log.i("mabur_ota", "js otaStart(ver=$targetVersion, url=$binaryUrl)")
            h.otaStart(binaryUrl, sha256Url, targetVersion)
        }
        @JavascriptInterface fun otaCancel() {
            Log.i("mabur_ota", "js otaCancel()")
            h.otaCancel()
        }
        @JavascriptInterface fun otaRefreshIdent() = h.otaRefreshIdent()
        @JavascriptInterface fun setColortrans(on: Boolean) = h.setColortrans(on)
        @JavascriptInterface fun setOsdFont(id: String) = h.setOsdFont(id)
        @JavascriptInterface fun setPhaseLock(on: Boolean) = h.setPhaseLock(on)
        @JavascriptInterface fun setFpvGoggles(on: Boolean) = h.setFpvGoggles(on)
        @JavascriptInterface fun recenterWindows() = h.recenterWindows()
        @JavascriptInterface fun setScreenWidth(m: Float) = h.setScreenWidth(m)
        @JavascriptInterface fun setGogglesFov(deg: Float) = h.setGogglesFov(deg)
        @JavascriptInterface fun setGogglesSettingsVisible(v: Boolean) = h.setGogglesSettingsVisible(v)
        @JavascriptInterface fun setHandTracking(on: Boolean) = h.setHandTracking(on)
        @JavascriptInterface fun setDisableHandsWhenArmed(on: Boolean) = h.setDisableHandsWhenArmed(on)
        @JavascriptInterface fun setLinkStatsOnFpv(on: Boolean) = h.setLinkStatsOnFpv(on)
        @JavascriptInterface fun setLinkStatsFloating(on: Boolean) = h.setLinkStatsFloating(on)
        @JavascriptInterface fun requestUsbPermission() = h.requestUsbPermission()
        @JavascriptInterface fun requestState() = h.requestState()
        @JavascriptInterface fun listRecordings(): String = h.listRecordings()
        @JavascriptInterface fun deleteRecording(name: String) = h.deleteRecording(name)
        @JavascriptInterface fun openRecording(name: String) = h.openRecording(name)
        @JavascriptInterface fun copyText(text: String) = h.copyText(text)
    }
}
