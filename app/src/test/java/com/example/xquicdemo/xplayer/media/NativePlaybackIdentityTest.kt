package com.example.xquicdemo.xplayer.media

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertNotEquals
import org.junit.Test

class NativePlaybackIdentityTest {
    @Test
    fun mediaIdentityPinsEachTrackSelectionToItsOwnVideoAndEpoch() {
        val oldMediaId = nativePlaybackMediaId(videoIndex = 1, renderVisitEpoch = 7L)
        val newMediaId = nativePlaybackMediaId(videoIndex = 2, renderVisitEpoch = 8L)

        assertNotEquals(oldMediaId, newMediaId)
        assertEquals(NativePlaybackIdentity(1, 7L), decodeNativePlaybackMediaId(oldMediaId))
        assertEquals(NativePlaybackIdentity(2, 8L), decodeNativePlaybackMediaId(newMediaId))
    }

    @Test
    fun malformedOrUnscopedMediaIdentityIsRejected() {
        assertNull(decodeNativePlaybackMediaId("https://example.test/video.mpd"))
        assertNull(decodeNativePlaybackMediaId("xplayer-video--1-epoch-2"))
        assertNull(decodeNativePlaybackMediaId("xplayer-video-1-epoch-0"))
        assertNull(decodeNativePlaybackMediaId("xplayer-video-1-epoch-not-a-number"))
    }
}
