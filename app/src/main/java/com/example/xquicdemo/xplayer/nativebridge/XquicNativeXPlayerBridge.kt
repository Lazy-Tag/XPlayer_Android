package com.example.xquicdemo.xplayer.nativebridge

import android.content.Context
import android.util.Log
import com.example.xquicdemo.xplayer.AlgorithmMode
import com.example.xquicdemo.xplayer.PlaybackMode
import com.example.xquicdemo.xplayer.XPlayerConfig
import com.example.xquicdemo.xplayer.XPlayerTypes
import com.example.xquicdemo.xplayer.diagnostics.XPlayerDiagnosticLog
import com.example.xquicdemo.xplayer.diagnostics.XPlayerLogTags
import com.lizhi.component.net.xquic.xplayer.AlgorithmMode as NativeAlgorithmMode
import com.lizhi.component.net.xquic.xplayer.NativeMediaStore
import com.lizhi.component.net.xquic.xplayer.NativeXPlayerSession
import com.lizhi.component.net.xquic.xplayer.NetworkKind as XquicNetworkKind
import com.lizhi.component.net.xquic.xplayer.PlaybackMode as NativePlaybackMode
import com.lizhi.component.net.xquic.xplayer.VideoSource as NativeVideoSource
import com.lizhi.component.net.xquic.xplayer.XPlayerConfig as NativeXPlayerConfig
import com.lizhi.component.net.xquic.xplayer.XPlayerEvent
import com.lizhi.component.net.xquic.xplayer.XPlayerEventType
import com.lizhi.component.net.xquic.xplayer.XPlayerListener
import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

internal data class DecodedVideoBandwidthAllocation(
    val version: Long,
    val ratios: List<Double>,
)

private const val MAX_PATH_BANDWIDTH_COUNT = 8

/** Strict parser for the additive per-path receive-rate telemetry array. */
internal fun decodePathBandwidths(json: JSONObject): List<NativePathBandwidth>? {
    if (!json.has("pathBandwidths")) return emptyList()
    if (json.isNull("pathBandwidths")) return null
    val array = json.optJSONArray("pathBandwidths") ?: return null
    if (array.length() > MAX_PATH_BANDWIDTH_COUNT) return null

    val seenPathIds = HashSet<Long>(array.length())
    return List(array.length()) { index ->
        val item = array.optJSONObject(index) ?: return null
        val pathId = item.opt("pathId")?.toString()?.toLongOrNull()
            ?.takeIf { it >= 0L } ?: return null
        val bandwidthBps = item.opt("bandwidthBps")?.toString()?.toLongOrNull()
            ?.takeIf { it >= 0L } ?: return null
        if (!seenPathIds.add(pathId)) return null
        NativePathBandwidth(pathId, bandwidthBps)
    }
}

/** Strict parser for the additive native allocation telemetry fields. */
internal fun decodeVideoBandwidthAllocation(
    json: JSONObject,
    videoCount: Int,
): DecodedVideoBandwidthAllocation? {
    val hasVersion = json.has("allocationVersion") &&
        !json.isNull("allocationVersion")
    val hasRatios = json.has("videoBandwidthAllocationRatios") &&
        !json.isNull("videoBandwidthAllocationRatios")
    if (hasVersion != hasRatios) return null
    if (!hasVersion) return DecodedVideoBandwidthAllocation(0L, emptyList())

    val version = json.opt("allocationVersion")
        ?.toString()
        ?.toLongOrNull()
        ?.takeIf { it >= 0L } ?: return null
    val array = json.optJSONArray("videoBandwidthAllocationRatios") ?: return null
    val ratios = List(array.length()) { index ->
        array.opt(index)?.toString()?.toDoubleOrNull() ?: return null
    }
    val validShape = if (version == 0L) {
        ratios.isEmpty()
    } else {
        ratios.size == videoCount
    }
    if (!validShape || ratios.any { !it.isFinite() || it !in 0.0..1.0 }) return null
    return DecodedVideoBandwidthAllocation(version, ratios)
}

