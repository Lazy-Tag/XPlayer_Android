package com.example.xquicdemo.xplayer.ui

import com.example.xquicdemo.xplayer.nativebridge.NativeCacheSnapshot
import com.example.xquicdemo.xplayer.nativebridge.NativePlayerEvent
import java.util.Locale
import kotlin.math.floor

/** Immutable metadata used by both the seeded and interactive telemetry views. */
data class XPlayerTelemetryMetadata(
    val videoCount: Int,
    val chunkCount: Int,
    val chunkDurationSec: Double,
)

/**
 * Row-major cache grid ready for rendering. Arrays are copied at every public
 * boundary so a native callback cannot mutate a frame that is being drawn.
 */
data class XPlayerTelemetryCache(
    val sequence: Long,
    val authoritative: Boolean,
    val videoCount: Int,
    val chunkCount: Int,
    val currentVideoIndex: Int,
    val states: IntArray,
    val representationIndices: IntArray,
) {
    /** Current video followed by at most [maxRows] - 1 future videos. */
    fun visibleVideoRange(maxRows: Int = 3): IntRange {
        if (maxRows <= 0 || videoCount <= 0 || currentVideoIndex !in 0 until videoCount) {
            return 0 until 0
        }
        return currentVideoIndex until minOf(videoCount, currentVideoIndex + maxRows)
    }
}

data class XPlayerResolvedChunk(
    val index: Int,
    val derivedFromPosition: Boolean,
)

data class XPlayerTelemetryState(
    val metadata: XPlayerTelemetryMetadata? = null,
    val playback: NativePlayerEvent.Playback? = null,
    val download: NativePlayerEvent.Download? = null,
    val cache: XPlayerTelemetryCache? = null,
    val lastDecision: NativePlayerEvent.Decision? = null,
    val lastSegment: NativePlayerEvent.SegmentAvailable? = null,
    val nativeState: String? = null,
    val completedMetrics: String? = null,
) {
    /**
     * New schema versions carry chunkIndex exactly. The fallback is explicitly
     * marked approximate and is derived only from native playback position and
     * the fixed MPD chunk duration.
     */
    fun resolvedPlaybackChunk(): XPlayerResolvedChunk? {
        playback?.chunkIndex?.takeIf { it >= 0 }?.let {
            return XPlayerResolvedChunk(it, derivedFromPosition = false)
        }
        val meta = metadata ?: return null
        val played = playback?.playedTimeSec ?: return null
        if (meta.chunkDurationSec <= 0.0 || !played.isFinite() || played < 0.0 ||
            meta.chunkCount <= 0
        ) return null
        return XPlayerResolvedChunk(
            index = floor(played / meta.chunkDurationSec).toInt()
                .coerceIn(0, meta.chunkCount - 1),
            derivedFromPosition = true,
        )
    }
}

/** App-side cache states; native v1 states are converted by [mapNativeCache]. */
object XPlayerTelemetryCacheState {
    const val EMPTY = XPlayerUiCallback.CacheState.EMPTY
    const val QUEUED = XPlayerUiCallback.CacheState.QUEUED
    const val INFLIGHT = XPlayerUiCallback.CacheState.INFLIGHT
    const val DOWNLOADED = XPlayerUiCallback.CacheState.DONE
    const val CONSUMED = XPlayerUiCallback.CacheState.CONSUMED
    const val FAILED = XPlayerUiCallback.CacheState.FAILED
}

/**
 * Single-threaded reducer invoked on the Activity's main thread. Native full
 * cache arrays are authoritative; Decision and SegmentAvailable update the
 * last full snapshot immediately between 100 ms native telemetry ticks.
 */
class XPlayerTelemetryReducer {
    private companion object {
        const val MAX_TELEMETRY_CACHE_CELLS = 1_000_000L
    }

    var state: XPlayerTelemetryState = XPlayerTelemetryState()
        private set

    fun reset(): XPlayerTelemetryState {
        state = XPlayerTelemetryState()
        return state
    }

