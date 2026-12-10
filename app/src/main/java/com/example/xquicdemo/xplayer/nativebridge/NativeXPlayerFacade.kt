package com.example.xquicdemo.xplayer.nativebridge

import android.content.Context
import android.os.SystemClock
import com.example.xquicdemo.xplayer.AlgorithmMode
import com.example.xquicdemo.xplayer.PlaybackMode
import com.example.xquicdemo.xplayer.VideoSource
import com.example.xquicdemo.xplayer.XPlayerConfig
import java.io.Closeable
import java.io.IOException
import java.util.concurrent.atomic.AtomicBoolean

/** A transport-neutral request made by Media3 to the native segment store. */
data class NativeMediaRequest(
    val videoIndex: Int,
    val renderVisitEpoch: Long,
    val uri: String,
    val position: Long,
    val length: Long,
    val key: String?,
    val flags: Int,
    val requestHeaders: Map<String, String>,
)

/** Result of opening a native MPD, initialization range, or media range. */
data class NativeMediaOpenResult(
    val handle: Long,
    val resolvedLength: Long,
) {
    init {
        require(handle != 0L) { "native media handle must not be zero" }
        require(resolvedLength >= -1L) { "resolvedLength must be -1 or non-negative" }
    }
}

/**
 * Blocking reader over xquic-owned bytes.
 *
 * [read] returns a positive byte count, `0` only when interrupted by a state
 * transition, or `-1` after the selected range reaches FIN. Implementations
 * must wake blocked readers when the owning session navigates, seeks, stops,
 * or [close] is called.
 */
interface NativeMediaAccess : Closeable {
    @Throws(IOException::class)
    fun open(request: NativeMediaRequest): NativeMediaOpenResult

    @Throws(IOException::class)
    fun read(handle: Long, target: ByteArray, offset: Int, length: Int): Int

    fun close(handle: Long)

    /**
     * Returns the exact native ABR decision for the next DASH chunk without
     * waiting. This is called on Media3's internal playback thread.
     */
    fun selectedRepresentation(
        videoIndex: Int,
        renderVisitEpoch: Long,
        nextLoadPositionUs: Long,
    ): NativeRepresentationDecision

    /**
     * Waits for the same exact decision on a Media3 Loader thread. The caller
     * must remain interruptible so Loader cancellation can terminate it.
     */
    @Throws(InterruptedException::class)
    fun waitForSelectedRepresentation(
        videoIndex: Int,
        renderVisitEpoch: Long,
        nextLoadPositionUs: Long,
    ): NativeRepresentationDecision

    /** Native metadata duration, which may be shorter than a malformed MPD timeline. */
    fun playableDurationUs(): Long?
}

enum class InteractiveEventType {
    FIRST_FRAME,
    POSITION,
    BUFFERING_START,
    BUFFERING_END,
    PAUSE,
    RESUME,
    SEEK_TO,
    SET_SPEED,
    NAVIGATE_NEXT,
    NAVIGATE_PREVIOUS,
    ENDED,
    BACKGROUND,
    FOREGROUND,
}

enum class NativeNetworkKind {
    WIFI,
    CELLULAR,
    OTHER,
}

data class InteractiveEvent(
    val type: InteractiveEventType,
    val renderVisitEpoch: Long,
    val videoIndex: Int,
    val monotonicTimestampMs: Long = SystemClock.elapsedRealtime(),
    val mediaPositionMs: Long = 0L,
    val playbackSpeed: Float = 1f,
    val targetVideoIndex: Int = videoIndex,
)

sealed class NativePlayerEvent {
    data class MetadataReady(
        val videoCount: Int,
        val chunkCount: Int,
        val chunkDurationSec: Double,
    ) : NativePlayerEvent()

    data class Playback(
        val videoIndex: Int,
        val visitEpoch: Long?,
        val playedTimeSec: Double,
        val bufferedTimeSec: Double,
        val rebufferingTimeSec: Double,
        /** Exact TTFF accumulated for this logical video; null for an older provider. */
        val currentVideoTtffSec: Double? = null,
        /** Exact run-cumulative TTFF; the final report divides it by video count. */
        val totalTtffSec: Double? = null,
        val representationIndex: Int?,
        val chunkIndex: Int?,
        val consumedIndex: Int?,
        val transIndex: Int?,
        val buffering: Boolean?,
        val paused: Boolean?,
    ) : NativePlayerEvent()