/** Direct adapter from the app contract to the xquic module's JNI session. */
internal class XquicNativeXPlayerBridge(
    private val context: Context,
) : NativeXPlayerBridge {
    private companion object {
        const val TELEMETRY_SCHEMA_VERSION = 1
        const val MAX_TELEMETRY_CACHE_CELLS = 1_000_000L
    }

    private val closed = AtomicBoolean(false)
    private var session: NativeXPlayerSession? = null
    private var mediaAdapter: SessionMediaAccess? = null
    private var lastMetrics = "{}"

    override val mediaAccess: NativeMediaAccess?
        get() = mediaAdapter

    override fun start(config: XPlayerConfig, listener: NativePlayerListener) {
        check(!closed.get()) { "native bridge is closed" }
        check(session == null) { "native bridge is single-use" }

        val runtimeDirectory = File(context.filesDir, "xplayer").apply { mkdirs() }
        val cacheDirectory = File(context.cacheDir, "xplayer").apply { mkdirs() }
        val nativeConfig = NativeXPlayerConfig(
            playbackMode = config.playbackMode.toNative(),
            algorithmMode = config.algorithmMode.toNative(),
            videoSources = config.videoSources.map { source ->
                NativeVideoSource(
                    mpdUrl = source.mpdUrl,
                    baseUrl = source.baseUrl,
                    headers = source.headers,
                )
            },
            seed = config.randSeed.toLong(),
            reinjection = config.reinjection,
            enableSyntheticUserOps = config.enableSyntheticUserOps,
            // The reference experiment keeps a 15-video algorithm window and
            // consumes the first 10. The first ten can carry distinct sources;
            // native clones source 0 only into the unused tail when needed.
            simulationVideoCount = XPlayerTypes.VIDEO_SIZE_DEFAULT,
            simulationPlayCount = XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT,
            switchModelDir = config.switchModelsPath.ifBlank { null },
            cacheDir = cacheDirectory.absolutePath,
            tracePath = File(runtimeDirectory, "decision-trace.jsonl").absolutePath,
            gamoraSocketPath = File(runtimeDirectory, "gamora.sock").absolutePath,
            gamoraModelPath = config.gamoraModelPath.ifBlank { null },
        )

        lateinit var created: NativeXPlayerSession
        created = NativeXPlayerSession(
            nativeConfig,
            object : XPlayerListener {
                override fun onEvent(event: XPlayerEvent) {
                    forwardEvent(event, listener)
                }
            },
        )
        val access = SessionMediaAccess(created.mediaStore)
        try {
            val initialNetworks = AndroidInitialNetworkBootstrap.resolve(context)
            initialNetworks.forEach { network ->
                created.updateNetwork(
                    kind = when (network.kind) {
                        NativeNetworkKind.WIFI -> XquicNetworkKind.WIFI
                        NativeNetworkKind.CELLULAR -> XquicNetworkKind.CELLULAR
                        NativeNetworkKind.OTHER -> XquicNetworkKind.OTHER
                    },
                    available = true,
                    networkHandle = network.handle,
                )
                Log.i(
                    XPlayerLogTags.NETWORK,
                    XPlayerDiagnosticLog.event(
                        "network_bootstrap_applied",
                        "kind" to network.kind.name,
                        "handle" to XPlayerDiagnosticLog.networkHandle(network.handle),
                        "validated" to network.validated,
                        "active" to network.active,
                        "phase" to "before_native_start",
                    ),
                )
            }
            if (initialNetworks.isEmpty()) {
                Log.w(
                    XPlayerLogTags.NETWORK,
                    XPlayerDiagnosticLog.event(
                        "network_bootstrap_empty",
                        "phase" to "before_native_start",
                    ),
                )
            }
            session = created
            mediaAdapter = access
            created.start()
        } catch (error: Throwable) {
            session = null
            mediaAdapter = null
            access.close()
            created.close()
            throw error
        }
    }

    override fun stop() {
        session?.stop()
    }

    override fun updateNetwork(
        kind: NativeNetworkKind,
        available: Boolean,
        networkHandle: Long,
    ) {
        checkNotNull(session) { "native session has not started" }.updateNetwork(
            kind = when (kind) {
                NativeNetworkKind.WIFI -> XquicNetworkKind.WIFI
                NativeNetworkKind.CELLULAR -> XquicNetworkKind.CELLULAR
                NativeNetworkKind.OTHER -> XquicNetworkKind.OTHER
            },
            available = available,
            networkHandle = networkHandle,
        )
    }

    override fun submitInteractiveEvent(event: InteractiveEvent) {
        val current = checkNotNull(session) { "native session has not started" }
        when (event.type) {
            InteractiveEventType.FIRST_FRAME -> current.notifyFirstFrame(event.mediaPositionMs)
            InteractiveEventType.POSITION -> current.updatePlaybackPosition(event.mediaPositionMs)
            InteractiveEventType.BUFFERING_START -> current.notifyBuffering(true, event.mediaPositionMs)
            InteractiveEventType.BUFFERING_END -> current.notifyBuffering(false, event.mediaPositionMs)
            InteractiveEventType.PAUSE -> current.pause(event.mediaPositionMs)
            InteractiveEventType.RESUME -> current.resume(event.mediaPositionMs)
            InteractiveEventType.SEEK_TO -> check(
                current.seekTo(event.mediaPositionMs) == event.renderVisitEpoch
            ) { "app/native seek epoch diverged" }
            InteractiveEventType.SET_SPEED -> current.setSpeed(
                event.playbackSpeed.toDouble(),
                event.mediaPositionMs,
            )
            InteractiveEventType.NAVIGATE_NEXT,
            InteractiveEventType.NAVIGATE_PREVIOUS -> check(
                current.navigateTo(event.targetVideoIndex, event.mediaPositionMs) ==
                    event.renderVisitEpoch
            ) { "app/native navigation epoch diverged" }
            InteractiveEventType.ENDED -> current.notifyEnded(event.mediaPositionMs)
            InteractiveEventType.BACKGROUND -> current.setForeground(false, event.mediaPositionMs)
            InteractiveEventType.FOREGROUND -> current.setForeground(true, event.mediaPositionMs)
        }
    }

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        val access = mediaAdapter
        mediaAdapter = null
        val current = session
        session = null
        var failure: Throwable? = null
        try {
            access?.close()
        } catch (error: Throwable) {
            failure = error
        }
        try {
            current?.close()
        } catch (error: Throwable) {
            if (failure == null) failure = error else failure.addSuppressed(error)
        }
        if (failure != null) throw failure
    }

    private fun forwardEvent(event: XPlayerEvent, listener: NativePlayerListener) {
        val payload = event.payloadUtf8().orEmpty()
        when (event.type) {
            XPlayerEventType.METADATA_READY -> {
                // Publish the loader gate before Activity is allowed to create
                // Media3 in its synchronous listener callback.
                mediaAdapter?.publishMetadata(event.value, event.arg1.toInt())
                listener.onEvent(
                    NativePlayerEvent.MetadataReady(
                        videoCount = event.arg0.toInt().coerceAtLeast(0),
                        chunkCount = event.arg1.toInt().coerceAtLeast(0),
                        chunkDurationSec = event.value.coerceAtLeast(0.0),
                    )
                )
            }
            XPlayerEventType.PLAYBACK_SNAPSHOT -> {
                decodePlayback(payload)?.let(listener::onEvent)
                    ?: listener.onEvent(
                        NativePlayerEvent.State("Invalid native PLAYBACK_SNAPSHOT payload")
                    )
            }
            XPlayerEventType.DOWNLOAD_SNAPSHOT -> {
                decodeDownload(payload)?.let(listener::onEvent)
                    ?: listener.onEvent(
                        NativePlayerEvent.State("Invalid native DOWNLOAD_SNAPSHOT payload")
                    )
            }
            XPlayerEventType.DECISION -> {
                val decision = event.decisionOrNull()?.let { nativeDecision ->
                    validateNativeDecision(
                        visitEpoch = nativeDecision.visitEpoch,
                        videoIndex = nativeDecision.videoIndex,
                        chunkIndex = nativeDecision.chunkIndex,
                        representationIndex = nativeDecision.representationIndex,
                        representationId = nativeDecision.representationId,
                    )
                }
                if (decision != null) {
                    mediaAdapter?.publishDecision(
                        visitEpoch = decision.visitEpoch,
                        videoIndex = decision.videoIndex,
                        chunkIndex = decision.chunkIndex,
                        representationId = decision.representationId,
                    )
                    listener.onEvent(
                        NativePlayerEvent.Decision(
                            visitEpoch = decision.visitEpoch,
                            videoIndex = decision.videoIndex,
                            chunkIndex = decision.chunkIndex,
                            representationIndex = decision.representationIndex,
                            representationId = decision.representationId,
                        )
                    )
                } else {
                    listener.onEvent(
                        NativePlayerEvent.Error("Native DECISION event violated the fixed schema")
                    )
                }
            }
            XPlayerEventType.FINAL_METRICS -> {
                lastMetrics = payload.ifBlank { "{}" }
                listener.onEvent(NativePlayerEvent.State("Final metrics ready"))
            }
            XPlayerEventType.COMPLETED -> listener.onEvent(
                NativePlayerEvent.Completed(
                    metricsJson = payload.ifBlank { lastMetrics },
                    resultCode = event.arg0.toInt(),
                )
            )
            XPlayerEventType.ERROR -> listener.onEvent(
                NativePlayerEvent.Error(payload.ifBlank { "Native XPlayer error ${event.arg0}" })
            )
            XPlayerEventType.LOG -> listener.onEvent(
                NativePlayerEvent.State(payload.ifBlank { "Native log ${event.arg0}" })
            )
            XPlayerEventType.SEGMENT_AVAILABLE -> listener.onEvent(
                decodeSegmentAvailable(event)
                    ?: NativePlayerEvent.State("Invalid native SEGMENT_AVAILABLE event")
            )
            XPlayerEventType.UNKNOWN -> listener.onEvent(
                NativePlayerEvent.State(payload.ifBlank { "Unknown native event ${event.rawType}" })
            )
        }
    }

    private fun decodePlayback(payload: String): NativePlayerEvent.Playback? {
        val json = payload.asJsonOrNull() ?: return null
        if (json.optIntAnyOrNull("schemaVersion") != TELEMETRY_SCHEMA_VERSION) return null
        val videoIndex = json.optIntAnyOrNull("videoIndex", "video_index", "video")
            ?.takeIf { it >= 0 } ?: return null
        val visitEpoch = json.optLongAnyOrNull("visitEpoch", "visit_epoch", "epoch")
            ?.takeIf { it > 0L } ?: return null
        val playedTimeSec = json.optDoubleAnyOrNull(
            "playedTimeSec",
            "played_time",
            "played",
        )?.takeIf { it.isFinite() && it >= 0.0 } ?: return null
        val bufferedTimeSec = json.optDoubleAnyOrNull(
            "bufferedTimeSec",
            "buffered_time",
            "buffer",
        )?.takeIf { it.isFinite() && it >= 0.0 } ?: return null
        val rebufferingTimeSec = json.optDoubleAnyOrNull(
            "rebufferingTimeSec",
            "rebuffering_time",
            "rebuffer",
        )?.takeIf { it.isFinite() && it >= 0.0 } ?: return null
        val hasCurrentVideoTtff = json.has("currentVideoTtffSec") ||
            json.has("current_video_ttff_sec")
        val hasTotalTtff = json.has("totalTtffSec") || json.has("total_ttff_sec")
        if (hasCurrentVideoTtff != hasTotalTtff) return null
        val currentVideoTtffSec = if (hasCurrentVideoTtff) {
            json.optDoubleAnyOrNull("currentVideoTtffSec", "current_video_ttff_sec")
                ?.takeIf { it.isFinite() && it >= 0.0 } ?: return null
        } else {
            null
        }
        val totalTtffSec = if (hasTotalTtff) {
            json.optDoubleAnyOrNull("totalTtffSec", "total_ttff_sec")
                ?.takeIf { it.isFinite() && it >= 0.0 } ?: return null
        } else {
            null
        }
        val representationIndex = json.optIntAnyOrNull(
            "representationIndex",
            "representation_index",
            "rep",
        )?.takeIf { it >= -1 } ?: return null
        val chunkIndex = json.optIntAnyOrNull("chunkIndex", "chunk_index", "chunk")
            ?.takeIf { it >= -1 } ?: return null
        val consumedIndex = json.optIntAnyOrNull("consumedIndex", "consumed_index")
            ?.takeIf { it >= -1 } ?: return null
        val transIndex = json.optIntAnyOrNull("transIndex", "trans_index")
            ?.takeIf { it >= 0 } ?: return null
        val buffering = json.optBooleanAnyOrNull("buffering") ?: return null
        val paused = json.optBooleanAnyOrNull("paused") ?: return null
        return NativePlayerEvent.Playback(
            videoIndex = videoIndex,
            visitEpoch = visitEpoch,
            playedTimeSec = playedTimeSec,
            bufferedTimeSec = bufferedTimeSec,
            rebufferingTimeSec = rebufferingTimeSec,
            currentVideoTtffSec = currentVideoTtffSec,
            totalTtffSec = totalTtffSec,
            representationIndex = representationIndex.takeIf { it >= 0 },
            chunkIndex = chunkIndex.takeIf { it >= 0 },
            consumedIndex = consumedIndex,
            transIndex = transIndex,
            buffering = buffering,
            paused = paused,
        )
    }

    private fun decodeDownload(payload: String): NativePlayerEvent.Download? {
        val json = payload.asJsonOrNull() ?: return null
        if (json.optIntAnyOrNull("schemaVersion") != TELEMETRY_SCHEMA_VERSION) return null
        val snapshotSequence = json.optLongAnyOrNull(
            "snapshotSequence",
            "snapshot_sequence",
        )?.takeIf { it > 0L } ?: return null
        val videoCount = json.optIntAnyOrNull("videoCount", "video_count")
            ?.takeIf { it > 0 } ?: return null
        val chunkCount = json.optIntAnyOrNull("chunkCount", "chunk_count")
            ?.takeIf { it > 0 } ?: return null
        val expectedCells = videoCount.toLong() * chunkCount.toLong()
        if (expectedCells !in 1..MAX_TELEMETRY_CACHE_CELLS) return null
        val currentVideoIndex = json.optIntAnyOrNull(
            "currentVideoIndex",
            "current_video_index",
        )?.takeIf { it in 0 until videoCount } ?: return null
        val inflight = json.optIntAnyOrNull("inflight")
            ?.takeIf { it >= 0 } ?: return null
        val queueSize = json.optIntAnyOrNull("queueSize", "queue_size")
            ?.takeIf { it >= 0 } ?: return null
        val receivedBytes = json.optLongAnyOrNull(
            "receivedBytes",
            "received_bytes",
            "recv",
        )?.takeIf { it >= 0L } ?: return null
        val transportReceivedBytes = json.optLongAnyOrNull(
            "transportReceivedBytes",
            "transport_received_bytes",
        )?.takeIf { it >= 0L } ?: return null
        val estimatedBandwidthBps = json.optLongAnyOrNull(
            "estimatedBandwidthBps",
            "estimated_bandwidth_bps",
        )?.takeIf { it >= 0L } ?: return null
        val consumedBytes = json.optLongAnyOrNull(
            "consumedBytes",
            "consumed_bytes",
            "consume",
        )?.takeIf { it >= 0L } ?: return null
        val qoe = json.optDoubleAnyOrNull("qoe")?.takeIf(Double::isFinite) ?: return null
        val qoeValid = json.optBooleanAnyOrNull("qoeValid", "qoe_valid") ?: return null
        val wasteRate = json.optDoubleAnyOrNull("wasteRate", "waste_rate")
            ?.takeIf { it.isFinite() && it in 0.0..1.0 } ?: return null
        val wasteRateValid = json.optBooleanAnyOrNull(
            "wasteRateValid",
            "waste_rate_valid",
        ) ?: return null
        val cacheSequence = json.optLongAnyOrNull("cacheSequence", "cache_sequence")
            ?.takeIf { it >= 0L } ?: return null
        val activeVideoRaw = json.optIntAnyOrNull(
            "activeVideoIndex",
            "active_video_index",
        )?.takeIf { it >= -1 } ?: return null
        val activeChunkRaw = json.optIntAnyOrNull(
            "activeChunkIndex",
            "active_chunk_index",
        )?.takeIf { it >= -1 } ?: return null
        val activeRepresentationRaw = json.optIntAnyOrNull(
            "activeRepresentationIndex",
            "active_representation_index",
        )?.takeIf { it >= -1 } ?: return null
        val activeAbsent = activeVideoRaw == -1 && activeChunkRaw == -1 &&
            activeRepresentationRaw == -1
        val activePresent = activeVideoRaw in 0 until videoCount &&
            activeChunkRaw in 0 until chunkCount && activeRepresentationRaw >= 0
        if (!activeAbsent && !activePresent) return null

        // Missing fields are accepted for compatibility with an older bundled
        // provider; a partial or malformed new snapshot is rejected.
        val allocation = decodeVideoBandwidthAllocation(json, videoCount) ?: return null
        val pathBandwidths = decodePathBandwidths(json) ?: return null

        val hasStates = json.has("chunkStates") && !json.isNull("chunkStates")
        val hasRepresentations = json.has("chunkRepresentations") &&
            !json.isNull("chunkRepresentations")
        if (hasStates != hasRepresentations) return null
        val cacheSnapshot = if (hasStates) {
            decodeCacheSnapshot(
                json = json,
                sequence = cacheSequence,
                videoCount = videoCount,
                chunkCount = chunkCount,
                currentVideoIndex = currentVideoIndex,
            ) ?: return null
        } else {
            null
        }
        return NativePlayerEvent.Download(
            snapshotSequence = snapshotSequence,
            videoCount = videoCount,
            chunkCount = chunkCount,
            currentVideoIndex = currentVideoIndex,
            inflight = inflight,
            queueSize = queueSize,
            receivedBytes = receivedBytes,
            transportReceivedBytes = transportReceivedBytes,
            estimatedBandwidthBps = estimatedBandwidthBps,
            consumedBytes = consumedBytes,
            qoe = qoe,
            qoeValid = qoeValid,
            wasteRate = wasteRate,
            wasteRateValid = wasteRateValid,
            activeVideoIndex = activeVideoRaw.takeIf { it >= 0 },
            activeChunkIndex = activeChunkRaw.takeIf { it >= 0 },
            activeRepresentationIndex = activeRepresentationRaw.takeIf { it >= 0 },
            cacheSequence = cacheSequence,
            cacheSnapshot = cacheSnapshot,
            bandwidthAllocationVersion = allocation.version,
            videoBandwidthAllocationRatios = allocation.ratios,
            pathBandwidths = pathBandwidths,
        )
    }

    private fun decodeCacheSnapshot(
        json: JSONObject,
        sequence: Long,
        videoCount: Int,
        chunkCount: Int,
        currentVideoIndex: Int,
    ): NativeCacheSnapshot? {
        val states = json.optIntArrayOrNull("chunkStates", "chunk_states") ?: return null
        val representations = json.optIntArrayOrNull(
            "chunkRepresentations",
            "chunk_representations",
        ) ?: return null
        if (videoCount <= 0 || chunkCount <= 0) return null
        val expectedSize = videoCount.toLong() * chunkCount.toLong()
        if (expectedSize !in 1..MAX_TELEMETRY_CACHE_CELLS ||
            states.size != expectedSize.toInt() ||
            representations.size != expectedSize.toInt()
        ) return null
        if (states.any { it !in 0..5 } || representations.any { it < -1 }) return null
        return NativeCacheSnapshot(
            sequence = sequence,
            videoCount = videoCount,
            chunkCount = chunkCount,
            currentVideoIndex = currentVideoIndex,
            chunkStates = states,
            chunkRepresentations = representations,
        )
    }

    private fun decodeSegmentAvailable(event: XPlayerEvent): NativePlayerEvent.SegmentAvailable? {
        val visitEpoch = event.arg0.takeIf { it > 0L } ?: return null
        val videoIndex = (event.arg1 ushr 32).toInt()
        val chunkIndex = event.arg1.toInt()
        val representationIndex = event.value.takeIf { it.isFinite() }?.toInt() ?: return null
        if (videoIndex < 0 || chunkIndex < 0 || representationIndex < 0) return null
        return NativePlayerEvent.SegmentAvailable(
            visitEpoch = visitEpoch,
            videoIndex = videoIndex,
            chunkIndex = chunkIndex,
            representationIndex = representationIndex,
        )
    }

    private fun PlaybackMode.toNative(): NativePlaybackMode = when (this) {
        PlaybackMode.SEEDED_SIMULATION -> NativePlaybackMode.SEEDED_SIMULATION
        PlaybackMode.INTERACTIVE_PLAYER -> NativePlaybackMode.INTERACTIVE_PLAYER
    }

    private fun AlgorithmMode.toNative(): NativeAlgorithmMode = when (this) {
        AlgorithmMode.DASHLET -> NativeAlgorithmMode.DASHLET
        AlgorithmMode.DELOAD -> NativeAlgorithmMode.DELOAD
        AlgorithmMode.GAMORA -> NativeAlgorithmMode.GAMORA
        AlgorithmMode.AMPHI -> NativeAlgorithmMode.AMPHI
    }

    private class SessionMediaAccess(
        private val store: NativeMediaStore,
    ) : NativeMediaAccess {
        private val closed = AtomicBoolean(false)
        private val nextHandle = AtomicLong(1L)
        private val readers = ConcurrentHashMap<Long, NativeMediaStore.Reader>()
        private val decisionGate = NativeDecisionGate()

        override fun open(request: NativeMediaRequest): NativeMediaOpenResult {
            check(!closed.get()) { "native media access is closed" }
            val result = store.open(
                videoIndex = request.videoIndex,
                visitEpoch = request.renderVisitEpoch,
                uri = request.uri,
                position = request.position,
                length = request.length,
            )
            val handle = nextHandle.getAndIncrement()
            readers[handle] = result.reader
            // close() may have won the race while NativeMediaStore.open() was
            // blocked. Re-check after publication so a reader can never be
            // inserted after close() has drained the map.
            if (closed.get()) {
                readers.remove(handle)?.close()
                throw IllegalStateException("native media access is closed")
            }
            return NativeMediaOpenResult(handle, result.resolvedLength)
        }

        @Throws(IOException::class)
        override fun read(handle: Long, target: ByteArray, offset: Int, length: Int): Int =
            readers[handle]?.read(target, offset, length)
                ?: throw IOException("native media reader $handle is closed")

        override fun close(handle: Long) {
            readers.remove(handle)?.close()
        }

        override fun selectedRepresentation(
            videoIndex: Int,
            renderVisitEpoch: Long,
            nextLoadPositionUs: Long,
        ): NativeRepresentationDecision {
            return decisionGate.query(
                videoIndex = videoIndex,
                visitEpoch = renderVisitEpoch,
                nextLoadPositionUs = nextLoadPositionUs,
            )
        }

        @Throws(InterruptedException::class)
        override fun waitForSelectedRepresentation(
            videoIndex: Int,
            renderVisitEpoch: Long,
            nextLoadPositionUs: Long,
        ): NativeRepresentationDecision = decisionGate.await(
            videoIndex = videoIndex,
            visitEpoch = renderVisitEpoch,
            nextLoadPositionUs = nextLoadPositionUs,
        )

        override fun playableDurationUs(): Long? = decisionGate.playableDurationUs()

        fun publishDecision(
            visitEpoch: Long,
            videoIndex: Int,
            chunkIndex: Int,
            representationId: String,
        ) {
            if (visitEpoch > 0L && videoIndex >= 0 && chunkIndex >= 0 && representationId.isNotBlank()) {
                decisionGate.publish(
                    NativeDecision(visitEpoch, videoIndex, chunkIndex, representationId)
                )
            }
        }

        fun publishMetadata(durationSec: Double, chunkCount: Int) {
            decisionGate.publishMetadata(durationSec, chunkCount)
        }

        override fun close() {
            if (!closed.compareAndSet(false, true)) return
            val failures = mutableListOf<Throwable>()
            decisionGate.close()
            // Remove-before-close gives each reader exactly one owner when a
            // DataSource close races the session-wide close. Any open() that
            // has not published yet observes closed in its post-insert check.
            while (true) {
                val entry = readers.entries.firstOrNull() ?: break
                if (!readers.remove(entry.key, entry.value)) continue
                try {
                    entry.value.close()
                } catch (error: Throwable) {
                    failures += error
                }
            }
            if (failures.isNotEmpty()) {
                val first = failures.first()
                failures.drop(1).forEach(first::addSuppressed)
                throw first
            }
        }
    }

    private fun String.asJsonOrNull(): JSONObject? = try {
        takeIf { it.startsWith('{') }?.let(::JSONObject)
    } catch (_: Throwable) {
        null
    }

    private fun JSONObject.optIntAnyOrNull(vararg names: String): Int? =
        names.firstNotNullOfOrNull { name ->
            if (!has(name) || isNull(name)) null else opt(name)?.toString()?.toIntOrNull()
        }

    private fun JSONObject.optLongAnyOrNull(vararg names: String): Long? =
        names.firstNotNullOfOrNull { name ->
            if (!has(name) || isNull(name)) null else opt(name)?.toString()?.toLongOrNull()
        }

    private fun JSONObject.optDoubleAnyOrNull(vararg names: String): Double? =
        names.firstNotNullOfOrNull { name ->
            if (!has(name) || isNull(name)) null else opt(name)?.toString()?.toDoubleOrNull()
        }

    private fun JSONObject.optBooleanAnyOrNull(vararg names: String): Boolean? =
        names.firstNotNullOfOrNull { name ->
            if (!has(name) || isNull(name)) return@firstNotNullOfOrNull null
            when (val raw = opt(name)) {
                is Boolean -> raw
                is Number -> raw.toInt() != 0
                else -> raw?.toString()?.lowercase()?.let { value ->
                    when (value) {
                        "true", "1" -> true
                        "false", "0" -> false
                        else -> null
                    }
                }
            }
        }

    private fun JSONObject.optIntArrayOrNull(vararg names: String): IntArray? {
        val array = names.firstNotNullOfOrNull { name ->
            if (!has(name) || isNull(name)) null else optJSONArray(name)
        } ?: return null
        return IntArray(array.length()) { index ->
            val raw = array.opt(index)
            raw?.toString()?.toIntOrNull() ?: return null
        }
    }

}
