package com.lizhi.component.net.xquic.xplayer

import java.io.Closeable
import java.io.IOException
import java.util.concurrent.atomic.AtomicBoolean

class NativeMediaException(
    val resultCode: Int,
    operation: String,
) : IOException("$operation failed with native result $resultCode")

class NativeMediaStore internal constructor(
    private val sessionHandle: () -> Long,
) {
    data class OpenResult(
        val reader: Reader,
        /** -1 when the writer has not published its final size yet. */
        val resolvedLength: Long,
    )

    fun open(
        videoIndex: Int,
        visitEpoch: Long,
        uri: String,
        position: Long,
        length: Long = -1,
    ): OpenResult {
        require(videoIndex >= 0) { "videoIndex must be non-negative" }
        require(visitEpoch >= 0) { "visitEpoch must be non-negative" }
        require(uri.isNotBlank()) { "uri must not be blank" }
        require(position >= 0) { "position must be non-negative" }
        require(length >= -1) { "length must be -1 or non-negative" }
        val ownerHandle = sessionHandle()
        val result = NativeXPlayerJni.nativeStoreOpen(
            ownerHandle,
            videoIndex,
            visitEpoch,
            uri,
            position,
            length,
        )
        if (result.size != 3) {
            XPlayerBridgeLog.error(
                "store open session=$ownerHandle video=$videoIndex epoch=$visitEpoch " +
                    "position=$position length=$length result=malformed_native_result",
            )
            error("nativeStoreOpen returned a malformed result")
        }
        val resultCode = result[2].toInt()
        if (resultCode != NativeResult.OK) {
            XPlayerBridgeLog.warn(
                "store open session=$ownerHandle video=$videoIndex epoch=$visitEpoch " +
                    "position=$position length=$length reader=0 resolved=${result[1]} " +
                    "result=${XPlayerBridgeLog.result(resultCode)}",
            )
            throw NativeMediaException(resultCode, "open")
        }
        if (result[0] <= 0) {
            XPlayerBridgeLog.error(
                "store open session=$ownerHandle video=$videoIndex epoch=$visitEpoch " +
                    "position=$position length=$length reader=${result[0]} " +
                    "resolved=${result[1]} result=invalid_reader_handle",
            )
            throw NativeMediaException(NativeResult.IO_ERROR, "open")
        }
        XPlayerBridgeLog.info(
            "store open session=$ownerHandle video=$videoIndex epoch=$visitEpoch " +
                "position=$position length=$length reader=${result[0]} " +
                "resolved=${result[1]} result=${XPlayerBridgeLog.result(resultCode)}",
        )
        return OpenResult(
            Reader(ownerHandle, videoIndex, visitEpoch, result[0]),
            result[1],
        )
    }

    class Reader internal constructor(
        private val ownerSessionHandle: Long,
        private val videoIndex: Int,
        private val visitEpoch: Long,
        private var nativeHandle: Long,
    ) : Closeable {
        private val closed = AtomicBoolean(false)
        private val terminalLogged = AtomicBoolean(false)
        private val stateLock = Any()

        /** Returns a positive byte count or -1 at end of input. */
        fun read(destination: ByteArray, offset: Int, length: Int): Int {
            require(offset >= 0 && length >= 0 && offset <= destination.size - length) {
                "invalid destination range"
            }
            if (length == 0) return 0
            val handle = synchronized(stateLock) {
                if (closed.get() || nativeHandle == 0L) {
                    XPlayerBridgeLog.error(
                        "store read session=$ownerSessionHandle video=$videoIndex " +
                            "epoch=$visitEpoch reader=$nativeHandle " +
                            "result=lifecycle_closed_reader",
                    )
                    error("reader is closed")
                }
                nativeHandle
            }
            val result = NativeXPlayerJni.nativeStoreRead(
                handle,
                destination,
                offset,
                length,
            )
            return when {
                result > 0 -> result
                result == NativeResult.EOF -> {
                    logTerminal(handle, result)
                    -1
                }
                else -> {
                    logTerminal(handle, result)
                    throw NativeMediaException(result, "read")
                }
            }
        }

        override fun close() {
            if (!closed.compareAndSet(false, true)) {
                XPlayerBridgeLog.debug(
                    "store close session=$ownerSessionHandle reader=0 skipped=already_closed",
                )
                return
            }
            val handle = synchronized(stateLock) {
                val value = nativeHandle
                nativeHandle = 0
                value
            }
            val result = NativeXPlayerJni.nativeStoreClose(handle)
            val message =
                "store close session=$ownerSessionHandle reader=$handle " +
                    "result=${XPlayerBridgeLog.result(result)}"
            if (result == NativeResult.OK || result == NativeResult.NOT_FOUND) {
                XPlayerBridgeLog.info(message)
            } else {
                XPlayerBridgeLog.warn(message)
            }
            if (result != NativeResult.OK && result != NativeResult.NOT_FOUND) {
                throw NativeMediaException(result, "close")
            }
        }

        private fun logTerminal(handle: Long, result: Int) {
            if (!terminalLogged.compareAndSet(false, true)) return
            val message =
                "store read session=$ownerSessionHandle video=$videoIndex epoch=$visitEpoch " +
                    "reader=$handle result=${XPlayerBridgeLog.result(result)}"
            when (result) {
                NativeResult.EOF -> XPlayerBridgeLog.debug(message)
                NativeResult.CANCELLED, NativeResult.CLOSED -> XPlayerBridgeLog.info(message)
                else -> XPlayerBridgeLog.error(message)
            }
        }
    }
}
