package com.mabur.quest

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.core.content.ContextCompat

class UsbCardHelper(
    private val context: Context,
    private val onStatusChanged: (attached: Boolean, name: String) -> Unit
) {
    companion object {
        private const val TAG = "mabur_usb"
        private const val ACTION_USB_PERM = "com.mabur.quest.USB_PERMISSION"

        private val SUPPORTED = setOf(
            0x0bda to 0xa81a,
            0x0bda to 0x881a,
            0x0bda to 0x8812,
            0x0bda to 0xc812,
            0x2357 to 0x011e,
            0x2357 to 0x0120,
            0x2357 to 0x0122
        )

        // Exactly the ids native kCards (quest_gs_engine.cpp) opens; any other
        // Realtek/TP-Link device (a USB Ethernet, say) is not a card.
        fun isSupportedId(vid: Int, pid: Int): Boolean = (vid to pid) in SUPPORTED

        fun isSupported(d: UsbDevice): Boolean = isSupportedId(d.vendorId, d.productId)

        // USB cards a session asks for: GS takes every card, the spotter one,
        // and the spotter with a relay none (it listens on the relay alone).
        fun usbMax(gs: Boolean, relay: Boolean): Int = when {
            gs -> Int.MAX_VALUE
            relay -> 0
            else -> 1
        }

        // A session needs a radio: a card, or the relay.
        fun hasRadio(fdCount: Int, relay: Boolean): Boolean = fdCount > 0 || relay

        // Granted devices in device-list order, at most max.
        fun planCards(devices: List<String>, granted: Set<String>, max: Int): List<String> =
            devices.filter { it in granted }.take(max)

        // A permission result counts only for the device being asked about.
        fun resultBelongsTo(pendingName: String?, resultName: String?): Boolean =
            pendingName != null && pendingName == resultName

        fun describe(d: UsbDevice): String {
            val prod = d.productName?.takeIf { it.isNotBlank() } ?: "Realtek USB"
            return "$prod (%04x:%04x)".format(d.vendorId, d.productId)
        }
    }

    private val mainHandler = Handler(Looper.getMainLooper())
    private val usbManager = context.getSystemService(Context.USB_SERVICE) as UsbManager
    private val connections = mutableListOf<UsbDeviceConnection>()
    private var pendingPerm: ((granted: Boolean) -> Unit)? = null
    private var pendingName: String? = null
    private var registered = false

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context?, intent: Intent?) {
            when (intent?.action) {
                ACTION_USB_PERM -> {
                    val dev = if (Build.VERSION.SDK_INT >= 33) {
                        intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                    } else {
                        @Suppress("DEPRECATION")
                        intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                    }
                    val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
                    Log.i(TAG, "USB permission result: granted=$granted dev=${dev?.let { describe(it) }}")
                    if (!resultBelongsTo(pendingName, dev?.deviceName)) {
                        Log.w(TAG, "Ignoring USB permission result for ${dev?.deviceName} (pending $pendingName)")
                        return
                    }
                    val cb = pendingPerm
                    pendingPerm = null
                    pendingName = null
                    cb?.invoke(granted)
                    notifyCurrent()
                }
                UsbManager.ACTION_USB_DEVICE_ATTACHED,
                UsbManager.ACTION_USB_DEVICE_DETACHED -> {
                    Log.i(TAG, "USB broadcast ${intent.action}; ${describeAllAttached()}")
                    // A card unplugged mid-prompt may never get its answer: count it as
                    // denied, or every later Connect is refused as "already in progress".
                    if (intent.action == UsbManager.ACTION_USB_DEVICE_DETACHED) {
                        val dev = if (Build.VERSION.SDK_INT >= 33) {
                            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                        } else {
                            @Suppress("DEPRECATION")
                            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                        }
                        if (resultBelongsTo(pendingName, dev?.deviceName)) {
                            val cb = pendingPerm
                            pendingPerm = null
                            pendingName = null
                            cb?.invoke(false)
                        }
                    }
                    notifyCurrent()
                }
            }
        }
    }

    fun start() {
        if (!registered) {
            val filter = IntentFilter().apply {
                addAction(ACTION_USB_PERM)
                addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
                addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
            }
            ContextCompat.registerReceiver(context, receiver, filter, ContextCompat.RECEIVER_EXPORTED)
            registered = true
        }
        notifyCurrent()
    }

    fun stop() {
        close()
        if (registered) {
            try {
                context.unregisterReceiver(receiver)
            } catch (_: IllegalArgumentException) {
            }
            registered = false
        }
    }

    fun findDevice(): UsbDevice? = usbManager.deviceList.values.firstOrNull { isSupported(it) }

    fun describeAllAttached(): String {
        val list = usbManager.deviceList.values
        if (list.isEmpty()) return "none"
        return list.joinToString(", ") { "%04x:%04x".format(it.vendorId, it.productId) }
    }

    fun notifyCurrent() {
        val dev = findDevice()
        onStatusChanged(dev != null, dev?.let { describe(it) } ?: "")
    }

    // Asks permission for each supported card one at a time (the next dialog
    // after the previous answer), then opens the granted ones. A denied card is
    // skipped; a granted card that will not open fails the call. err is set
    // only when fds is empty. With relay, finding no card or no granted card is
    // not an error (relay-only session): fds is empty and err null; a granted
    // card that will not open still sets err.
    // A second call while a permission dialog is pending is refused with an
    // error: the first caller (Connect or the settings button) still gets its
    // answer, and the refused one reports instead of silently hanging.
    fun requestAndOpenAll(max: Int, relay: Boolean = false, callback: (fds: IntArray, err: String?) -> Unit) {
        if (pendingPerm != null) {
            callback(IntArray(0), "USB permission request already in progress — answer the prompt on Quest.")
            return
        }
        close()
        val devices = usbManager.deviceList.values.filter { isSupported(it) }
        if (devices.isEmpty()) {
            if (relay) return callback(IntArray(0), null)
            val attached = describeAllAttached()
            Log.w(TAG, "No supported USB Wi-Fi dongle found (attached: $attached)")
            notifyCurrent()
            callback(
                IntArray(0),
                if (attached == "none") {
                    "No RTL8812EU/8812AU/8812CU/8821AU card found — plug it in via USB-C and press Connect."
                } else {
                    "No supported Realtek/TP-Link Wi-Fi adapter found (USB attached: $attached)."
                }
            )
            return
        }
        val granted = mutableSetOf<String>()
        var permError: String? = null
        fun finish() {
            val plan = planCards(devices.map { it.deviceName }, granted, max)
            val fds = IntArray(plan.size)
            for ((i, name) in plan.withIndex()) {
                val dev = devices.first { it.deviceName == name }
                val fd = try {
                    openDeviceFd(dev)
                } catch (e: Exception) {
                    Log.e(TAG, "usbManager.openDevice failed for ${describe(dev)}", e)
                    null
                }
                if (fd == null) {
                    close()
                    callback(IntArray(0), "Failed to open USB device ${describe(dev)}.")
                    return
                }
                fds[i] = fd
            }
            notifyCurrent()
            callback(
                fds,
                if (fds.isEmpty() && !relay) {
                    permError ?: "USB permission denied — accept the prompt on Quest and press Connect."
                } else {
                    null
                }
            )
        }
        fun next(i: Int) {
            if (i >= devices.size || granted.size >= max) return finish()
            val dev = devices[i]
            if (usbManager.hasPermission(dev)) {
                granted.add(dev.deviceName)
                return next(i + 1)
            }
            Log.i(TAG, "Requesting Android USB permission for ${describe(dev)}")
            pendingName = dev.deviceName
            pendingPerm = { ok ->
                if (ok) granted.add(dev.deviceName) else Log.w(TAG, "USB permission denied for ${describe(dev)}")
                next(i + 1)
            }
            requestPermission(dev) { msg ->
                pendingPerm = null
                pendingName = null
                Log.e(TAG, msg)
                permError = msg
                next(i + 1)
            }
        }
        next(0)
    }

    private fun requestPermission(dev: UsbDevice, onFail: (String) -> Unit) {
        val flags = when {
            Build.VERSION.SDK_INT >= 34 ->
                PendingIntent.FLAG_MUTABLE or
                    PendingIntent.FLAG_UPDATE_CURRENT or
                    PendingIntent.FLAG_ALLOW_UNSAFE_IMPLICIT_INTENT
            Build.VERSION.SDK_INT >= 31 ->
                PendingIntent.FLAG_MUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
            else -> PendingIntent.FLAG_UPDATE_CURRENT
        }
        mainHandler.post {
            try {
                val permIntent = Intent(ACTION_USB_PERM).setPackage(context.packageName)
                val pi = PendingIntent.getBroadcast(context, 0, permIntent, flags)
                usbManager.requestPermission(dev, pi)
            } catch (e: Exception) {
                onFail("usbManager.requestPermission failed: ${e.message}")
            }
        }
    }

    private fun openDeviceFd(dev: UsbDevice): Int? {
        val conn = usbManager.openDevice(dev) ?: return null
        connections.add(conn)
        Log.i(TAG, "Opened USB fd=${conn.fileDescriptor} for ${describe(dev)}")
        return conn.fileDescriptor
    }

    fun close() {
        for (c in connections) {
            try {
                c.close()
            } catch (_: Exception) {
            }
        }
        connections.clear()
    }
}
