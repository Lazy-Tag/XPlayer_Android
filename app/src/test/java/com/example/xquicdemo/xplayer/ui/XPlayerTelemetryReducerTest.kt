package com.example.xquicdemo.xplayer.ui

import com.example.xquicdemo.xplayer.nativebridge.NativeCacheSnapshot
import com.example.xquicdemo.xplayer.nativebridge.NativePathBandwidth
import com.example.xquicdemo.xplayer.nativebridge.NativePlayerEvent
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class XPlayerTelemetryReducerTest {
    @Test
    fun decisionAndSegmentCompletionUpdateGridBetweenNativeSnapshots() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(2, 3, 2.0))

        var state = reducer.reduce(
            NativePlayerEvent.Decision(
                visitEpoch = 1,
                videoIndex = 1,
                chunkIndex = 2,
                representationIndex = 3,
                representationId = "3",
            )
        )
        assertEquals(XPlayerTelemetryCacheState.INFLIGHT, state.cache!!.cell(1, 2))
        assertEquals(3, state.cache!!.representation(1, 2))

        state = reducer.reduce(
            NativePlayerEvent.SegmentAvailable(
                visitEpoch = 1,
                videoIndex = 1,
                chunkIndex = 2,
                representationIndex = 3,
            )
        )
        assertEquals(XPlayerTelemetryCacheState.DOWNLOADED, state.cache!!.cell(1, 2))
    }

    @Test
    fun retryCanReplaceFailedButCannotDowngradeConsumed() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(1, 2, 2.0))
        reducer.reduce(
            download(
                sequence = 1,
                cache = NativeCacheSnapshot(1, 1, 2, 0, intArrayOf(5, 4), intArrayOf(1, 2)),
            )
        )

        var state = reducer.reduce(
            NativePlayerEvent.Decision(2, 0, 0, 3, "3")
        )
        assertEquals(XPlayerTelemetryCacheState.INFLIGHT, state.cache!!.cell(0, 0))

        state = reducer.reduce(
            NativePlayerEvent.Decision(2, 0, 1, 3, "3")
        )
        assertEquals(XPlayerTelemetryCacheState.CONSUMED, state.cache!!.cell(0, 1))
    }

    @Test
    fun fullNativeCacheIsAuthoritativeAndOmittedArraysRetainIt() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(2, 3, 2.0))
        val nativeStates = intArrayOf(0, 1, 2, 3, 4, 5)
        val nativeReps = intArrayOf(-1, 0, 1, 2, 3, 4)

        var state = reducer.reduce(
            download(
                sequence = 7,
                cache = NativeCacheSnapshot(
                    sequence = 7,
                    videoCount = 2,
                    chunkCount = 3,
                    currentVideoIndex = 1,
                    chunkStates = nativeStates,
                    chunkRepresentations = nativeReps,
                ),
            )
        )
        assertEquals(7L, state.cache!!.sequence)
        assertTrue(state.cache!!.authoritative)
        assertArrayEquals(nativeStates, state.cache!!.states)
        assertArrayEquals(nativeReps, state.cache!!.representationIndices)

        // Native/JNI callback memory may be reused after the event returns.
        nativeStates.fill(5)
        nativeReps.fill(9)
        assertArrayEquals(intArrayOf(0, 1, 2, 3, 4, 5), state.cache!!.states)
        assertArrayEquals(intArrayOf(-1, 0, 1, 2, 3, 4), state.cache!!.representationIndices)

        state = reducer.reduce(
            download(
                sequence = 7,
                snapshotSequence = 8,
                cache = null,
                receivedBytes = 4096,
            )
        )
        assertEquals(7L, state.cache!!.sequence)
        assertArrayEquals(intArrayOf(0, 1, 2, 3, 4, 5), state.cache!!.states)
        assertEquals(4096L, state.download!!.receivedBytes)
    }

    @Test
    fun metadataCannotEraseAFullCacheDeliveredJustBeforeIt() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(
            download(
                sequence = 4,
                snapshotSequence = 1,
                cache = NativeCacheSnapshot(
                    4, 1, 2, 0, intArrayOf(2, 0), intArrayOf(5, -1),
                ),
                videoCount = 1,
                chunkCount = 2,
            )
        )

        val state = reducer.reduce(NativePlayerEvent.MetadataReady(1, 2, 2.0))

        assertEquals(4L, state.cache!!.sequence)
        assertTrue(state.cache!!.authoritative)
        assertArrayEquals(intArrayOf(2, 0), state.cache!!.states)
        assertEquals(1L, state.download!!.snapshotSequence)
    }

    @Test
    fun staleFullCacheCannotReplaceANewerSequence() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(1, 2, 2.0))
        reducer.reduce(
            download(
                sequence = 9,
                cache = NativeCacheSnapshot(9, 1, 2, 0, intArrayOf(3, 4), intArrayOf(1, 2)),
            )
        )

        val state = reducer.reduce(
            download(
                sequence = 8,
                cache = NativeCacheSnapshot(8, 1, 2, 0, intArrayOf(0, 0), intArrayOf(-1, -1)),
            )
        )
        assertEquals(9L, state.cache!!.sequence)
        assertArrayEquals(intArrayOf(3, 4), state.cache!!.states)
    }

    @Test
    fun playbackIndicesNeverGuessCacheLifecycle() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(1, 4, 2.0))
        val state = reducer.reduce(
            playback(
                playedTimeSec = 5.0,
                chunkIndex = 2,
                consumedIndex = 1,
                transIndex = 3,
                representationIndex = 4,
            )
        )

        assertEquals(XPlayerTelemetryCacheState.EMPTY, state.cache!!.cell(0, 0))
        assertEquals(XPlayerTelemetryCacheState.EMPTY, state.cache!!.cell(0, 1))
        assertEquals(XPlayerTelemetryCacheState.EMPTY, state.cache!!.cell(0, 2))
        assertEquals(4, state.cache!!.representation(0, 2))
        assertFalse(state.resolvedPlaybackChunk()!!.derivedFromPosition)
        assertTrue(XPlayerTelemetryFormatter.playback(state).contains("chunk=2"))
        assertFalse(XPlayerTelemetryFormatter.playback(state).contains("chunk=~2"))
    }

    @Test
    fun legacyPlaybackWithoutChunkIsClearlyMarkedAsDerived() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(1, 4, 2.0))
        val state = reducer.reduce(
            playback(
                playedTimeSec = 5.0,
                chunkIndex = null,
                consumedIndex = null,
                transIndex = null,
                representationIndex = null,
            )
        )

        assertEquals(2, state.resolvedPlaybackChunk()!!.index)
        assertTrue(state.resolvedPlaybackChunk()!!.derivedFromPosition)
        assertEquals(XPlayerTelemetryCacheState.EMPTY, state.cache!!.cell(0, 0))
        assertEquals(XPlayerTelemetryCacheState.EMPTY, state.cache!!.cell(0, 1))
        assertTrue(XPlayerTelemetryFormatter.playback(state).contains("chunk=~2"))
    }

    @Test
    fun playbackLabelsVideoBufferAsAheadAndPrintsAbsoluteEnd() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(1, 4, 2.0))

        val text = XPlayerTelemetryFormatter.playback(
            reducer.reduce(playback(playedTimeSec = 1.0))
        )

        assertTrue(text.contains("played=1.00 s"))
        assertTrue(text.contains("videoBufferAhead=2.00 s"))
        assertTrue(text.contains("videoBufferEnd=3.00 s"))
    }

    @Test
    fun staleDownloadSnapshotCannotRegressScalarsOrActiveTarget() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(1, 2, 2.0))
        reducer.reduce(
            download(
                sequence = 3,
                snapshotSequence = 20,
                cache = NativeCacheSnapshot(
                    3, 1, 2, 0, intArrayOf(0, 2), intArrayOf(-1, 1),
                ),
                videoCount = 1,
                chunkCount = 2,
                receivedBytes = 4096,
                inflight = 2,
                activeChunkIndex = 1,
            )
        )

        val state = reducer.reduce(
            download(
                sequence = 3,
                snapshotSequence = 19,
                cache = null,
                receivedBytes = 1024,
                inflight = 0,
                activeChunkIndex = null,
            )
        )
        assertEquals(20L, state.download!!.snapshotSequence)
        assertEquals(4096L, state.download!!.receivedBytes)
        assertEquals(2, state.download!!.inflight)
        assertEquals(1, state.download!!.activeChunkIndex)
    }

    @Test
    fun missingDownloadAndInvalidQualityMetricsRenderAsMissingNotZero() {
        val reducer = XPlayerTelemetryReducer()
        val waiting = XPlayerTelemetryFormatter.download(reducer.state)
        assertEquals("总网速 —", XPlayerTelemetryFormatter.estimatedBandwidth(reducer.state))
        assertEquals("路径网速 —", XPlayerTelemetryFormatter.pathBandwidths(reducer.state))
        assertEquals("", waiting)

        reducer.reduce(NativePlayerEvent.MetadataReady(1, 1, 2.0))

        val unavailable = XPlayerTelemetryFormatter.download(
            reducer.reduce(
                download(
                    sequence = 0,
                    snapshotSequence = 1,
                    cache = NativeCacheSnapshot(
                        0, 1, 1, 0, intArrayOf(0), intArrayOf(-1),
                    ),
                    videoCount = 1,
                    chunkCount = 1,
                    qoe = 0.0,
                    qoeValid = false,
                    wasteRate = 0.0,
                    wasteRateValid = false,
                )
            )
        )
        assertTrue(unavailable.contains("QoE=—"))
        assertTrue(unavailable.contains("waste=—"))

        val available = XPlayerTelemetryFormatter.download(
            reducer.reduce(
                download(
                    sequence = 0,
                    snapshotSequence = 2,
                    cache = null,
                    videoCount = 1,
                    chunkCount = 1,
                    qoe = 1.25,
                    qoeValid = true,
                    wasteRate = 0.125,
                    wasteRateValid = true,
                    estimatedBandwidthBps = 12_345_678,
                )
            )
        )
        assertTrue(available.contains("QoE=1.250"))
        assertTrue(available.contains("waste=12.50%"))
        val interactive = XPlayerTelemetryFormatter.download(reducer.state, true)
        assertTrue(interactive.contains("Media3-read="))
        assertTrue(interactive.contains("waste≈=12.50%"))
        assertEquals(
            "总网速 12.3 Mbps",
            XPlayerTelemetryFormatter.estimatedBandwidth(reducer.state),
        )
    }

    @Test
    fun pathBandwidthsAreSortedAndFormattedOnTheirOwnLine() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(1, 1, 2.0))
        val state = reducer.reduce(
            download(
                sequence = 0,
                snapshotSequence = 1,
                cache = NativeCacheSnapshot(
                    0, 1, 1, 0, intArrayOf(0), intArrayOf(-1),
                ),
                videoCount = 1,
                pathBandwidths = listOf(
                    NativePathBandwidth(1, 975_000),
                    NativePathBandwidth(0, 2_500_000),
                ),
            )
        )

        assertEquals(
            "路径网速 P0=2.5 Mbps · P1=975 Kbps",
            XPlayerTelemetryFormatter.pathBandwidths(state),
        )
    }

    @Test
    fun amphiAllocationFormatsOnlyTheFirstThreePositiveVideoShares() {
        val reducer = XPlayerTelemetryReducer()
        assertEquals(
            "Amphi 带宽分配：等待分配结果",
            XPlayerTelemetryFormatter.amphiBandwidthAllocation(reducer.state),
        )

        reducer.reduce(NativePlayerEvent.MetadataReady(6, 3, 2.0))
        val state = reducer.reduce(
            download(
                sequence = 0,
                snapshotSequence = 1,
                cache = NativeCacheSnapshot(
                    0, 6, 3, 0, IntArray(18), IntArray(18) { -1 },
                ),
                videoCount = 6,
                bandwidthAllocationVersion = 7,
                videoBandwidthAllocationRatios = listOf(0.25, 0.0, 0.35, 0.25, 0.15, 0.0),
            )
        )
        assertEquals(
            "Amphi 带宽分配 #7：V1=25.0% · V3=35.0% · V4=25.0%",
            XPlayerTelemetryFormatter.amphiBandwidthAllocation(state),
        )
    }

    @Test
    fun ttffUsesNativeCurrentAndCumulativeCounters() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(10, 3, 2.0))
        val state = reducer.reduce(
            playback(
                videoIndex = 2,
                currentVideoTtffSec = 0.375,
                totalTtffSec = 0.625,
            )
        )

        assertEquals(
            "TTFF：当前 V3=375 ms · 累计=625 ms · 报告均值=62.5 ms",
            XPlayerTelemetryFormatter.ttff(state),
        )
        assertEquals("TTFF：—", XPlayerTelemetryFormatter.ttff(XPlayerTelemetryState()))
    }

    @Test
    fun cacheWindowContainsOnlyCurrentAndNextTwoVideos() {
        val cache = XPlayerTelemetryCache(
            sequence = 9,
            authoritative = true,
            videoCount = 5,
            chunkCount = 2,
            currentVideoIndex = 1,
            states = intArrayOf(
                5, 5,
                3, 2,
                1, 0,
                4, 3,
                5, 5,
            ),
            representationIndices = IntArray(10) { 0 },
        )
        val state = XPlayerTelemetryState(cache = cache)

        assertEquals(1..3, cache.visibleVideoRange())
        assertEquals(
            "缓存窗口#9 · 空=1 · 排队=1 · 下载中=1 · 已缓存=2 · 已播放=1 · 失败=0",
            XPlayerTelemetryFormatter.cacheSummary(state),
        )
    }

    @Test
    fun cacheGenerationCannotAdvanceWithoutItsAuthoritativeArrays() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(1, 2, 2.0))
        reducer.reduce(
            download(
                sequence = 1,
                snapshotSequence = 1,
                cache = NativeCacheSnapshot(
                    1, 1, 2, 0, intArrayOf(2, 0), intArrayOf(3, -1),
                ),
                receivedBytes = 1024,
            )
        )

        val state = reducer.reduce(
            download(
                sequence = 2,
                snapshotSequence = 2,
                cache = null,
                videoCount = 1,
                chunkCount = 2,
                receivedBytes = 4096,
            )
        )

        assertEquals(1L, state.download!!.snapshotSequence)
        assertEquals(1024L, state.download!!.receivedBytes)
        assertEquals(1L, state.cache!!.sequence)
        assertArrayEquals(intArrayOf(2, 0), state.cache!!.states)
    }

    @Test
    fun impossibleCacheDimensionsNeverOverflowOrAllocate() {
        val reducer = XPlayerTelemetryReducer()
        val state = reducer.reduce(
            NativePlayerEvent.MetadataReady(Int.MAX_VALUE, 2, 2.0)
        )

        assertNull(state.cache)
        assertEquals(Int.MAX_VALUE, state.metadata!!.videoCount)
    }

    @Test
    fun resetRemovesAllSessionTelemetry() {
        val reducer = XPlayerTelemetryReducer()
        reducer.reduce(NativePlayerEvent.MetadataReady(2, 3, 2.0))
        reducer.reduce(playback())

        val reset = reducer.reset()
        assertNull(reset.metadata)
        assertNull(reset.playback)
        assertNull(reset.download)
        assertNull(reset.cache)
    }

    private fun playback(
        videoIndex: Int = 0,
        playedTimeSec: Double = 1.0,
        chunkIndex: Int? = 0,
        consumedIndex: Int? = -1,
        transIndex: Int? = 1,
        representationIndex: Int? = 0,
        currentVideoTtffSec: Double? = null,
        totalTtffSec: Double? = null,
    ) = NativePlayerEvent.Playback(
        videoIndex = videoIndex,
        visitEpoch = 1,
        playedTimeSec = playedTimeSec,
        bufferedTimeSec = 2.0,
        rebufferingTimeSec = 0.0,
        currentVideoTtffSec = currentVideoTtffSec,
        totalTtffSec = totalTtffSec,
        representationIndex = representationIndex,
        chunkIndex = chunkIndex,
        consumedIndex = consumedIndex,
        transIndex = transIndex,
        buffering = false,
        paused = false,
    )

    private fun download(
        sequence: Long,
        snapshotSequence: Long = sequence,
        cache: NativeCacheSnapshot?,
        videoCount: Int = cache?.videoCount ?: 2,
        chunkCount: Int = cache?.chunkCount ?: 3,
        receivedBytes: Long = 1024,
        qoe: Double = 1.0,
        qoeValid: Boolean = true,
        wasteRate: Double = 0.1,
        wasteRateValid: Boolean = true,
        inflight: Int = 1,
        activeChunkIndex: Int? = null,
        estimatedBandwidthBps: Long = 0L,
        bandwidthAllocationVersion: Long = 0L,
        videoBandwidthAllocationRatios: List<Double> = emptyList(),
        pathBandwidths: List<NativePathBandwidth> = emptyList(),
    ) = NativePlayerEvent.Download(
        snapshotSequence = snapshotSequence,
        videoCount = videoCount,
        chunkCount = chunkCount,
        currentVideoIndex = 0,
        inflight = inflight,
        queueSize = 2,
        receivedBytes = receivedBytes,
        transportReceivedBytes = receivedBytes + 128,
        estimatedBandwidthBps = estimatedBandwidthBps,
        consumedBytes = 512,
        qoe = qoe,
        qoeValid = qoeValid,
        wasteRate = wasteRate,
        wasteRateValid = wasteRateValid,
        activeVideoIndex = activeChunkIndex?.let { 0 },
        activeChunkIndex = activeChunkIndex,
        activeRepresentationIndex = null,
        cacheSequence = sequence,
        cacheSnapshot = cache,
        bandwidthAllocationVersion = bandwidthAllocationVersion,
        videoBandwidthAllocationRatios = videoBandwidthAllocationRatios,
        pathBandwidths = pathBandwidths,
    )

    private fun XPlayerTelemetryCache.cell(video: Int, chunk: Int): Int =
        states[video * chunkCount + chunk]

    private fun XPlayerTelemetryCache.representation(video: Int, chunk: Int): Int =
        representationIndices[video * chunkCount + chunk]
}