    fun reduce(event: NativePlayerEvent): XPlayerTelemetryState {
        state = when (event) {
            is NativePlayerEvent.MetadataReady -> reduceMetadata(event)
            is NativePlayerEvent.Playback -> reducePlayback(event)
            is NativePlayerEvent.Download -> reduceDownload(event)
            is NativePlayerEvent.Decision -> state.copy(
                cache = mutateCell(
                    source = ensureCache(
                        countCoveringIndex(event.videoIndex),
                        state.metadata?.chunkCount ?: 0,
                    ),
                    videoIndex = event.videoIndex,
                    chunkIndex = event.chunkIndex,
                    representationIndex = event.representationIndex,
                    newState = XPlayerTelemetryCacheState.INFLIGHT,
                    allowDowngrade = false,
                ),
                lastDecision = event,
            )
            is NativePlayerEvent.SegmentAvailable -> state.copy(
                cache = mutateCell(
                    source = ensureCache(event.videoIndex + 1, state.metadata?.chunkCount ?: 0),
                    videoIndex = event.videoIndex,
                    chunkIndex = event.chunkIndex,
                    representationIndex = event.representationIndex,
                    newState = XPlayerTelemetryCacheState.DOWNLOADED,
                    allowDowngrade = false,
                ),
                lastSegment = event,
            )
            is NativePlayerEvent.State -> state.copy(nativeState = event.description)
            is NativePlayerEvent.Completed -> state.copy(completedMetrics = event.metricsJson)
            is NativePlayerEvent.Error -> state.copy(nativeState = "Error: ${event.message}")
        }
        return state
    }

    private fun reduceMetadata(event: NativePlayerEvent.MetadataReady): XPlayerTelemetryState {
        val videoCount = event.videoCount.coerceAtLeast(0)
        val chunkCount = event.chunkCount.coerceAtLeast(0)
        val chunkDurationSec = event.chunkDurationSec
            .takeIf { it.isFinite() && it >= 0.0 } ?: 0.0
        val compatibleCache = state.cache?.takeIf {
            it.videoCount == videoCount && it.chunkCount == chunkCount
        }
        return state.copy(
            metadata = XPlayerTelemetryMetadata(
                videoCount = videoCount,
                chunkCount = chunkCount,
                chunkDurationSec = chunkDurationSec,
            ),
            // Native download work can begin synchronously immediately before
            // METADATA_READY reaches Java. Preserve a same-shaped full cache
            // rather than replacing real INFLIGHT cells with an empty grid.
            cache = compatibleCache
                ?: emptyCache(videoCount, chunkCount, currentVideoIndex = 0),
            nativeState = "Metadata ready",
        )
    }

    private fun reducePlayback(event: NativePlayerEvent.Playback): XPlayerTelemetryState {
        var cache = ensureCache(
            minimumVideoCount = countCoveringIndex(event.videoIndex),
            minimumChunkCount = state.metadata?.chunkCount ?: 0,
        )
        if (cache != null) {
            cache = cache.copy(currentVideoIndex = event.videoIndex.coerceAtLeast(0))
            // transIndex is the *next request index*, not a downloaded-through
            // watermark. Likewise, the reference consumer advances
            // consumedIndex when it enters a chunk, before that chunk has
            // finished playing. Cache lifecycle therefore comes only from the
            // native cache snapshot/Decision/SegmentAvailable events; inferring
            // it here would turn queued or currently playing cells into fake
            // DONE/CONSUMED cells.
            val currentChunk = event.chunkIndex
            if (currentChunk != null && event.representationIndex != null) {
                cache = mutateRepresentation(
                    source = cache,
                    videoIndex = event.videoIndex,
                    chunkIndex = currentChunk,
                    representationIndex = event.representationIndex,
                )
            }
        }
        return state.copy(playback = event, cache = cache)
    }

