package com.example.xquicdemo.xplayer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class XPlayerConfigTest {
    private val source = VideoSource(
        mpdUrl = "https://example.test/video/manifest.mpd",
        baseUrl = "https://example.test/video/",
    )

    @Test
    fun allAlgorithmsUseReinjectionTwoInBothModes() {
        PlaybackMode.values().forEach { playback ->
            AlgorithmMode.values().forEach { algorithm ->
                val config = XPlayerConfig(
                    mpdUrl = source.mpdUrl,
                    baseUrl = source.baseUrl,
                    playbackMode = playback,
                    algorithmMode = algorithm,
                    videoSources = listOf(source),
                    reinjection = XPlayerTypes.REINJECTION_DEFAULT,
                    gamoraModelPath = if (algorithm == AlgorithmMode.GAMORA) {
                        "/data/user/0/test/files/gamora/policy_v1.xgp"
                    } else {
                        ""
                    },
                )
                assertEquals(2, config.reinjection)
            }
        }
    }

    @Test
    fun gamoraRequiresNativeActorModel() {
        val error = assertThrows(IllegalArgumentException::class.java) {
            XPlayerConfig(
                mpdUrl = source.mpdUrl,
                baseUrl = source.baseUrl,
                playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
                algorithmMode = AlgorithmMode.GAMORA,
                videoSources = listOf(source),
            )
        }
        assertTrue(error.message.orEmpty().contains("Gamora requires"))
    }

    @Test
    fun referenceSimulationWindowIsFixedAtFifteenAndTen() {
        assertEquals(15, XPlayerTypes.VIDEO_SIZE_DEFAULT)
        assertEquals(10, XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT)
    }

    @Test
    fun smdpKMatchesQoeTestRunner() {
        val config = XPlayerConfig(
            mpdUrl = source.mpdUrl,
            baseUrl = source.baseUrl,
            videoSources = listOf(source),
        )

        assertEquals(3, XPlayerTypes.SMDP_K_DEFAULT)
        assertEquals(3, config.maxInflight)
    }

    @Test
    fun zeroSeedIsPreservedForReferenceGoldenParity() {
        val config = XPlayerConfig(
            mpdUrl = source.mpdUrl,
            baseUrl = source.baseUrl,
            videoSources = listOf(source),
            randSeed = 0,
        )

        assertEquals(0, config.randSeed)
    }

    @Test
    fun seededModeAcceptsTenDistinctSourcesAndRejectsPartialPlaylists() {
        val sources = List(XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT) { index ->
            source.copy(
                mpdUrl = "https://example.test/video-$index/manifest.mpd",
                baseUrl = "https://example.test/video-$index/",
            )
        }
        val config = XPlayerConfig(
            mpdUrl = sources.first().mpdUrl,
            baseUrl = sources.first().baseUrl,
            playbackMode = PlaybackMode.SEEDED_SIMULATION,
            videoSources = sources,
        )
        assertEquals(10, config.videoSources.size)

        val error = assertThrows(IllegalArgumentException::class.java) {
            XPlayerConfig(
                mpdUrl = source.mpdUrl,
                baseUrl = source.baseUrl,
                playbackMode = PlaybackMode.SEEDED_SIMULATION,
                videoSources = listOf(source, source),
            )
        }

        assertTrue(error.message.orEmpty().contains("10 physical"))

        val duplicateError = assertThrows(IllegalArgumentException::class.java) {
            XPlayerConfig(
                mpdUrl = source.mpdUrl,
                baseUrl = source.baseUrl,
                playbackMode = PlaybackMode.SEEDED_SIMULATION,
                videoSources = List(XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT) { source },
            )
        }
        assertTrue(duplicateError.message.orEmpty().contains("distinct MPD"))
    }

    @Test(expected = IllegalArgumentException::class)
    fun chorusOrAnotherReinjectionModeCannotLeakIntoClientConfig() {
        XPlayerConfig(
            mpdUrl = source.mpdUrl,
            baseUrl = source.baseUrl,
            videoSources = listOf(source),
            reinjection = 1,
        )
    }

    @Test
    fun interactiveModeRejectsSourcesOnDifferentNetworkAuthorities() {
        val second = VideoSource(
            mpdUrl = "https://cdn.example.test/other/manifest.mpd",
            baseUrl = "https://cdn.example.test/other/",
        )

        val error = assertThrows(IllegalArgumentException::class.java) {
            XPlayerConfig(
                mpdUrl = source.mpdUrl,
                baseUrl = source.baseUrl,
                playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
                videoSources = listOf(source, second),
            )
        }

        assertTrue(error.message.orEmpty().contains("one HTTP/3 connection"))
    }

    @Test
    fun interactiveModeAllowsDistinctSourcesOnTheSameAuthority() {
        val second = VideoSource(
            mpdUrl = "https://example.test/other/manifest.mpd",
            baseUrl = "https://example.test/other/",
            headers = mapOf("tenantId" to "other"),
        )
        val config = XPlayerConfig(
            mpdUrl = source.mpdUrl,
            baseUrl = source.baseUrl,
            playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
            algorithmMode = AlgorithmMode.AMPHI,
            videoSources = listOf(source, second),
        )

        assertEquals(2, config.videoSources.size)
        assertEquals("https://example.test:443", nativeNetworkAuthorityOrNull(source.mpdUrl))
    }
}
