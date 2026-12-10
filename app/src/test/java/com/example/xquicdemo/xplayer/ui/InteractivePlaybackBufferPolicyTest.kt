package com.example.xquicdemo.xplayer.ui

import org.junit.Assert.assertTrue
import org.junit.Test

class InteractivePlaybackBufferPolicyTest {
    @Test
    fun oneTwoSecondNativeChunkCanStartAndResumePlayback() {
        val nativeChunkDurationMs = 2_000

        assertTrue(InteractivePlaybackBufferPolicy.MIN_BUFFER_MS < nativeChunkDurationMs)
        assertTrue(InteractivePlaybackBufferPolicy.BUFFER_FOR_PLAYBACK_MS < nativeChunkDurationMs)
        assertTrue(InteractivePlaybackBufferPolicy.BUFFER_AFTER_REBUFFER_MS < nativeChunkDurationMs)
        assertTrue(
            InteractivePlaybackBufferPolicy.BUFFER_FOR_PLAYBACK_MS <=
                InteractivePlaybackBufferPolicy.MIN_BUFFER_MS
        )
        assertTrue(
            InteractivePlaybackBufferPolicy.BUFFER_AFTER_REBUFFER_MS <=
                InteractivePlaybackBufferPolicy.MIN_BUFFER_MS
        )
        assertTrue(
            InteractivePlaybackBufferPolicy.MIN_BUFFER_MS <=
                InteractivePlaybackBufferPolicy.MAX_BUFFER_MS
        )
    }
}
