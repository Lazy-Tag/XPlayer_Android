package com.example.xquicdemo.xplayer.nativebridge

import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Test

class InteractiveVisitStateTest {
    @Test
    fun failedNavigationDoesNotPublishCandidateVideoOrEpoch() {
        val state = InteractiveVisitState()

        assertThrows(IllegalStateException::class.java) {
            state.navigate(targetVideoIndex = 3) { transition ->
                assertEquals(0, transition.fromVideoIndex)
                assertEquals(3, transition.targetVideoIndex)
                assertEquals(2L, transition.nextVisitEpoch)
                assertEquals(InteractiveVisitIdentity(0, 1L), state.snapshot())
                throw IllegalStateException("native rejected navigation")
            }
        }

        assertEquals(InteractiveVisitIdentity(0, 1L), state.snapshot())
        assertEquals(2L, state.navigate(targetVideoIndex = 3) { })
        assertEquals(InteractiveVisitIdentity(3, 2L), state.snapshot())
    }

    @Test
    fun failedSeekDoesNotPublishCandidateEpoch() {
        val state = InteractiveVisitState(initialVideoIndex = 2, initialVisitEpoch = 7L)

        assertThrows(IllegalArgumentException::class.java) {
            state.seek { transition ->
                assertEquals(2, transition.videoIndex)
                assertEquals(8L, transition.nextVisitEpoch)
                assertEquals(InteractiveVisitIdentity(2, 7L), state.snapshot())
                throw IllegalArgumentException("native rejected seek")
            }
        }

        assertEquals(InteractiveVisitIdentity(2, 7L), state.snapshot())
        assertEquals(8L, state.seek { })
        assertEquals(InteractiveVisitIdentity(2, 8L), state.snapshot())
    }
}
