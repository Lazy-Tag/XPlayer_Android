package com.example.xquicdemo.xplayer

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class XPlayerPlaylistTest {
    private val catalogText: String
        get() = File("../scripts/catalog/xplayer_playlist_4k.json").readText()
    private val standardCatalogText: String
        get() = File("../scripts/catalog/xplayer_playlist.json").readText()

    @Test
    fun serverCatalogBuildsTenDistinctSameAuthoritySources() {
        val playlist = XPlayerPlaylistParser.parse(
            catalogText,
            "https://192.0.2.10/v1/xplayer/feed-4k",
        )
        val sources = playlist.toPlayedVideoSources(mapOf("tenantId" to "test-tenant"))

        assertEquals("blender-open-movies-4k-30s-v1", playlist.playlistId)
        assertEquals(10, playlist.videos.size)
        assertEquals(6, playlist.maxRepresentationCount)
        assertEquals(List(10) { 6 },
            playlist.videos.map { it.representations.size })
        assertTrue(playlist.videos.all {
            it.representations.any { rep -> rep.resolution == "4k" }
        })
        val charge = playlist.videos.single { it.id == "charge" }
        assertEquals(listOf("360p", "480p", "720p", "1080p", "2k", "4k"),
            charge.representations.map { it.resolution })
        assertEquals(14_000_000, charge.representations.last().bandwidth)
        assertEquals(15, playlist.chunkCount)
        assertEquals(
            XPlayerPlaylistAudioRepresentation(
                id = "a0_128k",
                bandwidth = 128_000,
                codecs = "mp4a.40.2",
                sampleRate = 48_000,
                channels = 2,
            ),
            playlist.audioRepresentation,
        )
        assertEquals(10, sources.map(VideoSource::mpdUrl).distinct().size)
        assertEquals("daily-dweebs", sources.first().id)
        assertEquals("The Daily Dweebs", sources.first().title)
        assertTrue(sources.all {
            it.mpdUrl.startsWith("https://192.0.2.10/resource-4k/videos/")
        })
        assertEquals(
            1,
            sources.mapNotNull { nativeNetworkAuthorityOrNull(it.mpdUrl) }.distinct().size,
        )
    }

    @Test
    fun standardServerCatalogUsesOneExactBbbLadderAcrossTenVideos() {
        val playlist = XPlayerPlaylistParser.parse(
            standardCatalogText,
            "https://192.0.2.10/v1/xplayer/feed",
        )
        val expected = listOf(
            300_000, 750_000, 1_200_000, 1_850_000, 2_850_000, 4_300_000,
        )

        assertEquals(10, playlist.videos.size)
        assertEquals(6, playlist.maxRepresentationCount)
        assertTrue(playlist.videos.all { video ->
            video.representations.map { it.bandwidth } == expected
        })
        assertTrue(playlist.videos.all { video ->
            video.representations.map { it.resolution } ==
                listOf("180p", "360p", "432p", "576p", "720p", "720p")
        })
    }

    @Test
    fun feedUsesQuicOnlyWhenItSucceeds() {
        val order = mutableListOf<String>()
        var now = 100L
        val loader = XPlayerPlaylistLoader(
            endpoint = "https://192.0.2.10/v1/xplayer/feed",
            quicFetcher = PlaylistBodyFetcher { _, _ ->
                order += "quic"
                now = 145L
                catalogText.toByteArray()
            },
            monotonicNowMs = { now },
            testing = Unit,
        )

        val loaded = loader.load()

        assertEquals(listOf("quic"), order)
        assertEquals(XPlayerPlaylistOrigin.QUIC, loaded.origin)
        assertEquals(45L, loaded.quicAttemptDurationMs)
    }

    @Test
    fun quicFeedFailureIsPropagatedWithoutTcpFallbackAndApkHasNoMpdCatalog() {
        val order = mutableListOf<String>()
        var now = 1_000L
        val loader = XPlayerPlaylistLoader(
            endpoint = "https://192.0.2.10/v1/xplayer/feed",
            quicFetcher = PlaylistBodyFetcher { _, _ ->
                order += "quic"
                now = 1_250L
                throw java.io.IOException("UDP unavailable")
            },
            monotonicNowMs = { now },
            testing = Unit,
        )

        val failure = assertThrows(java.io.IOException::class.java) { loader.load() }

        assertEquals("UDP unavailable", failure.message)
        assertEquals(listOf("quic"), order)
        assertFalse(File("src/main/assets/xplayer_playlist.json").exists())
    }

    @Test
    fun traversalAndShortPlaylistsAreRejectedBeforeNativeStart() {
        val traversal = JSONObject(catalogText)
        traversal.getJSONArray("videos").getJSONObject(0)
            .put("mpdPath", "videos/../secret/manifest.mpd")
        assertThrows(IllegalArgumentException::class.java) {
            XPlayerPlaylistParser.parse(
                traversal.toString(),
                "https://192.0.2.10/v1/xplayer/feed",
            )
        }

        val tooShort = JSONObject(catalogText)
        val original = tooShort.getJSONArray("videos")
        val shortened = org.json.JSONArray()
        repeat(9) { shortened.put(original.getJSONObject(it)) }
        tooShort.put("videos", shortened)
        assertThrows(IllegalArgumentException::class.java) {
            XPlayerPlaylistParser.parse(
                tooShort.toString(),
                "https://192.0.2.10/v1/xplayer/feed",
            )
        }
    }

    @Test
    fun missingOrAdaptiveAudioContractIsRejectedBeforeNativeStart() {
        val missing = JSONObject(catalogText)
        missing.remove("audioRepresentation")
        assertThrows(org.json.JSONException::class.java) {
            XPlayerPlaylistParser.parse(
                missing.toString(),
                "https://192.0.2.10/v1/xplayer/feed",
            )
        }

        val adaptive = JSONObject(catalogText)
        adaptive.getJSONObject("audioRepresentation").put("bandwidth", 192_000)
        assertThrows(IllegalArgumentException::class.java) {
            XPlayerPlaylistParser.parse(
                adaptive.toString(),
                "https://192.0.2.10/v1/xplayer/feed",
            )
        }
    }

    @Test
    fun perVideoLaddersRejectMoreThanSixInvalidClassesAndNonAscendingRates() {
        val tooMany = JSONObject(catalogText)
        val sourceReps = tooMany.getJSONArray("videos").getJSONObject(0)
            .getJSONArray("representations")
        sourceReps.put(JSONObject(sourceReps.getJSONObject(0).toString())
            .put("id", "v5_extra")
            .put("resolution", "2k")
            .put("bandwidth", 8_000_000)
            .put("width", 2560)
            .put("height", 1440)
            .put("codecs", "avc1.4D4032"))
        sourceReps.put(JSONObject(sourceReps.getJSONObject(0).toString())
            .put("id", "v6_extra")
            .put("resolution", "4k")
            .put("bandwidth", 14_000_000)
            .put("width", 3840)
            .put("height", 2160)
            .put("codecs", "avc1.4D4033"))
        assertThrows(IllegalArgumentException::class.java) {
            XPlayerPlaylistParser.parse(
                tooMany.toString(),
                "https://192.0.2.10/v1/xplayer/feed",
            )
        }

        val invalidClass = JSONObject(catalogText)
        invalidClass.getJSONArray("videos").getJSONObject(0)
            .getJSONArray("representations").getJSONObject(0)
            .put("resolution", "900p")
        assertThrows(IllegalArgumentException::class.java) {
            XPlayerPlaylistParser.parse(
                invalidClass.toString(),
                "https://192.0.2.10/v1/xplayer/feed",
            )
        }

        val descending = JSONObject(catalogText)
        descending.getJSONArray("videos").getJSONObject(0)
            .getJSONArray("representations").getJSONObject(1)
            .put("bandwidth", 400_000)
        assertThrows(IllegalArgumentException::class.java) {
            XPlayerPlaylistParser.parse(
                descending.toString(),
                "https://192.0.2.10/v1/xplayer/feed",
            )
        }

        val standardFeed = JSONObject(catalogText)
        val original = standardFeed.getJSONArray("videos").getJSONObject(0)
            .getJSONArray("representations")
        val without4k = org.json.JSONArray()
        repeat(original.length() - 1) { without4k.put(original.getJSONObject(it)) }
        standardFeed.getJSONArray("videos").getJSONObject(0)
            .put("representations", without4k)

        val parsedStandard = XPlayerPlaylistParser.parse(
            standardFeed.toString(),
            "https://192.0.2.10/v1/xplayer/feed",
        )
        assertEquals(5, parsedStandard.videos.first().representations.size)
        assertThrows(IllegalArgumentException::class.java) {
            parsedStandard.requireEveryVideoHasFourK()
        }
    }

    @Test
    fun fixedBbbLadderAcceptsReferenceDimensionsAndTwo720pActions() {
        val fixed = org.json.JSONArray(
            """[
              {"id":"v0","resolution":"180p","bandwidth":300000,
               "codecs":"avc1.4D4028","width":320,"height":180},
              {"id":"v1","resolution":"360p","bandwidth":750000,
               "codecs":"avc1.4D4028","width":640,"height":360},
              {"id":"v2","resolution":"432p","bandwidth":1200000,
               "codecs":"avc1.4D4028","width":768,"height":432},
              {"id":"v3","resolution":"576p","bandwidth":1850000,
               "codecs":"avc1.4D4028","width":1024,"height":576},
              {"id":"v4","resolution":"720p","bandwidth":2850000,
               "codecs":"avc1.4D4028","width":1280,"height":720},
              {"id":"v5","resolution":"720p","bandwidth":4300000,
               "codecs":"avc1.4D4028","width":1280,"height":720}
            ]""",
        )
        val standard = JSONObject(catalogText)
        val videos = standard.getJSONArray("videos")
        repeat(videos.length()) { index ->
            videos.getJSONObject(index).put(
                "representations",
                org.json.JSONArray(fixed.toString()),
            )
        }

        val parsed = XPlayerPlaylistParser.parse(
            standard.toString(),
            "https://192.0.2.10/v1/xplayer/feed",
        )

        assertEquals(List(10) { 6 }, parsed.videos.map { it.representations.size })
        assertTrue(parsed.videos.all { video ->
            video.representations.map { it.bandwidth } ==
                listOf(300_000, 750_000, 1_200_000, 1_850_000, 2_850_000, 4_300_000)
        })
        assertEquals(listOf("720p", "720p"),
            parsed.videos.first().representations.takeLast(2).map { it.resolution })
    }

    @Test
    fun mediaBaseComesOnlyFromTheFeedAndCannotEscapeItsAuthority() {
        val maliciousPath = JSONObject(catalogText).put("mediaBasePath", "/../secret/")
        assertThrows(IllegalArgumentException::class.java) {
            XPlayerPlaylistParser.parse(
                maliciousPath.toString(),
                "https://192.0.2.10/v1/xplayer/feed",
            )
        }
        assertThrows(IllegalArgumentException::class.java) {
            XPlayerPlaylistParser.parse(
                catalogText,
                "https://user:secret@192.0.2.10/v1/xplayer/feed",
            )
        }
    }

    @Test
    fun appEmbedsOnlyAnOpaqueFeedEndpointNotAManifestCatalog() {
        val gradle = File("build.gradle").readText()
        assertTrue(gradle.contains("XPLAYER_FEED_ENDPOINT"))
        assertTrue(gradle.contains("XPLAYER_4K_FEED_ENDPOINT"))
        assertTrue(gradle.contains("/v1/xplayer/feed"))
        assertTrue(gradle.contains("/v1/xplayer/feed-4k"))
        assertFalse(gradle.contains("XPLAYER_MEDIA_BASE_URL"))
        assertFalse(gradle.contains("XPLAYER_PLAYLIST_URL"))
        assertFalse(gradle.contains("manifest.mpd"))
        assertFalse(File("src/main/assets/xplayer_playlist.json").exists())
    }
}