    data class Download(
        /** Orders complete download snapshots emitted by native worker threads. */
        val snapshotSequence: Long,
        val videoCount: Int,
        val chunkCount: Int,
        val currentVideoIndex: Int,
        val inflight: Int,
        val queueSize: Int,
        val receivedBytes: Long,
        val transportReceivedBytes: Long?,
        /** XPlayer ABR/SMDP estimator's aggregate bandwidth, in bits per second. */
        val estimatedBandwidthBps: Long,
        val consumedBytes: Long,
        val qoe: Double,
        val qoeValid: Boolean,
        val wasteRate: Double,
        val wasteRateValid: Boolean,
        val activeVideoIndex: Int?,
        val activeChunkIndex: Int?,
        val activeRepresentationIndex: Int?,
        val cacheSequence: Long,
        /** Present only when [cacheSequence] publishes a new full cache grid. */
        val cacheSnapshot: NativeCacheSnapshot?,
        /** Version sent with the same allocation in the connection QoE state. */
        val bandwidthAllocationVersion: Long = 0L,
        /** One ratio per video stream; empty until the first allocation result. */
        val videoBandwidthAllocationRatios: List<Double> = emptyList(),
        /** Measured application-byte receive rate for each active QUIC path. */
        val pathBandwidths: List<NativePathBandwidth> = emptyList(),
    ) : NativePlayerEvent()

    data class Decision(
        val visitEpoch: Long,
        val videoIndex: Int,
        val chunkIndex: Int,
        val representationIndex: Int,
        val representationId: String,
    ) : NativePlayerEvent()

    /** Exact successful media-transfer completion reported by SegmentStore. */
    data class SegmentAvailable(
        val visitEpoch: Long,
        val videoIndex: Int,
        val chunkIndex: Int,
        val representationIndex: Int,
    ) : NativePlayerEvent()

    data class State(val description: String) : NativePlayerEvent()
    data class Completed(
        val metricsJson: String,
        /** Native bridge result: zero is a natural successful completion. */
        val resultCode: Int,
    ) : NativePlayerEvent()
    data class Error(val message: String, val cause: Throwable? = null) : NativePlayerEvent()
}

data class NativePathBandwidth(
    val pathId: Long,
    val bandwidthBps: Long,
)

/**
 * Version-1 native cache grid. Both arrays are row-major and contain exactly
 * [videoCount] * [chunkCount] entries. A missing snapshot on a subsequent
 * [NativePlayerEvent.Download] means "retain the previous arrays", not empty.
 */
data class NativeCacheSnapshot(
    val sequence: Long,
    val videoCount: Int,
    val chunkCount: Int,
    val currentVideoIndex: Int,
    val chunkStates: IntArray,
    val chunkRepresentations: IntArray,
)

fun interface NativePlayerListener {
    fun onEvent(event: NativePlayerEvent)
}

/** Stable app-side contract implemented by the JNI adapter in the xquic module. */
interface NativeXPlayerBridge : Closeable {
    val mediaAccess: NativeMediaAccess?

    fun start(config: XPlayerConfig, listener: NativePlayerListener)

    fun stop()

    fun updateNetwork(kind: NativeNetworkKind, available: Boolean, networkHandle: Long)

    fun submitInteractiveEvent(event: InteractiveEvent)
}

fun interface NativeXPlayerBridgeFactory {
    fun create(context: Context): NativeXPlayerBridge
}

/**
 * Registration seam between the application UI and the xquic/JNI module.
 *
 * It intentionally contains no HTTP or legacy Kotlin player fallback. A
 * missing native provider fails visibly instead of allowing Media3 to make an
 * independent network request and invalidate the experiment.
 */
object NativeXPlayerBridgeRegistry {
    @Volatile
    var factory: NativeXPlayerBridgeFactory? = null

    fun create(context: Context): NativeXPlayerBridge =
        factory?.create(context.applicationContext)
            ?: XquicNativeXPlayerBridge(context.applicationContext)
}

/**
 * Owns one native session and serializes the renderer visit epoch used to
 * discard late callbacks after a swipe or seek.
 */
