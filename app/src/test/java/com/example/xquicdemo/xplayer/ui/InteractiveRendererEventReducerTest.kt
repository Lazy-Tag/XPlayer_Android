package com.example.xquicdemo.xplayer.ui

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class InteractiveRendererEventReducerTest {
    @Test
    fun navigationReemitsBufferingStartWhenMedia3StaysBuffering() {
        val reducer = InteractiveRendererEventReducer()

        assertEquals(
            listOf(InteractiveRendererEventReducer.Command.BUFFERING_START),
            reducer.reduce(InteractiveRendererEventReducer.Input.BufferingChanged(true)),
        )
        reducer.reduce(InteractiveRendererEventReducer.Input.NavigationCommitted)

        assertEquals(
            listOf(InteractiveRendererEventReducer.Command.BUFFERING_START),
            reducer.reduce(InteractiveRendererEventReducer.Input.BufferingChanged(true)),
        )
        assertTrue(
            reducer.reduce(InteractiveRendererEventReducer.Input.BufferingChanged(true)).isEmpty()
        )
    }

    @Test
    fun navigationDoesNotEmitLateBufferingEndForSettledOldVisit() {
        val reducer = InteractiveRendererEventReducer()
        reducer.reduce(InteractiveRendererEventReducer.Input.BufferingChanged(true))

        assertTrue(
            reducer.reduce(InteractiveRendererEventReducer.Input.NavigationCommitted).isEmpty()
        )
        assertTrue(
            reducer.reduce(InteractiveRendererEventReducer.Input.BufferingChanged(false)).isEmpty()
        )
    }

    @Test
    fun seekPreservesVisitFirstFrameAndBufferingState() {
        val reducer = InteractiveRendererEventReducer()
        assertEquals(
            listOf(InteractiveRendererEventReducer.Command.FIRST_FRAME),
            reducer.reduce(InteractiveRendererEventReducer.Input.FirstFrameRendered),
        )
        assertEquals(
            listOf(InteractiveRendererEventReducer.Command.BUFFERING_START),
            reducer.reduce(InteractiveRendererEventReducer.Input.BufferingChanged(true)),
        )

        assertTrue(reducer.reduce(InteractiveRendererEventReducer.Input.SeekCommitted).isEmpty())
        assertTrue(
            reducer.reduce(InteractiveRendererEventReducer.Input.BufferingChanged(true)).isEmpty()
        )
        assertTrue(
            reducer.reduce(InteractiveRendererEventReducer.Input.FirstFrameRendered).isEmpty()
        )
        assertEquals(
            listOf(InteractiveRendererEventReducer.Command.BUFFERING_END),
            reducer.reduce(InteractiveRendererEventReducer.Input.BufferingChanged(false)),
        )
    }

    @Test
    fun navigationStartsAnewFirstFrameVisit() {
        val reducer = InteractiveRendererEventReducer()
        reducer.reduce(InteractiveRendererEventReducer.Input.FirstFrameRendered)
        reducer.reduce(InteractiveRendererEventReducer.Input.NavigationCommitted)

        assertEquals(
            listOf(InteractiveRendererEventReducer.Command.FIRST_FRAME),
            reducer.reduce(InteractiveRendererEventReducer.Input.FirstFrameRendered),
        )
    }
}
