package com.example.xquicdemo.xplayer.diagnostics

import com.example.xquicdemo.xplayer.AlgorithmMode
import com.example.xquicdemo.xplayer.PlaybackMode
import com.example.xquicdemo.xplayer.StreamScheduler
import com.example.xquicdemo.xplayer.VideoSource
import com.example.xquicdemo.xplayer.XPlayerConfig
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class XPlayerDiagnosticLogTest {

    @Test
    fun configSummaryNeverContainsHeadersCredentialsOrUriTokens() {
        val secret = "DO_NOT_LOG_4f67b29"
        val mpdUrl = "https://user:$secret@example.com/private/$secret/video.mpd?token=$secret"
        val baseUrl = "https://example.com/private/$secret/?access_token=$secret"
        val config = XPlayerConfig(
            mpdUrl = mpdUrl,
            baseUrl = baseUrl,
            tenantId = "tenant-$secret",
            clientId = "client-$secret",
            playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
            algorithmMode = AlgorithmMode.AMPHI,
            videoSources = listOf(
                VideoSource(
                    mpdUrl = mpdUrl,
                    baseUrl = baseUrl,
                    headers = mapOf(
                        "Authorization" to "Bearer $secret",
                        "tenantId" to "tenant-$secret",
                        "clientId" to "client-$secret",
                    ),
                )
            ),
            reinjection = 2,
            videoSize = 15,
            randSeed = 0,
            streamScheduler = StreamScheduler.VIDEO_FIRST,
            switchModelsPath = "/data/user/0/app/files/switch_models",
        )

        val message = XPlayerDiagnosticLog.config(17L, config)

        assertTrue(message.startsWith("event=config "))
        assertTrue(message.contains("session=17"))
        assertTrue(message.contains("sources=\"https://example.com:443#"))
        assertTrue(message.contains("headerEntryCount=3"))
        assertFalse(message.contains(secret))
        assertFalse(message.contains("Authorization"))
        assertFalse(message.contains("tenantId"))
        assertFalse(message.contains("clientId"))
        assertFalse(message.contains("user:"))
        assertFalse(message.contains("/private/"))
        assertFalse(message.contains("?token="))
    }

    @Test
    fun redactionCoversHeadersTenantClientBearerAndEmbeddedUrls() {
        val secret = "secret-value-987"
        val raw = "Authorization: Basic $secret\n" +
            "Cookie: session=$secret; preference=$secret\n" +
            "tenantId=$secret client-id: '$secret' " +
            "{\"access_token\":\"$secret\"}\n" +
            "https://user:$secret@example.com/path/$secret?q=$secret\nnext"

        val redacted = XPlayerDiagnosticLog.redactText(raw)

        assertFalse(redacted.contains(secret))
        assertFalse(redacted.contains("user:"))
        assertFalse(redacted.contains("/path/"))
        assertFalse(redacted.contains("?q="))
        assertFalse(redacted.contains('\n'))
        assertTrue(redacted.contains("<redacted>"))
        assertTrue(redacted.contains("<sensitive-header:redacted>"))
        assertTrue(redacted.contains("https://example.com:443#"))
    }

    @Test
    fun sourceFingerprintIsStableButDoesNotExposeSource() {
        val first = XPlayerDiagnosticLog.safeSource("https://example.com/a.mpd?token=one")
        val repeated = XPlayerDiagnosticLog.safeSource("https://example.com/a.mpd?token=one")
        val second = XPlayerDiagnosticLog.safeSource("https://example.com/a.mpd?token=two")

        assertEquals(first, repeated)
        assertNotEquals(first, second)
        assertTrue(first.startsWith("https://example.com:443#"))
        assertFalse(first.contains("token"))
        assertFalse(first.contains("one"))
    }

    @Test
    fun structuredEventIsSingleLineAndEscapesValues() {
        val message = XPlayerDiagnosticLog.event(
            "media state",
            "value with spaces" to "first\nsecond\t\"quoted\"",
        )

        assertTrue(message.startsWith("event=media_state value_with_spaces=\""))
        assertFalse(message.contains('\n'))
        assertFalse(message.contains('\t'))
        assertTrue(message.contains("\\n"))
        assertTrue(message.contains("\\t"))
        assertTrue(message.contains("\\\"quoted\\\""))
    }

    @Test
    fun changeAndIntervalGatesSuppressOnlyDuplicatesWithinTheirWindow() {
        val changeGate = DiagnosticChangeGate()
        assertTrue(changeGate.shouldLog("state", "BUFFERING"))
        assertFalse(changeGate.shouldLog("state", "BUFFERING"))
        assertTrue(changeGate.shouldLog("state", "READY"))
        changeGate.clear()
        assertTrue(changeGate.shouldLog("state", "READY"))

        val intervalGate = DiagnosticIntervalGate(2_000L)
        assertTrue(intervalGate.shouldLog("download", 10_000L))
        assertFalse(intervalGate.shouldLog("download", 11_999L))
        assertTrue(intervalGate.shouldLog("download", 12_000L))
        // A monotonic clock reset must not suppress diagnostics forever.
        assertTrue(intervalGate.shouldLog("download", 5L))
    }
}