    private fun reduceDownload(event: NativePlayerEvent.Download): XPlayerTelemetryState {
        val previous = state.download
        if (previous != null && event.snapshotSequence <= previous.snapshotSequence) {
            return state
        }
        val currentCache = state.cache
        val nativeSnapshot = event.cacheSnapshot
        val cache = if (nativeSnapshot != null) {
            if (nativeSnapshot.sequence != event.cacheSequence ||
                (currentCache != null && nativeSnapshot.sequence < currentCache.sequence)
            ) return state
            mapNativeCache(nativeSnapshot) ?: return state
        } else {
            // In schema v1, a cache generation change and its complete arrays
            // are one atomic snapshot. Keeping scalars from an event that
            // omits a newer grid would make its active target and byte counts
            // describe a different cache generation.
            if (currentCache == null || event.cacheSequence != currentCache.sequence ||
                event.videoCount != currentCache.videoCount ||
                event.chunkCount != currentCache.chunkCount
            ) return state
            currentCache.copy(currentVideoIndex = event.currentVideoIndex)
        }

        val cacheWithActive = if (event.activeVideoIndex != null && event.activeChunkIndex != null) {
            mutateCell(
                source = cache,
                videoIndex = event.activeVideoIndex,
                chunkIndex = event.activeChunkIndex,
                representationIndex = event.activeRepresentationIndex,
                newState = XPlayerTelemetryCacheState.INFLIGHT,
                allowDowngrade = false,
            )
        } else {
            cache
        }
        return state.copy(download = event, cache = cacheWithActive)
    }

    private fun mapNativeCache(native: NativeCacheSnapshot): XPlayerTelemetryCache? {
        val expectedCells = safeCellCount(native.videoCount, native.chunkCount) ?: return null
        if (native.sequence < 0L || native.currentVideoIndex !in 0 until native.videoCount ||
            native.chunkStates.size != expectedCells ||
            native.chunkRepresentations.size != expectedCells ||
            native.chunkStates.any { it !in 0..5 } ||
            native.chunkRepresentations.any { it < -1 }
        ) return null
        val mapped = IntArray(native.chunkStates.size) { index ->
            when (native.chunkStates[index]) {
                0 -> XPlayerTelemetryCacheState.EMPTY
                1 -> XPlayerTelemetryCacheState.QUEUED
                2 -> XPlayerTelemetryCacheState.INFLIGHT
                3 -> XPlayerTelemetryCacheState.DOWNLOADED
                4 -> XPlayerTelemetryCacheState.CONSUMED
                5 -> XPlayerTelemetryCacheState.FAILED
                else -> error("validated above")
            }
        }
        return XPlayerTelemetryCache(
            sequence = native.sequence,
            authoritative = true,
            videoCount = native.videoCount,
            chunkCount = native.chunkCount,
            currentVideoIndex = native.currentVideoIndex.coerceAtLeast(0),
            states = mapped,
            representationIndices = native.chunkRepresentations.copyOf(),
        )
    }

    private fun ensureCache(
        minimumVideoCount: Int,
        minimumChunkCount: Int,
    ): XPlayerTelemetryCache? {
        val current = state.cache
        val videoCount = maxOf(
            minimumVideoCount.coerceAtLeast(0),
            state.metadata?.videoCount ?: 0,
            current?.videoCount ?: 0,
        )
        val chunkCount = maxOf(
            minimumChunkCount.coerceAtLeast(0),
            state.metadata?.chunkCount ?: 0,
            current?.chunkCount ?: 0,
        )
        if (videoCount <= 0 || chunkCount <= 0) return current
        if (current == null) return emptyCache(videoCount, chunkCount, 0)
        if (current.videoCount == videoCount && current.chunkCount == chunkCount) return current

        val cellCount = safeCellCount(videoCount, chunkCount) ?: return current
        val states = IntArray(cellCount) { XPlayerTelemetryCacheState.EMPTY }
        val reps = IntArray(cellCount) { -1 }
        val copiedVideos = minOf(videoCount, current.videoCount)
        val copiedChunks = minOf(chunkCount, current.chunkCount)
        for (video in 0 until copiedVideos) {
            for (chunk in 0 until copiedChunks) {
                val oldIndex = video * current.chunkCount + chunk
                val newIndex = video * chunkCount + chunk
                states[newIndex] = current.states[oldIndex]
                reps[newIndex] = current.representationIndices[oldIndex]
            }
        }
        return current.copy(
            authoritative = false,
            videoCount = videoCount,
            chunkCount = chunkCount,
            states = states,
            representationIndices = reps,
        )
    }

