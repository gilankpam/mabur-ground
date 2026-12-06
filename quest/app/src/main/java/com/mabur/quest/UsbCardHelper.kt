package com.mabur.quest

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbConstants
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

        private fun hasVendorInterface(d: UsbDevice): Boolean {
            for (i in 0 until d.interfaceCount) {
                if (d.getInterface(i).interfaceClass == UsbConstants.USB_CLASS_VENDOR_SPEC) {
                    return true
                }
            }
            return false
        }

        fun isSupported(d: UsbDevice): Boolean {
            if ((d.vendorId to d.productId) in SUPPORTED) return true
            return (d.vendorId == 0x0bda || d.vendorId == 0x2357) && hasVendorInterface(d)
        }

        fun describe(d: UsbDevice): String {
            val prod = d.productName?.takeIf { it.isNotBlank() } ?: "Realtek USB"
            return "$prod (%04x:%04x)".format(d.vendorId, d.productId)
        }
    }

    private val mainHandler = Handler(Looper.getMainLooper())
    private val usbManager = context.getSystemService(Context.USB_SERVICE) as UsbManager
    private var connection: UsbDeviceConnection? = null
    private var pendingCallback: ((Int?, String?) -> Unit)? = null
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
                    val cb = pendingCallback
                    pendingCallback = null
                    if (granted && dev != null) {
                        val fd = openDeviceFd(dev)
                        if (fd != null) {
                            cb?.invoke(fd, null)
                        } else {
                            cb?.invoke(null, "Failed to open USB device ${describe(dev)}.")
                        }
                    } else {
                        cb?.invoke(null, "USB permission denied — accept the prompt on Quest and press Connect.")
                    }
                    notifyCurrent()
                }
                UsbManager.ACTION_USB_DEVICE_ATTACHED,
                UsbManager.ACTION_USB_DEVICE_DETACHED -> {
                    Log.i(TAG, "USB broadcast ${intent.action}; ${describeAllAttached()}")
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

    fun requestAndOpenFd(callback: (Int?, String?) -> Unit) {
        val dev = findDevice()
        if (dev == null) {
            val attached = describeAllAttached()
            Log.w(TAG, "No supported USB Wi-Fi dongle found (attached: $attached)")
            notifyCurrent()
            val msg = if (attached == "none") {
                "No RTL8812EU/8812AU/8812CU/8821AU card found — plug it in via USB-C and press Connect."
            } else {
                "No supported Realtek/TP-Link Wi-Fi adapter found (USB attached: $attached)."
            }
            callback(null, msg)
            return
        }
        if (usbManager.hasPermission(dev)) {
            Log.i(TAG, "Opening already-permitted USB device ${describe(dev)}")
            val fd = openDeviceFd(dev)
            if (fd != null) {
                callback(fd, null)
            } else {
                Log.e(TAG, "usbManager.openDevice returned null for ${describe(dev)}")
                callback(null, "Failed to open USB device ${describe(dev)}.")
            }
            return
        }
        Log.i(TAG, "Requesting Android USB permission for ${describe(dev)}")
        pendingCallback = callback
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
                Log.e(TAG, "usbManager.requestPermission failed", e)
                val cb = pendingCallback
                pendingCallback = null
                cb?.invoke(null, "USB permission request failed: ${e.message}")
            }
        }
    }

    private fun openDeviceFd(dev: UsbDevice): Int? {
        close()
        val conn = usbManager.openDevice(dev) ?: return null
        connection = conn
        Log.i(TAG, "Opened USB fd=${conn.fileDescriptor} for ${describe(dev)}")
        return conn.fileDescriptor
    }

    fun close() {
        try {
            connection?.close()
        } catch (_: Exception) {
        }
        connection = null
    }
}
