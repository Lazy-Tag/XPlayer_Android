package com.lizhi.component.net.xquic.xplayer

import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import java.io.Closeable
import java.util.concurrent.atomic.AtomicBoolean

internal class NativeEventSink(
    private val listener: XPlayerListener,
) {
    private val mainHandler = Handler(Looper.getMainLooper())
    private val enabled = AtomicBoolean(true)

    @Suppress("unused") // Called from native_xplayer_jni.c.
    fun onNativeEvent(
        rawType: Int,
        arg0: Long,
        arg1: Long,
        value: Double,
        payload: ByteArray?,
    ) {
        val payloadSize = payload?.size ?: 0
        if (!enabled.get()) {
            XPlayerBridgeLog.warn(
                "callback event type=$rawType arg0=$arg0 arg1=$arg1 " +
                    "value=$value payloadBytes=$payloadSize dropped=disabled",
            )
            return
        }
        XPlayerBridgeLog.debug(
            "callback event type=$rawType arg0=$arg0 arg1=$arg1 " +
                "value=$value payloadBytes=$payloadSize",
        )
        val event = XPlayerEvent(
            type = XPlayerEventType.fromNative(rawType),
            rawType = rawType,
            arg0 = arg0,
            arg1 = arg1,
            value = value,
            payload = payload,
        )
        mainHandler.post {
            if (enabled.get()) listener.onEvent(event)
        }
    }

    fun disable() {
        enabled.set(false)
    }
}

/**
 * One native XPlayer lifetime. Instances are single-use: stop() is idempotent,
 * but a stopped session cannot be started again.
 */