    private fun emptyCache(
        videoCount: Int,
        chunkCount: Int,
        currentVideoIndex: Int,
    ): XPlayerTelemetryCache? {
        val cellCount = safeCellCount(videoCount, chunkCount) ?: return null
        return XPlayerTelemetryCache(
            sequence = -1L,
            authoritative = false,
            videoCount = videoCount,
            chunkCount = chunkCount,
            currentVideoIndex = currentVideoIndex,
            states = IntArray(cellCount) { XPlayerTelemetryCacheState.EMPTY },
            representationIndices = IntArray(cellCount) { -1 },
        )
    }

    private fun mutateRepresentation(
        source: XPlayerTelemetryCache?,
        videoIndex: Int,
        chunkIndex: Int,
        representationIndex: Int,
    ): XPlayerTelemetryCache? {
        if (source == null || videoIndex !in 0 until source.videoCount ||
            chunkIndex !in 0 until source.chunkCount
        ) return source
        val flat = videoIndex * source.chunkCount + chunkIndex
        if (source.representationIndices[flat] == representationIndex) return source
        val reps = source.representationIndices.copyOf()
        reps[flat] = representationIndex
        return source.copy(authoritative = false, representationIndices = reps)
    }

    private fun mutateCell(
        source: XPlayerTelemetryCache?,
        videoIndex: Int,
        chunkIndex: Int,
        representationIndex: Int?,
        newState: Int,
        allowDowngrade: Boolean,
    ): XPlayerTelemetryCache? {
        if (source == null || videoIndex !in 0 until source.videoCount ||
            chunkIndex !in 0 until source.chunkCount
        ) return source
        val flat = videoIndex * source.chunkCount + chunkIndex
        val oldState = source.states[flat]
        if (!allowDowngrade && oldState != XPlayerTelemetryCacheState.FAILED &&
            cacheRank(newState) < cacheRank(oldState)
        ) {
            return if (representationIndex != null) {
                mutateRepresentation(source, videoIndex, chunkIndex, representationIndex)
            } else {
                source
            }
        }
        if (oldState == newState &&
            (representationIndex == null ||
                source.representationIndices[flat] == representationIndex)
        ) return source
        val states = source.states.copyOf()
        val reps = source.representationIndices.copyOf()
        states[flat] = newState
        if (representationIndex != null) reps[flat] = representationIndex
        return source.copy(
            authoritative = false,
            states = states,
            representationIndices = reps,
        )
    }

    private fun cacheRank(state: Int): Int = when (state) {
        XPlayerTelemetryCacheState.EMPTY -> 0
        XPlayerTelemetryCacheState.QUEUED -> 1
        XPlayerTelemetryCacheState.INFLIGHT -> 2
        XPlayerTelemetryCacheState.DOWNLOADED -> 3
        XPlayerTelemetryCacheState.CONSUMED -> 4
        XPlayerTelemetryCacheState.FAILED -> 5
        else -> 0
    }

    private fun countCoveringIndex(index: Int): Int =
        if (index in 0 until Int.MAX_VALUE) index + 1 else 0

    private fun safeCellCount(videoCount: Int, chunkCount: Int): Int? {
        if (videoCount <= 0 || chunkCount <= 0) return null
        val cells = videoCount.toLong() * chunkCount.toLong()
        return cells.takeIf { it in 1..MAX_TELEMETRY_CACHE_CELLS }?.toInt()
    }
}

