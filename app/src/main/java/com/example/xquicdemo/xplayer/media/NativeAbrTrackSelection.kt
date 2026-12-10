package com.example.xquicdemo.xplayer.media

import androidx.media3.common.C
import androidx.media3.common.Timeline
import androidx.media3.common.util.UnstableApi
import androidx.media3.exoplayer.source.MediaSource
import androidx.media3.exoplayer.source.chunk.MediaChunk
import androidx.media3.exoplayer.source.chunk.MediaChunkIterator
import androidx.media3.exoplayer.trackselection.BaseTrackSelection
import androidx.media3.exoplayer.trackselection.ExoTrackSelection
import androidx.media3.exoplayer.trackselection.FixedTrackSelection
import androidx.media3.exoplayer.upstream.BandwidthMeter
import com.example.xquicdemo.xplayer.nativebridge.NativeMediaAccess
import com.example.xquicdemo.xplayer.nativebridge.NativeRepresentationDecision

/**
 * Delegates every adaptive video choice to XPlayer's native ABR decision.
 * Media3 is never allowed to estimate bandwidth or pick a fallback rendition.
 */
@UnstableApi
class NativeAbrTrackSelection private constructor(
    definition: ExoTrackSelection.Definition,
    private val access: NativeMediaAccess,
    private val videoIndex: Int,
    private val renderVisitEpoch: Long,
) : BaseTrackSelection(definition.group, definition.tracks, definition.type) {

    class Factory(
        private val access: NativeMediaAccess,
    ) : ExoTrackSelection.Factory {
        override fun createTrackSelections(
            definitions: Array<out ExoTrackSelection.Definition?>,
            bandwidthMeter: BandwidthMeter,
            mediaPeriodId: MediaSource.MediaPeriodId,
            timeline: Timeline,
        ): Array<ExoTrackSelection?> {
            val result = arrayOfNulls<ExoTrackSelection>(definitions.size)
            definitions.forEachIndexed { index, definition ->
                if (definition == null) return@forEachIndexed
                val hasVideo = definition.tracks.any { track ->
                    definition.group.getFormat(track).sampleMimeType?.startsWith("video/") == true
                }
                result[index] = if (definition.tracks.size > 1 && hasVideo) {
                    val identity = requireNativePlaybackIdentity(timeline, mediaPeriodId)
                    NativeAbrTrackSelection(
                        definition,
                        access,
                        identity.videoIndex,
                        identity.renderVisitEpoch,
                    )
                } else {
                    FixedTrackSelection(
                        definition.group,
                        definition.tracks.first(),
                        definition.type,
                    )
                }
            }
            return result
        }
    }

    // BaseTrackSelection requires a valid index during construction. The
    // decision-aware DashChunkSource prevents this placeholder from ever
    // driving a request.
    private var selectedIndex = length - 1

    /** Selects only an exact native decision and never waits or estimates. */
    internal fun selectForLoadPositionUs(loadPositionUs: Long): NativeRepresentationDecision {
        return when (val decision = access.selectedRepresentation(
            videoIndex = videoIndex,
            renderVisitEpoch = renderVisitEpoch,
            nextLoadPositionUs = loadPositionUs,
        )) {
            is NativeRepresentationDecision.Available -> {
                val match = (0 until length).firstOrNull {
                    getFormat(it).id == decision.representationId
                } ?: throw IllegalStateException(
                    "Native representation '${decision.representationId}' is absent from " +
                        "the DASH track group"
                )
                selectedIndex = match
                decision
            }
            NativeRepresentationDecision.Pending,
            NativeRepresentationDecision.EndOfStream,
            NativeRepresentationDecision.Closed -> decision
        }
    }

    /** Used exclusively by a non-media Chunk running on Media3's Loader. */
    @Throws(InterruptedException::class)
    internal fun waitForLoadPositionUs(loadPositionUs: Long): NativeRepresentationDecision =
        access.waitForSelectedRepresentation(
            videoIndex = videoIndex,
            renderVisitEpoch = renderVisitEpoch,
            nextLoadPositionUs = loadPositionUs,
        )

    override fun updateSelectedTrack(
        playbackPositionUs: Long,
        bufferedDurationUs: Long,
        availableDurationUs: Long,
        queue: MutableList<out MediaChunk>,
        mediaChunkIterators: Array<out MediaChunkIterator>,
    ) {
        check(
            selectForLoadPositionUs(playbackPositionUs + bufferedDurationUs) is
                NativeRepresentationDecision.Available
        ) {
            "Native decision-aware DashChunkSource must gate every adaptive load"
        }
    }

    override fun getSelectedIndex(): Int = selectedIndex

    override fun getSelectionReason(): Int = C.SELECTION_REASON_ADAPTIVE

    override fun getSelectionData(): Any = "native-xplayer"

}

internal data class NativePlaybackIdentity(
    val videoIndex: Int,
    val renderVisitEpoch: Long,
)

internal fun nativePlaybackMediaId(videoIndex: Int, renderVisitEpoch: Long): String {
    require(videoIndex >= 0) { "videoIndex must not be negative" }
    require(renderVisitEpoch > 0L) { "renderVisitEpoch must be positive" }
    return "xplayer-video-$videoIndex-epoch-$renderVisitEpoch"
}

internal fun decodeNativePlaybackMediaId(mediaId: String): NativePlaybackIdentity? {
    if (!mediaId.startsWith(MEDIA_ID_PREFIX)) return null
    val encoded = mediaId.removePrefix(MEDIA_ID_PREFIX)
    val separator = encoded.indexOf(MEDIA_ID_EPOCH_SEPARATOR)
    if (separator <= 0) return null
    val videoIndex = encoded.substring(0, separator).toIntOrNull() ?: return null
    val renderVisitEpoch = encoded.substring(
        separator + MEDIA_ID_EPOCH_SEPARATOR.length
    ).toLongOrNull() ?: return null
    if (videoIndex < 0 || renderVisitEpoch <= 0L) return null
    return NativePlaybackIdentity(videoIndex, renderVisitEpoch)
}

@UnstableApi
private fun requireNativePlaybackIdentity(
    timeline: Timeline,
    mediaPeriodId: MediaSource.MediaPeriodId,
): NativePlaybackIdentity {
    val period = timeline.getPeriodByUid(mediaPeriodId.periodUid, Timeline.Period())
    val window = timeline.getWindow(period.windowIndex, Timeline.Window())
    return requireNotNull(decodeNativePlaybackMediaId(window.mediaItem.mediaId)) {
        "DASH MediaItem is missing its native video/visit identity"
    }
}

private const val MEDIA_ID_PREFIX = "xplayer-video-"
private const val MEDIA_ID_EPOCH_SEPARATOR = "-epoch-"