class NativeXPlayerSession(
    val config: XPlayerConfig,
    listener: XPlayerListener,
) : Closeable {
    private val eventSink = NativeEventSink(listener)
    private val stateLock = Any()
    private val closed = AtomicBoolean(false)
    private var nativeHandle: Long
    private var visitEpoch: Long = 1
    private var currentVideoIndex: Int = 0
    private var currentPositionUs: Long = 0
    private var currentSpeed: Double = 1.0

    val mediaStore: NativeMediaStore

    init {
        val parcel = config.toNativeParcel()
        XPlayerBridgeLog.info(
            "session create request mode=${config.playbackMode} " +
                "algorithm=${config.algorithmMode} sources=${config.videoSources.size}",
        )
        nativeHandle = NativeXPlayerJni.nativeCreate(
            playbackMode = parcel.playbackMode,
            algorithmMode = parcel.algorithmMode,
            seed = parcel.seed,
            reinjection = parcel.reinjection,
            enableSyntheticUserOps = parcel.enableSyntheticUserOps,
            simulationVideoCount = parcel.simulationVideoCount,
            simulationPlayCount = parcel.simulationPlayCount,
            mpdUrls = parcel.mpdUrls,
            baseUrls = parcel.baseUrls,
            headerOffsets = parcel.headerOffsets,
            headerNames = parcel.headerNames,
            headerValues = parcel.headerValues,
            switchModelDir = parcel.switchModelDir,
            cacheDir = parcel.cacheDir,
            tracePath = parcel.tracePath,
            gamoraSocketPath = parcel.gamoraSocketPath,
            gamoraModelPath = parcel.gamoraModelPath,
            callback = eventSink,
        )
        if (nativeHandle <= 0) {
            eventSink.disable()
            XPlayerBridgeLog.error(
                "session create handle=0 mode=${config.playbackMode} " +
                    "algorithm=${config.algorithmMode} " +
                    "result=${XPlayerBridgeLog.result(nativeHandle.toInt())}",
            )
            throw NativeXPlayerException(nativeHandle.toInt(), "create")
        }
        XPlayerBridgeLog.info(
            "session create handle=$nativeHandle mode=${config.playbackMode} " +
                "algorithm=${config.algorithmMode} " +
                "result=${XPlayerBridgeLog.result(NativeResult.OK)}",
        )
        mediaStore = NativeMediaStore { requireOpenHandle() }
    }

    fun start() {
        val handle = requireOpenHandle()
        val result = NativeXPlayerJni.nativeStart(handle)
        logLifecycleResult("start", handle, result)
        checkResult(result, "start")
    }

    /** Safe to call more than once. */
    fun stop() {
        val handle = synchronized(stateLock) { nativeHandle }
        if (handle != 0L) {
            val result = NativeXPlayerJni.nativeStop(handle)
            logLifecycleResult("stop", handle, result)
            checkResult(result, "stop")
        } else {
            XPlayerBridgeLog.debug("session stop handle=0 skipped=already_closed")
        }
    }

    fun updateNetwork(kind: NetworkKind, available: Boolean, networkHandle: Long) {
        val handle = requireOpenHandle()
        val result = NativeXPlayerJni.nativeUpdateNetwork(
            handle,
            kind.nativeValue,
            available,
            networkHandle,
        )
        val message =
            "network update session=$handle kind=$kind available=$available " +
                "handle=${XPlayerBridgeLog.networkHandle(networkHandle)} " +
                "result=${XPlayerBridgeLog.result(result)}"
        if (result == NativeResult.OK) XPlayerBridgeLog.info(message)
        else XPlayerBridgeLog.warn(message)
        checkResult(result, "updateNetwork")
    }

    fun submitPlaybackEvent(event: PlaybackEvent) {
        check(config.playbackMode == PlaybackMode.INTERACTIVE_PLAYER) {
            "playback events are only valid in INTERACTIVE_PLAYER mode"
        }
        val handle = requireOpenHandle()
        val result = NativeXPlayerJni.nativePlaybackEvent(
            handle,
            event.type.nativeValue,
            event.visitEpoch,
            event.videoIndex,
            event.monotonicTimeUs,
            event.mediaPositionUs,
            event.playbackSpeed,
        )
        logPlaybackResult(handle, event.type, event.visitEpoch, event.videoIndex, result)
        checkResult(result, "submitPlaybackEvent")
    }

    /** Commits navigation and returns the new visit epoch. */
    fun navigateTo(videoIndex: Int, restoredPositionMs: Long = 0): Long {
        require(videoIndex in config.videoSources.indices) { "videoIndex is out of range" }
        require(restoredPositionMs >= 0) { "restoredPositionMs must be non-negative" }
        return synchronized(stateLock) {
            check(visitEpoch < Long.MAX_VALUE) { "visit epoch exhausted" }
            val nextEpoch = visitEpoch + 1
            val positionUs = millisToMicros(restoredPositionMs)
            submitPlaybackEventLocked(
                PlaybackEventType.NAVIGATE,
                nextEpoch,
                videoIndex,
                positionUs,
                currentSpeed,
            )
            visitEpoch = nextEpoch
            currentVideoIndex = videoIndex
            currentPositionUs = positionUs
            nextEpoch
        }
    }

    fun pause(positionMs: Long = currentPositionMs()) {
        submitCurrent(PlaybackEventType.PAUSE, positionMs)
    }

    fun resume(positionMs: Long = currentPositionMs()) {
        submitCurrent(PlaybackEventType.RESUME, positionMs)
    }

    /** Commits a seek and returns its new visit epoch. */
    fun seekTo(positionMs: Long): Long {
        require(positionMs >= 0) { "positionMs must be non-negative" }
        return synchronized(stateLock) {
            check(visitEpoch < Long.MAX_VALUE) { "visit epoch exhausted" }
            val nextEpoch = visitEpoch + 1
            val positionUs = millisToMicros(positionMs)
            submitPlaybackEventLocked(
                PlaybackEventType.SEEK_TO,
                nextEpoch,
                currentVideoIndex,
                positionUs,
                currentSpeed,
            )
            visitEpoch = nextEpoch
            currentPositionUs = positionUs
            nextEpoch
        }
    }

    fun setSpeed(speed: Double, positionMs: Long = currentPositionMs()) {
        require(speed > 0.0 && speed.isFinite()) { "speed must be finite and positive" }
        synchronized(stateLock) {
            submitPlaybackEventLocked(
                PlaybackEventType.SET_SPEED,
                visitEpoch,
                currentVideoIndex,
                millisToMicros(positionMs),
                speed,
            )
            currentPositionUs = millisToMicros(positionMs)
            currentSpeed = speed
        }
    }

    fun updatePlaybackPosition(positionMs: Long) {
        submitCurrent(PlaybackEventType.POSITION, positionMs)
    }

    fun notifyFirstFrame(positionMs: Long = currentPositionMs()) {
        submitCurrent(PlaybackEventType.FIRST_FRAME, positionMs)
    }

    fun notifyBuffering(started: Boolean, positionMs: Long = currentPositionMs()) {
        submitCurrent(
            if (started) PlaybackEventType.BUFFERING_START
            else PlaybackEventType.BUFFERING_END,
            positionMs,
        )
    }

    fun notifyEnded(positionMs: Long = currentPositionMs()) {
        submitCurrent(PlaybackEventType.ENDED, positionMs)
    }

    /** App background is distinct from a user pause for QoE accounting. */
    fun setForeground(foreground: Boolean, positionMs: Long = currentPositionMs()) {
        submitCurrent(
            if (foreground) PlaybackEventType.FOREGROUND
            else PlaybackEventType.BACKGROUND,
            positionMs,
        )
    }

    fun currentVisitEpoch(): Long = synchronized(stateLock) { visitEpoch }

    fun currentVideoIndex(): Int = synchronized(stateLock) { currentVideoIndex }

    override fun close() {
        if (!closed.compareAndSet(false, true)) {
            XPlayerBridgeLog.debug("session destroy handle=0 skipped=already_closed")
            return
        }
        eventSink.disable()
        val handle = synchronized(stateLock) {
            val value = nativeHandle
            nativeHandle = 0
            value
        }
        if (handle != 0L) {
            val result = NativeXPlayerJni.nativeDestroy(handle)
            logLifecycleResult("destroy", handle, result)
            if (result != NativeResult.OK && result != NativeResult.CLOSED) {
                XPlayerBridgeLog.error(
                    "lifecycle exception operation=destroy handle=$handle " +
                        "result=${XPlayerBridgeLog.result(result)}",
                )
                throw NativeXPlayerException(result, "destroy")
            }
        } else {
            XPlayerBridgeLog.warn("session destroy handle=0 skipped=missing_handle")
        }
    }

    private fun submitCurrent(type: PlaybackEventType, positionMs: Long) {
        require(positionMs >= 0) { "positionMs must be non-negative" }
        synchronized(stateLock) {
            val positionUs = millisToMicros(positionMs)
            submitPlaybackEventLocked(
                type,
                visitEpoch,
                currentVideoIndex,
                positionUs,
                currentSpeed,
            )
            currentPositionUs = positionUs
        }
    }

    private fun submitPlaybackEventLocked(
        type: PlaybackEventType,
        epoch: Long,
        videoIndex: Int,
        positionUs: Long,
        speed: Double,
    ) {
        check(config.playbackMode == PlaybackMode.INTERACTIVE_PLAYER) {
            "playback events are only valid in INTERACTIVE_PLAYER mode"
        }
        val handle = requireOpenHandle()
        val result = NativeXPlayerJni.nativePlaybackEvent(
            handle,
            type.nativeValue,
            epoch,
            videoIndex,
            monotonicTimeUs(),
            positionUs,
            speed,
        )
        logPlaybackResult(handle, type, epoch, videoIndex, result)
        checkResult(result, type.name)
    }

    private fun currentPositionMs(): Long =
        synchronized(stateLock) { currentPositionUs / 1_000L }

    private fun requireOpenHandle(): Long = synchronized(stateLock) {
        check(!closed.get() && nativeHandle != 0L) { "NativeXPlayerSession is closed" }
        nativeHandle
    }

    private fun checkResult(result: Int, operation: String) {
        if (result != NativeResult.OK) {
            XPlayerBridgeLog.error(
                "lifecycle exception operation=$operation " +
                    "result=${XPlayerBridgeLog.result(result)}",
            )
            throw NativeXPlayerException(result, operation)
        }
    }

    private fun logLifecycleResult(operation: String, handle: Long, result: Int) {
        val message =
            "session $operation handle=$handle result=${XPlayerBridgeLog.result(result)}"
        if (result == NativeResult.OK || result == NativeResult.CLOSED) {
            XPlayerBridgeLog.info(message)
        } else {
            XPlayerBridgeLog.warn(message)
        }
    }

    private fun logPlaybackResult(
        handle: Long,
        type: PlaybackEventType,
        epoch: Long,
        videoIndex: Int,
        result: Int,
    ) {
        if (type != PlaybackEventType.NAVIGATE && type != PlaybackEventType.SEEK_TO) return
        val message =
            "playback event session=$handle type=$type video=$videoIndex epoch=$epoch " +
                "result=${XPlayerBridgeLog.result(result)}"
        if (result == NativeResult.OK) XPlayerBridgeLog.info(message)
        else XPlayerBridgeLog.warn(message)
    }

    private fun millisToMicros(milliseconds: Long): Long {
        require(milliseconds <= Long.MAX_VALUE / 1_000L) { "position is too large" }
        return milliseconds * 1_000L
    }

    private fun monotonicTimeUs(): Long = SystemClock.elapsedRealtimeNanos() / 1_000L
}
