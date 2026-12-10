package com.example.xquicdemo.xplayer.media

import android.net.Uri
import androidx.media3.common.C
import androidx.media3.common.Format
import androidx.media3.common.util.UnstableApi
import androidx.media3.datasource.ByteArrayDataSource
import androidx.media3.datasource.DataSpec
import androidx.media3.datasource.TransferListener
import androidx.media3.exoplayer.LoadingInfo
import androidx.media3.exoplayer.analytics.PlayerId
import androidx.media3.exoplayer.dash.BaseUrlExclusionList
import androidx.media3.exoplayer.dash.DashChunkSource
import androidx.media3.exoplayer.dash.PlayerEmsgHandler.PlayerTrackEmsgHandler
import androidx.media3.exoplayer.dash.manifest.DashManifest
import androidx.media3.exoplayer.source.chunk.Chunk
import androidx.media3.exoplayer.source.chunk.ChunkHolder
import androidx.media3.exoplayer.source.chunk.MediaChunk
import androidx.media3.exoplayer.trackselection.ExoTrackSelection
import androidx.media3.exoplayer.upstream.CmcdConfiguration
import androidx.media3.exoplayer.upstream.LoadErrorHandlingPolicy
import androidx.media3.exoplayer.upstream.LoaderErrorThrower
import androidx.media3.extractor.text.SubtitleParser
import com.example.xquicdemo.xplayer.nativebridge.NativeRepresentationDecision

/**
 * Prevents DefaultDashChunkSource from consulting a placeholder rendition
 * while the native scheduler is still deciding the exact next chunk.
 */
@UnstableApi
class NativeDecisionAwareDashChunkSource private constructor(
    private val delegate: DashChunkSource,
    private var trackSelection: ExoTrackSelection,
) : DashChunkSource by delegate {

    class Factory(
        private val delegateFactory: DashChunkSource.Factory,
    ) : DashChunkSource.Factory {
        override fun setSubtitleParserFactory(
            subtitleParserFactory: SubtitleParser.Factory,
        ): DashChunkSource.Factory = apply {
            delegateFactory.setSubtitleParserFactory(subtitleParserFactory)
        }

        override fun experimentalParseSubtitlesDuringExtraction(
            parseSubtitlesDuringExtraction: Boolean,
        ): DashChunkSource.Factory = apply {
            delegateFactory.experimentalParseSubtitlesDuringExtraction(
                parseSubtitlesDuringExtraction
            )
        }

        override fun createDashChunkSource(
            manifestLoaderErrorThrower: LoaderErrorThrower,
            manifest: DashManifest,
            baseUrlExclusionList: BaseUrlExclusionList,
            periodIndex: Int,
            adaptationSetIndices: IntArray,
            trackSelection: ExoTrackSelection,
            trackType: Int,
            elapsedRealtimeOffsetMs: Long,
            enableEventMessageTrack: Boolean,
            closedCaptionFormats: List<Format>,
            playerEmsgHandler: PlayerTrackEmsgHandler?,
            transferListener: TransferListener?,
            playerId: PlayerId,
            cmcdConfiguration: CmcdConfiguration?,
        ): DashChunkSource {
            val delegate = delegateFactory.createDashChunkSource(
                manifestLoaderErrorThrower,
                manifest,
                baseUrlExclusionList,
                periodIndex,
                adaptationSetIndices,
                trackSelection,
                trackType,
                elapsedRealtimeOffsetMs,
                enableEventMessageTrack,
                closedCaptionFormats,
                playerEmsgHandler,
                transferListener,
                playerId,
                cmcdConfiguration,
            )
            return NativeDecisionAwareDashChunkSource(delegate, trackSelection)
        }

        override fun getOutputTextFormat(sourceFormat: Format): Format =
            delegateFactory.getOutputTextFormat(sourceFormat)
    }

    override fun updateTrackSelection(trackSelection: ExoTrackSelection) {
        this.trackSelection = trackSelection
        delegate.updateTrackSelection(trackSelection)
    }

    override fun getNextChunk(
        loadingInfo: LoadingInfo,
        loadPositionUs: Long,
        queue: List<MediaChunk>,
        out: ChunkHolder,
    ) {
        val nativeSelection = trackSelection as? NativeAbrTrackSelection
        if (nativeSelection == null) {
            delegate.getNextChunk(loadingInfo, loadPositionUs, queue, out)
            return
        }

        when (nativeSelection.selectForLoadPositionUs(loadPositionUs)) {
            is NativeRepresentationDecision.Available ->
                delegate.getNextChunk(loadingInfo, loadPositionUs, queue, out)
            NativeRepresentationDecision.Pending -> {
                out.chunk = NativeDecisionWaitChunk(
                    nativeSelection = nativeSelection,
                    loadPositionUs = loadPositionUs,
                    reportingFormat = nativeSelection.selectedFormat,
                )
            }
            NativeRepresentationDecision.EndOfStream -> out.endOfStream = true
            NativeRepresentationDecision.Closed -> out.endOfStream = true
        }
    }

    override fun shouldCancelLoad(
        playbackPositionUs: Long,
        loadingChunk: Chunk,
        queue: List<MediaChunk>,
    ): Boolean = if (loadingChunk is NativeDecisionWaitChunk) {
        false
    } else {
        delegate.shouldCancelLoad(playbackPositionUs, loadingChunk, queue)
    }

    override fun onChunkLoadCompleted(chunk: Chunk) {
        if (chunk !is NativeDecisionWaitChunk) delegate.onChunkLoadCompleted(chunk)
    }

    override fun onChunkLoadError(
        chunk: Chunk,
        cancelable: Boolean,
        loadErrorInfo: LoadErrorHandlingPolicy.LoadErrorInfo,
        loadErrorHandlingPolicy: LoadErrorHandlingPolicy,
    ): Boolean = if (chunk is NativeDecisionWaitChunk) {
        cancelable
    } else {
        delegate.onChunkLoadError(
            chunk,
            cancelable,
            loadErrorInfo,
            loadErrorHandlingPolicy,
        )
    }
}

/**
 * A zero-byte control load. It occupies only Media3's Loader thread until an
 * exact native decision (or terminal state) exists. Its normal completion is
 * the supported Media3 mechanism that requests another continueLoading pass.
 */
@UnstableApi
private class NativeDecisionWaitChunk(
    private val nativeSelection: NativeAbrTrackSelection,
    private val loadPositionUs: Long,
    reportingFormat: Format,
) : Chunk(
    ByteArrayDataSource(byteArrayOf(0)),
    DataSpec.Builder()
        .setUri(Uri.parse("xplayer://decision-wait/$loadPositionUs"))
        .build(),
    C.DATA_TYPE_MEDIA,
    reportingFormat,
    C.SELECTION_REASON_ADAPTIVE,
    "native-decision-wait",
    C.TIME_UNSET,
    C.TIME_UNSET,
) {
    @Volatile
    private var cancelled = false

    override fun cancelLoad() {
        cancelled = true
    }

    override fun load() {
        if (cancelled) return
        try {
            nativeSelection.waitForLoadPositionUs(loadPositionUs)
        } catch (_: InterruptedException) {
            // Loader interrupts this thread after cancelLoad(). Returning is
            // also safe for a spurious interrupt: completion schedules a new
            // exact query, never a guessed representation.
        }
    }
}
