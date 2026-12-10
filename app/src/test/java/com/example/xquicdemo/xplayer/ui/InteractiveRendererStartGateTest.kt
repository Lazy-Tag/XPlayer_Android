package com.example.xquicdemo.xplayer.ui

import com.example.xquicdemo.xplayer.PlaybackMode
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class InteractiveRendererStartGateTest {
    @Test
    fun metadataAndInitialDecisionStartRendererExactlyOnceInForeground() {
        val gate = InteractiveRendererStartGate(
            playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
            initiallyForeground = true,
        )

        assertFalse(gate.onMetadataReady())
        assertTrue(gate.onInitialDecisionReady())
        assertFalse(gate.onMetadataReady())
        assertFalse(gate.onInitialDecisionReady())
        assertFalse(gate.onForegroundChanged(false))
        assertFalse(gate.onForegroundChanged(true))
    }

    @Test
    fun metadataInBackgroundDefersRendererUntilForeground() {
        val gate = InteractiveRendererStartGate(
            playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
            initiallyForeground = false,
        )

        assertFalse(gate.onInitialDecisionReady())
        assertFalse(gate.onMetadataReady())
        assertTrue(gate.onForegroundChanged(true))
        assertFalse(gate.onForegroundChanged(true))
    }

    @Test
    fun simulationStartsVisualMirrorOnceNativeDataIsReady() {
        val gate = InteractiveRendererStartGate(
            playbackMode = PlaybackMode.SEEDED_SIMULATION,
            initiallyForeground = true,
        )

        assertFalse(gate.onMetadataReady())
        assertTrue(gate.onInitialDecisionReady())
        assertFalse(gate.onInitialDecisionReady())
    }
}