class NativeXPlayerFacade(
    context: Context,
    private val bridge: NativeXPlayerBridge = NativeXPlayerBridgeRegistry.create(context),
) : Closeable {
    private val started = AtomicBoolean(false)
    private val closed = AtomicBoolean(false)
    private val visitState = InteractiveVisitState()

    @Volatile
    private var config: XPlayerConfig? = null

    @Volatile
    private var currentPlaybackSpeed: Float = 1f

    val currentVideoIndex: Int
        get() = visitState.snapshot().videoIndex

    val mediaAccess: NativeMediaAccess?
        get() = bridge.mediaAccess

    val currentRenderVisitEpoch: Long
        get() = visitState.snapshot().renderVisitEpoch

    fun start(config: XPlayerConfig, listener: NativePlayerListener) {
        check(!closed.get()) { "NativeXPlayerFacade is closed" }
        check(started.compareAndSet(false, true)) { "XPlayer session is already started" }
        this.config = config
        bridge.start(config, listener)
    }

    fun navigateTo(targetVideoIndex: Int, positionMs: Long): Long {
        val cfg = requireConfig()
        require(cfg.playbackMode == PlaybackMode.INTERACTIVE_PLAYER) {
            "navigateTo is available only in interactive mode"
        }
        require(targetVideoIndex in cfg.videoSources.indices) { "video index out of range" }
        require(positionMs >= 0L) { "position must not be negative" }
        return visitState.navigate(targetVideoIndex) { transition ->
            bridge.submitInteractiveEvent(
                InteractiveEvent(
                    type = if (transition.targetVideoIndex < transition.fromVideoIndex) {
                        InteractiveEventType.NAVIGATE_PREVIOUS
                    } else {
                        InteractiveEventType.NAVIGATE_NEXT
                    },
                    renderVisitEpoch = transition.nextVisitEpoch,
                    videoIndex = transition.fromVideoIndex,
                    mediaPositionMs = positionMs,
                    playbackSpeed = currentPlaybackSpeed,
                    targetVideoIndex = transition.targetVideoIndex,
                )
            )
        }
    }

    fun pause(positionMs: Long) = submit(InteractiveEventType.PAUSE, positionMs)
    fun resume(positionMs: Long) = submit(InteractiveEventType.RESUME, positionMs)
    fun seekTo(positionMs: Long): Long {
        val cfg = requireConfig()
        require(cfg.playbackMode == PlaybackMode.INTERACTIVE_PLAYER) {
            "seekTo is available only in interactive mode"
        }
        require(positionMs >= 0L) { "position must not be negative" }
        return visitState.seek { transition ->
            bridge.submitInteractiveEvent(
                InteractiveEvent(
                    type = InteractiveEventType.SEEK_TO,
                    renderVisitEpoch = transition.nextVisitEpoch,
                    videoIndex = transition.videoIndex,
                    mediaPositionMs = positionMs,
                    playbackSpeed = currentPlaybackSpeed,
                )
            )
        }
    }

    fun setPlaybackSpeed(speed: Float, positionMs: Long) {
        require(speed > 0f) { "playback speed must be positive" }
        currentPlaybackSpeed = speed
        submit(InteractiveEventType.SET_SPEED, positionMs, speed)
    }

    fun reportRendererEvent(type: InteractiveEventType, positionMs: Long) = submit(type, positionMs)

    fun reportPosition(positionMs: Long) = submit(InteractiveEventType.POSITION, positionMs)

    fun updateNetwork(kind: NativeNetworkKind, available: Boolean, networkHandle: Long) {
        if (!started.get() || closed.get()) return
        require(!available || networkHandle != 0L) {
            "an available Android network must have a non-zero NetworkHandle"
        }
        bridge.updateNetwork(kind, available, if (available) networkHandle else 0L)
    }

    fun setForeground(foreground: Boolean, positionMs: Long) = submit(
        if (foreground) InteractiveEventType.FOREGROUND else InteractiveEventType.BACKGROUND,
        positionMs,
    )

    fun stop() {
        if (started.compareAndSet(true, false)) {
            bridge.stop()
        }
    }

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        stop()
        bridge.mediaAccess?.close()
        bridge.close()
        config = null
    }

    private fun submit(
        type: InteractiveEventType,
        positionMs: Long,
        speed: Float = currentPlaybackSpeed,
    ) {
        val cfg = requireConfig()
        if (cfg.playbackMode != PlaybackMode.INTERACTIVE_PLAYER) return
        val identity = visitState.snapshot()
        bridge.submitInteractiveEvent(
            InteractiveEvent(
                type = type,
                renderVisitEpoch = identity.renderVisitEpoch,
                videoIndex = identity.videoIndex,
                mediaPositionMs = positionMs.coerceAtLeast(0L),
                playbackSpeed = speed,
            )
        )
    }

    private fun requireConfig(): XPlayerConfig =
        checkNotNull(config) { "XPlayer session has not started" }
}

/** Convenience values used by bridge implementations that flatten config for C. */
data class NativeSessionDescriptor(
    val playbackMode: PlaybackMode,
    val algorithmMode: AlgorithmMode,
    val videoSources: List<VideoSource>,
    val seed: Int,
    val reinjection: Int,
)
