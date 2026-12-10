package com.example.xquicdemo.xplayer.ui

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class InteractiveGestureReducerTest {
    @Test
    fun rapidSwipeUsesNewEpochAndBackNavigationRestoresPosition() {
        val reducer = InteractiveGestureReducer(videoCount = 4)
        val first = reducer.reduce(
            InteractiveGestureReducer.Input.PageSelected(1, leavingPositionMs = 1_250)
        ).single() as InteractiveGestureReducer.Command.Navigate
        val second = reducer.reduce(
            InteractiveGestureReducer.Input.PageSelected(2, leavingPositionMs = 800)
        ).single() as InteractiveGestureReducer.Command.Navigate
        reducer.reduce(InteractiveGestureReducer.Input.Position(2_400))
        val back = reducer.reduce(
            InteractiveGestureReducer.Input.PageSelected(1, leavingPositionMs = 2_400)
        ).single() as InteractiveGestureReducer.Command.Navigate

        assertEquals(2L, first.visitEpoch)
        assertEquals(3L, second.visitEpoch)
        assertEquals(4L, back.visitEpoch)
        assertEquals(1, back.toVideoIndex)
        assertEquals(800L, back.restoredPositionMs)
        assertEquals(2_400L, reducer.savedPositionMs(2))
    }

    @Test
    fun pauseSeekHoldAndForegroundAreDistinctStateTransitions() {
        val reducer = InteractiveGestureReducer(videoCount = 2)
        reducer.reduce(InteractiveGestureReducer.Input.Position(5_000))

        val pause = reducer.reduce(InteractiveGestureReducer.Input.Tap).single()
        assertTrue(pause is InteractiveGestureReducer.Command.Pause)
        assertFalse(reducer.playing)

        val seek = reducer.reduce(InteractiveGestureReducer.Input.Seek(9_000)).single()
            as InteractiveGestureReducer.Command.Seek
        assertEquals(2L, seek.visitEpoch)
        assertEquals(9_000L, seek.positionMs)

        val resume = reducer.reduce(InteractiveGestureReducer.Input.Tap).single()
        assertTrue(resume is InteractiveGestureReducer.Command.Resume)
        val speedUp = reducer.reduce(InteractiveGestureReducer.Input.HoldStarted).single()
            as InteractiveGestureReducer.Command.SetSpeed
        val speedNormal = reducer.reduce(InteractiveGestureReducer.Input.HoldEnded).single()
            as InteractiveGestureReducer.Command.SetSpeed
        assertEquals(2f, speedUp.speed)
        assertEquals(1f, speedNormal.speed)

        val background = reducer.reduce(InteractiveGestureReducer.Input.Background).single()
            as InteractiveGestureReducer.Command.ForegroundChanged
        val foreground = reducer.reduce(InteractiveGestureReducer.Input.Foreground).single()
            as InteractiveGestureReducer.Command.ForegroundChanged
        assertFalse(background.foreground)
        assertTrue(foreground.foreground)
        assertTrue(foreground.resumeRenderer)
        assertTrue(reducer.playing)
    }

    @Test
    fun userPausedPlayerDoesNotResumeAfterBackground() {
        val reducer = InteractiveGestureReducer(videoCount = 1)
        reducer.reduce(InteractiveGestureReducer.Input.Tap)
        reducer.reduce(InteractiveGestureReducer.Input.Background)
        val foreground = reducer.reduce(InteractiveGestureReducer.Input.Foreground).single()
            as InteractiveGestureReducer.Command.ForegroundChanged

        assertFalse(foreground.resumeRenderer)
        assertFalse(reducer.playing)
    }
}
