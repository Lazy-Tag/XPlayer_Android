package com.example.xquicdemo.xplayer.ui

import com.example.xquicdemo.xplayer.nativebridge.NativePlayerEvent
import kotlin.math.abs

/** Pure synchronization policy for the read-only Seeded Media3 mirror. */
internal object SeededSimulationMirrorPolicy {
    sealed class PositionAction {
        data class Open(
            val videoIndex: Int,
            val visitEpoch: Long,
            val positionMs: Long,
        ) : PositionAction()

        data class Seek(val positionMs: Long) : PositionAction()
        object None : PositionAction()
    }

    data class Result(
        val positionAction: PositionAction,
        val shouldPlay: Boolean,
        /**
         * Seeded auto-switches can happen only a few hundred milliseconds
         * apart. Keep one visible PlayerView/Surface for the whole run rather
         * than moving the decoder between ViewPager pages on every switch.
         */
        val surfacePageIndex: Int = STABLE_SURFACE_PAGE_INDEX,
    )

    fun plan(
        activeVideoIndex: Int,
        activeVisitEpoch: Long,
        rendererPositionMs: Long,
        snapshot: NativePlayerEvent.Playback,
        foreground: Boolean,
        completed: Boolean,
        rendererReadyForDriftCorrection: Boolean,
        driftCorrectionMs: Long,
    ): Result {
        require(driftCorrectionMs > 0L)
        val epoch = snapshot.visitEpoch?.takeIf { it > 0L } ?: 1L
        val positionMs = if (snapshot.playedTimeSec.isFinite() &&
            snapshot.playedTimeSec > 0.0
        ) {
            (snapshot.playedTimeSec * 1_000.0).toLong()
        } else 0L
        val action = when {
            snapshot.videoIndex != activeVideoIndex || epoch != activeVisitEpoch ->
                PositionAction.Open(snapshot.videoIndex, epoch, positionMs)
            rendererReadyForDriftCorrection &&
                abs(rendererPositionMs - positionMs) >= driftCorrectionMs ->
                PositionAction.Seek(positionMs)
            else -> PositionAction.None
        }
        return Result(
            positionAction = action,
            shouldPlay = foreground && !completed && snapshot.buffering != true &&
                snapshot.paused != true,
        )
    }

    const val STABLE_SURFACE_PAGE_INDEX = 0
}
