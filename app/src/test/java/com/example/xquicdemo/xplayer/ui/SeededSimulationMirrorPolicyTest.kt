package com.example.xquicdemo.xplayer.ui

import com.example.xquicdemo.xplayer.nativebridge.NativePlayerEvent
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

class SeededSimulationMirrorPolicyTest {
    @Test
    fun nativeVideoChangeOpensExactLogicalVideoWithoutNativeCommand() {
        val result = plan(snapshot(video = 3, epoch = 1, played = 1.25))
        assertEquals(
            SeededSimulationMirrorPolicy.PositionAction.Open(3, 1, 1_250),
            result.positionAction,
        )
        assertEquals(
            "auto-switch must not replace the decoder SurfaceView",
            0,
            result.surfacePageIndex,
        )
        assertTrue(result.shouldPlay)
    }

    @Test
    fun smallDriftDoesNothingAndLargeDriftSeeksLocally() {
        val small = plan(snapshot(video = 0, epoch = 1, played = 1.5), positionMs = 1_000)
        assertSame(SeededSimulationMirrorPolicy.PositionAction.None, small.positionAction)

        val large = plan(snapshot(video = 0, epoch = 1, played = 2.0), positionMs = 1_000)
        assertEquals(
            SeededSimulationMirrorPolicy.PositionAction.Seek(2_000),
            large.positionAction,
        )
    }

    @Test
    fun largeDriftWhileRendererIsBufferingDoesNotCancelIncrementalLoads() {
        val result = plan(
            snapshot(video = 0, epoch = 1, played = 8.0),
            positionMs = 0,
            rendererReadyForDriftCorrection = false,
        )

        assertSame(SeededSimulationMirrorPolicy.PositionAction.None, result.positionAction)
        assertTrue(result.shouldPlay)
    }

    @Test
    fun bufferingBackgroundAndCompletionPauseOnlyTheMirror() {
        assertFalse(plan(snapshot(buffering = true)).shouldPlay)
        assertFalse(plan(snapshot(), foreground = false).shouldPlay)
        assertFalse(plan(snapshot(), completed = true).shouldPlay)
    }

    private fun plan(
        event: NativePlayerEvent.Playback,
        positionMs: Long = 0,
        foreground: Boolean = true,
        completed: Boolean = false,
        rendererReadyForDriftCorrection: Boolean = true,
    ) = SeededSimulationMirrorPolicy.plan(
        activeVideoIndex = 0,
        activeVisitEpoch = 1,
        rendererPositionMs = positionMs,
        snapshot = event,
        foreground = foreground,
        completed = completed,
        rendererReadyForDriftCorrection = rendererReadyForDriftCorrection,
        driftCorrectionMs = 750,
    )

    private fun snapshot(
        video: Int = 0,
        epoch: Long = 1,
        played: Double = 0.0,
        buffering: Boolean = false,
    ) = NativePlayerEvent.Playback(
        videoIndex = video,
        visitEpoch = epoch,
        playedTimeSec = played,
        bufferedTimeSec = 0.0,
        rebufferingTimeSec = 0.0,
        representationIndex = 0,
        chunkIndex = 0,
        consumedIndex = -1,
        transIndex = 0,
        buffering = buffering,
        paused = false,
    )
}