/** Locale-stable, dash-for-missing presentation shared by both UI modes. */
object XPlayerTelemetryFormatter {
    private const val MISSING = "\u2014"
    private const val MAX_VISIBLE_AMPHI_ALLOCATIONS = 3

    fun estimatedBandwidth(state: XPlayerTelemetryState): String {
        val bitsPerSecond = state.download?.estimatedBandwidthBps
            ?.takeIf { it > 0L } ?: return "总网速 $MISSING"
        return "总网速 ${formatBandwidth(bitsPerSecond)}"
    }

    fun pathBandwidths(state: XPlayerTelemetryState): String {
        val paths = state.download?.pathBandwidths.orEmpty()
            .sortedBy { it.pathId }
        if (paths.isEmpty()) return "路径网速 $MISSING"
        return "路径网速 " + paths.joinToString(" · ") {
            "P${it.pathId}=${formatBandwidth(it.bandwidthBps)}"
        }
    }

    private fun formatBandwidth(bitsPerSecond: Long): String = when {
        bitsPerSecond >= 1_000_000L -> String.format(
            Locale.US,
            "%.1f Mbps",
            bitsPerSecond / 1_000_000.0,
        )
        bitsPerSecond >= 1_000L -> String.format(
            Locale.US,
            "%.0f Kbps",
            bitsPerSecond / 1_000.0,
        )
        else -> "$bitsPerSecond bps"
    }

    /** Positive video shares from the exact Amphi allocation snapshot. */
    fun amphiBandwidthAllocation(state: XPlayerTelemetryState): String {
        val download = state.download
        val ratios = download?.videoBandwidthAllocationRatios.orEmpty()
        if (download == null || download.bandwidthAllocationVersion <= 0L ||
            ratios.isEmpty()
        ) {
            return "Amphi 带宽分配：等待分配结果"
        }
        val streams = ratios.mapIndexedNotNull { index, ratio ->
            ratio.takeIf { it.isFinite() && it > 0.0 }?.let { index to it }
        }.take(MAX_VISIBLE_AMPHI_ALLOCATIONS).map { (index, ratio) ->
            String.format(Locale.US, "V%d=%.1f%%", index + 1, ratio * 100.0)
        }
        if (streams.isEmpty()) {
            return "Amphi 带宽分配 #${download.bandwidthAllocationVersion}：本轮无正比例视频"
        }
        return "Amphi 带宽分配 #${download.bandwidthAllocationVersion}：" +
            streams.joinToString(" · ")
    }

    /** Uses the same native counters as final Reference QoE, without UI timing estimates. */
    fun ttff(state: XPlayerTelemetryState): String {
        val playback = state.playback ?: return "TTFF：$MISSING"
        val current = playback.currentVideoTtffSec ?: return "TTFF：$MISSING"
        val total = playback.totalTtffSec ?: return "TTFF：$MISSING"
        val videoCount = state.metadata?.videoCount?.takeIf { it > 0 }
        val reportMean = videoCount?.let { total / it }
        return buildString {
            append("TTFF：当前 V${playback.videoIndex + 1}=")
            append(milliseconds(current, 0))
            if (playback.videoIndex == 0) append("（预热不计）")
            if (playback.videoIndex > 0 && playback.buffering == true &&
                playback.playedTimeSec == 0.0
            ) {
                append("（等待首帧）")
            }
            append(" · 累计=")
            append(milliseconds(total, 0))
            append(" · 报告均值=")
            append(reportMean?.let { milliseconds(it, 1) } ?: MISSING)
        }
    }

