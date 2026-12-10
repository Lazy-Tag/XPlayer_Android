package com.example.xquicdemo.xplayer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Test

class XPlayerFeedEndpointTest {
    @Test
    fun defaultHttpsPortIsShownExplicitlyAndRoundTrips() {
        val parsed = XPlayerFeedEndpoint.fromUrl(
            "https://203.0.113.10/v1/xplayer/feed",
        )

        assertEquals("203.0.113.10:443", parsed.serverAuthority)
        assertEquals("/v1/xplayer/feed", parsed.playlistPath)
        assertEquals(
            "https://203.0.113.10:443/v1/xplayer/feed",
            parsed.url,
        )
    }

    @Test
    fun customHostPortAndPathProduceOneHttpsFeedEndpoint() {
        val configured = XPlayerFeedEndpoint.build(
            serverAuthority = "media.example.test:9443",
            playlistPath = "/experiment/feed.json",
        )

        assertEquals("media.example.test:9443", configured.serverAuthority)
        assertEquals("/experiment/feed.json", configured.playlistPath)
        assertEquals(
            "https://media.example.test:9443/experiment/feed.json",
            configured.url,
        )
    }

    @Test
    fun unsafeOrAmbiguousInputsAreRejected() {
        listOf(
            "https://media.example.test:443" to "/v1/xplayer/feed",
            "user@media.example.test:443" to "/v1/xplayer/feed",
            "media.example.test:0" to "/v1/xplayer/feed",
            "media.example.test:443/path" to "/v1/xplayer/feed",
            "media.example.test:443" to "v1/xplayer/feed",
            "media.example.test:443" to "//other.example/feed",
            "media.example.test:443" to "/v1/../private/feed",
            "media.example.test:443" to "/v1/xplayer/feed?token=secret",
        ).forEach { (server, path) ->
            assertThrows("$server $path", IllegalArgumentException::class.java) {
                XPlayerFeedEndpoint.build(server, path)
            }
        }
    }
}
