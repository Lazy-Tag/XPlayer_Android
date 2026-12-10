package com.lizhi.component.net.xquic.xplayer

import android.util.Log
import java.util.Locale

/** Sanitized diagnostics for the Java/JNI boundary; never pass URI or header data here. */
internal object XPlayerBridgeLog {
    const val TAG = "XPlayerBridge"

    fun debug(message: String) {
        Log.d(TAG, message)
    }

    fun info(message: String) {
        Log.i(TAG, message)
    }

    fun warn(message: String) {
        Log.w(TAG, message)
    }

    fun error(message: String) {
        Log.e(TAG, message)
    }

    /** Preserves all 64 bits, including NetworkHandle values with bit 63 set. */
    fun networkHandle(value: Long): String =
        String.format(Locale.US, "0x%016x", value)

    fun result(value: Int): String = "${resultLabel(value)}($value)"

    private fun resultLabel(value: Int): String = when (value) {
        NativeResult.OK -> "OK"
        NativeResult.EOF -> "EOF"
        NativeResult.INVALID_ARGUMENT -> "INVALID_ARGUMENT"
        NativeResult.NOT_FOUND -> "NOT_FOUND"
        NativeResult.CLOSED -> "CLOSED"
        NativeResult.IO_ERROR -> "IO_ERROR"
        NativeResult.INVALID_STATE -> "INVALID_STATE"
        NativeResult.NO_MEMORY -> "NO_MEMORY"
        NativeResult.CORE_UNAVAILABLE -> "CORE_UNAVAILABLE"
        NativeResult.CANCELLED -> "CANCELLED"
        NativeResult.ABI_MISMATCH -> "ABI_MISMATCH"
        else -> "UNKNOWN"
    }
}