    fun playback(state: XPlayerTelemetryState): String {
        val playback = state.playback
        if (playback == null) {
            val meta = state.metadata
            return if (meta == null) {
                "Playback · waiting for metadata"
            } else {
                "Playback · ${meta.videoCount} videos × ${meta.chunkCount} chunks · waiting for snapshot"
            }
        }
        val chunk = state.resolvedPlaybackChunk()
        val chunkText = when {
            chunk == null -> MISSING
            chunk.derivedFromPosition -> "~${chunk.index}"
            else -> chunk.index.toString()
        }
        val repText = playback.representationIndex?.toString() ?: MISSING
        val flags = buildList {
            if (playback.buffering == true) add("buffering")
            if (playback.paused == true) add("paused")
        }.joinToString(" · ").takeIf { it.isNotEmpty() }
        return buildString {
            append("Video ${playback.videoIndex + 1} · chunk=$chunkText · rep=$repText")
            if (flags != null) append(" · $flags")
            append('\n')
            append("played=${seconds(playback.playedTimeSec)} · ")
            append("videoBufferAhead=${seconds(playback.bufferedTimeSec)} · ")
            append("videoBufferEnd=${seconds(playback.playedTimeSec + playback.bufferedTimeSec)} · ")
            append("rebuffer=${seconds(playback.rebufferingTimeSec)}")
        }
    }

    fun download(
        state: XPlayerTelemetryState,
        interactiveRenderer: Boolean = false,
    ): String {
        val download = state.download ?: return ""
        val active = if (download.activeVideoIndex != null && download.activeChunkIndex != null) {
            val rep = download.activeRepresentationIndex?.toString() ?: MISSING
            " · active=v${download.activeVideoIndex + 1}/c${download.activeChunkIndex}/r$rep"
        } else {
            ""
        }
        return buildString {
            append("inflight=${download.inflight} · queue=${download.queueSize}$active")
            append('\n')
            append("recv=${mebibytes(download.receivedBytes)} MiB · ")
            append(
                if (interactiveRenderer) {
                    "Media3-read=${mebibytes(download.consumedBytes)} MiB"
                } else {
                    "consumed=${mebibytes(download.consumedBytes)} MiB"
                }
            )
            append('\n')
            append("QoE=${if (download.qoeValid) decimal(download.qoe, 3) else MISSING} · ")
            append(
                "${if (interactiveRenderer) "waste≈" else "waste"}=${if (download.wasteRateValid) {
                    "${decimal(download.wasteRate * 100.0, 2)}%"
                } else {
                    MISSING
                }}"
            )
        }
    }

    fun cacheSummary(state: XPlayerTelemetryState): String {
        val cache = state.cache ?: return "缓存窗口：等待元数据"
        var empty = 0
        var queued = 0
        var inflight = 0
        var downloaded = 0
        var consumed = 0
        var failed = 0
        cache.visibleVideoRange().forEach { videoIndex ->
            repeat(cache.chunkCount) { chunkIndex ->
                when (cache.states[videoIndex * cache.chunkCount + chunkIndex]) {
                    XPlayerTelemetryCacheState.EMPTY -> empty++
                    XPlayerTelemetryCacheState.QUEUED -> queued++
                    XPlayerTelemetryCacheState.INFLIGHT -> inflight++
                    XPlayerTelemetryCacheState.DOWNLOADED -> downloaded++
                    XPlayerTelemetryCacheState.CONSUMED -> consumed++
                    XPlayerTelemetryCacheState.FAILED -> failed++
                }
            }
        }
        val sequence = cache.sequence.takeIf { it >= 0L }?.toString() ?: MISSING
        return "缓存窗口#$sequence · 空=$empty · 排队=$queued · 下载中=$inflight · " +
            "已缓存=$downloaded · 已播放=$consumed · 失败=$failed"
    }

    private fun milliseconds(seconds: Double, digits: Int): String =
        if (seconds.isFinite() && seconds >= 0.0) {
            "${decimal(seconds * 1000.0, digits)} ms"
        } else {
            MISSING
        }

    private fun seconds(value: Double): String =
        if (value.isFinite() && value >= 0.0) "${decimal(value, 2)} s" else MISSING

    private fun mebibytes(bytes: Long): String =
        decimal(bytes.toDouble() / (1024.0 * 1024.0), 2)

    private fun decimal(value: Double, digits: Int): String =
        if (value.isFinite()) String.format(Locale.US, "%.${digits}f", value) else MISSING
}
