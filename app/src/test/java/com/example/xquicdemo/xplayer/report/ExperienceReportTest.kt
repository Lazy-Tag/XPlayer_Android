package com.example.xquicdemo.xplayer.report

import com.example.xquicdemo.xplayer.AlgorithmMode
import com.example.xquicdemo.xplayer.PlaybackMode
import com.example.xquicdemo.xplayer.VideoSource
import com.example.xquicdemo.xplayer.XPlayerConfig
import com.example.xquicdemo.xplayer.experiment.RunTransportMode
import com.example.xquicdemo.xplayer.nativebridge.NativePlayerEvent
import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ExperienceReportTest {
    @Test
    fun ratingGateAcceptsOnlyOneNaturalCompletionForTheActiveRun() {
        val gate = ExperienceRatingGate()
        gate.beginRun("run-a")
        assertFalse(gate.claimNaturalCompletion("run-a", resultCode = -1))
        assertFalse(gate.claimNaturalCompletion("old-run", resultCode = 0))
        assertTrue(gate.claimNaturalCompletion("run-a", resultCode = 0))
        assertFalse(gate.claimNaturalCompletion("run-a", resultCode = 0))
        gate.beginRun("run-b")
        assertTrue(gate.claimNaturalCompletion("run-b", resultCode = 0))
    }

    @Test
    fun recorderRateLimitsButForcesVideoAndValidityTransitions() {
        val recorder = SessionQoeRecorder(
            startedElapsedMs = 1_000,
            sampleIntervalMs = 1_000,
            maxSamples = 8,
        )
        recorder.onEvent(playback(video = 0), 1_000)
        recorder.onEvent(download(qoeValid = false), 1_000)
        recorder.onEvent(download(qoeValid = false, qoe = 99.0), 1_100)
        recorder.onEvent(download(qoeValid = true, qoe = 4.5), 1_200)
        recorder.onEvent(playback(video = 1), 1_250)
        recorder.onEvent(download(qoeValid = true, qoe = 5.5), 1_250)

        val snapshot = recorder.snapshot(1_300, forceFinalSample = false)
        assertEquals(3, snapshot.samples.size)
        assertFalse(snapshot.samples[0].qoeValid)
        assertNull(snapshot.samples[0].qoe)
        assertEquals(4.5, snapshot.samples[1].qoe!!, 0.0)
        assertEquals(1, snapshot.samples[2].videoIndex)
    }

    @Test
    fun reportBindsRatingToRunAndMarksMixedNativeMetricScopes() {
        val recorder = SessionQoeRecorder(100)
        recorder.onEvent(playback(video = 2), 1_100)
        recorder.onEvent(download(qoe = 8.25, qoeValid = true), 1_100)
        val completed = CompletedRunReport(
            runId = "run-fixed",
            testId = "test-fixed",
            testGroupIndex = 1,
            testGroupCount = 4,
            randomizedAlgorithmOrder = listOf(
                AlgorithmMode.DASHLET,
                AlgorithmMode.AMPHI,
                AlgorithmMode.GAMORA,
                AlgorithmMode.DELOAD,
            ),
            diagnosticSessionId = 7,
            startedAtMs = 10_000,
            endedAtMs = 20_000,
            config = config(),
            telemetry = recorder.snapshot(1_100),
            nativeFinalMetricsJson = nativeFinalMetricsJson(receivedBytes = 123),
        )

        val report = ExperienceReportFactory.create(
            completed = completed,
            rating = 10,
            appVersionName = "1.0",
            appVersionCode = 1,
            reportId = "report-fixed",
        )

        assertEquals("xplayer_experience", report.getString("type"))
        assertEquals(2, report.getInt("schemaVersion"))
        assertEquals("run-fixed", report.getString("runId"))
        assertEquals("test-fixed", report.getString("testId"))
        assertEquals(1, report.getInt("testGroupIndex"))
        assertEquals(4, report.getInt("testGroupCount"))
        assertEquals("dashlet", report.getJSONArray("randomizedAlgorithmOrder").getString(0))
        assertTrue(report.getBoolean("subjectiveRatingEnabled"))
        assertEquals(10, report.getInt("rating"))
        assertEquals("SEEDED_SIMULATION", report.getJSONObject("config").getString("mode"))
        assertEquals("QUIC", report.getString("transportMode"))
        assertTrue(report.getBoolean("quicAttempted"))
        assertTrue(report.getBoolean("algorithmEvidenceEligible"))
        assertTrue(report.isNull("fallbackReason"))
        assertEquals(1, report.getJSONObject("config").getInt("physicalVideoCount"))
        assertEquals("unknown", report.getJSONObject("config").getString("playlistId"))
        assertEquals("standard", report.getJSONObject("config").getString("mediaSourceProfile"))
        assertEquals(
            "daily-dweebs",
            report.getJSONObject("config").getJSONArray("sourceIds").getString(0),
        )
        assertEquals("run_cumulative", report.getJSONObject("metricScope").getString("bytes"))
        assertEquals(8.25, report.getJSONObject("telemetrySummary").getDouble("qoe"), 0.0)
        assertEquals(123, report.getJSONObject("telemetrySummary")
            .getJSONObject("nativeFinalMetrics").getInt("receivedBytes"))
        val referenceQoe = report.getJSONObject("referenceQoe")
        assertEquals("reference_xqc_log_qoe", referenceQoe.getString("calculation"))
        assertEquals(
            "video_0_zero_measure_videos_1_to_9",
            referenceQoe.getString("ttffPolicy"),
        )
        assertEquals(10, referenceQoe.getJSONArray("qoeDetails").length())
        assertEquals(10, referenceQoe.getJSONArray("wasteDetails").length())
        assertEquals(10, referenceQoe.getJSONArray("bitratesMbps").length())
        assertEquals(2.5, referenceQoe.getDouble("avgBitrateMbps"), 0.0)
        assertTrue(report.getJSONArray("qoeLog").length() >= 1)
        assertEquals(
            12_345_678L,
            report.getJSONArray("qoeLog").getJSONObject(0)
                .getLong("estimatedBandwidthBps"),
        )
        assertFalse(report.toString().contains("192.0.2.10"))
        assertFalse(report.toString().contains("tenantId"))
    }

    @Test(expected = IllegalArgumentException::class)
    fun ratingAboveTenIsRejected() {
        ExperienceReportFactory.create(
            completed = CompletedRunReport(
                runId = "run",
                testId = "test",
                testGroupIndex = 1,
                testGroupCount = 4,
                randomizedAlgorithmOrder = listOf(
                    AlgorithmMode.DASHLET,
                    AlgorithmMode.DELOAD,
                    AlgorithmMode.GAMORA,
                    AlgorithmMode.AMPHI,
                ),
                diagnosticSessionId = 1,
                startedAtMs = 1,
                endedAtMs = 2,
                config = config(),
                telemetry = SessionTelemetryLog(null, null, emptyList()),
                nativeFinalMetricsJson = "{}",
            ),
            rating = 11,
            appVersionName = "1",
            appVersionCode = 1,
        )
    }

    @Test
    fun objectiveOnlyReportKeepsQoeAndUsesExplicitNullRating() {
        val report = ExperienceReportFactory.create(
            completed = CompletedRunReport(
                runId = "objective-run",
                testId = "objective-test",
                testGroupIndex = 1,
                testGroupCount = 4,
                randomizedAlgorithmOrder = listOf(
                    AlgorithmMode.DASHLET,
                    AlgorithmMode.DELOAD,
                    AlgorithmMode.GAMORA,
                    AlgorithmMode.AMPHI,
                ),
                diagnosticSessionId = 2,
                startedAtMs = 10,
                endedAtMs = 20,
                config = config(),
                telemetry = SessionTelemetryLog(null, null, emptyList()),
                nativeFinalMetricsJson = nativeFinalMetricsJson(receivedBytes = 456),
            ),
            rating = null,
            appVersionName = "1",
            appVersionCode = 1,
            reportId = "objective-report",
        )

        assertFalse(report.getBoolean("subjectiveRatingEnabled"))
        assertTrue(report.isNull("rating"))
        assertEquals("not_collected", report.getJSONObject("metricScope").getString("rating"))
        assertEquals(456, report.getJSONObject("telemetrySummary")
            .getJSONObject("nativeFinalMetrics").getInt("receivedBytes"))
        assertFalse(report.isNull("referenceQoe"))
    }

    @Test(expected = IllegalArgumentException::class)
    fun quicReportWithoutNativeReferenceBreakdownIsRejected() {
        ExperienceReportFactory.create(
            completed = CompletedRunReport(
                runId = "missing-reference",
                testId = "missing-reference-test",
                testGroupIndex = 1,
                testGroupCount = 4,
                randomizedAlgorithmOrder = listOf(
                    AlgorithmMode.DASHLET,
                    AlgorithmMode.DELOAD,
                    AlgorithmMode.GAMORA,
                    AlgorithmMode.AMPHI,
                ),
                diagnosticSessionId = 3,
                startedAtMs = 10,
                endedAtMs = 20,
                config = config(),
                telemetry = SessionTelemetryLog(null, null, emptyList()),
                nativeFinalMetricsJson = "{\"receivedBytes\":456}",
            ),
            rating = null,
            appVersionName = "1",
            appVersionCode = 1,
        )
    }

    @Test
    fun tcpFallbackReportCannotMasqueradeAsNativeAlgorithmEvidence() {
        val report = ExperienceReportFactory.create(
            completed = CompletedRunReport(
                runId = "fallback-run",
                testId = "fallback-test",
                testGroupIndex = 1,
                testGroupCount = 4,
                randomizedAlgorithmOrder = listOf(
                    AlgorithmMode.DASHLET,
                    AlgorithmMode.DELOAD,
                    AlgorithmMode.GAMORA,
                    AlgorithmMode.AMPHI,
                ),
                diagnosticSessionId = 9,
                startedAtMs = 10,
                endedAtMs = 30,
                config = config(),
                telemetry = SessionTelemetryLog(null, null, emptyList()),
                nativeFinalMetricsJson = "{}",
                completionReason = "tcp_fallback_end",
                transportMode = RunTransportMode.TCP_FALLBACK,
                fallbackReason = "quic_startup_timeout",
                quicAttemptDurationMs = 15_000,
            ),
            rating = null,
            appVersionName = "1",
            appVersionCode = 1,
            reportId = "fallback-report",
        )

        assertEquals("TCP_FALLBACK", report.getString("transportMode"))
        assertFalse(report.getBoolean("algorithmEvidenceEligible"))
        assertEquals("quic_startup_timeout", report.getString("fallbackReason"))
        assertEquals(15_000L, report.getLong("quicAttemptDurationMs"))
        assertEquals(
            "unavailable_tcp_fallback",
            report.getJSONObject("metricScope").getString("algorithmEvidence"),
        )
        assertTrue(report.isNull("referenceQoe"))
    }

    private fun nativeFinalMetricsJson(receivedBytes: Long): String {
        val qoeDetails = JSONArray()
        val wasteDetails = JSONArray()
        val bitrateRows = JSONArray()
        val consumeTimes = JSONArray()
        repeat(10) { video ->
            qoeDetails.put(JSONObject().apply {
                put("video", video)
                put("qoe", 1.25)
                put("bitrateMbps", 2.5)
                put("vmaf", 82.0)
                put("rebufferingTimeSec", 0.05)
                put("switchPenalty", 0.2)
                put("ttffSec", 0.02)
            })
            wasteDetails.put(JSONObject().apply {
                put("video", video)
                put("wasteRate", 0.1)
                put("consumeTimeMs", 2_000.0)
                put("recvVideoTimeMs", 4_000.0)
                put("consumeBytes", 900)
                put("recvBytes", 1_000)
                put("consumeDataMiB", 900.0 / (1024.0 * 1024.0))
                put("recvDataMiB", 1_000.0 / (1024.0 * 1024.0))
            })
            bitrateRows.put(JSONArray().put(1.0).put(2.0))
            consumeTimes.put(2_000.0)
        }
        val referenceQoe = JSONObject().apply {
            put("schemaVersion", 1)
            put("calculation", "reference_xqc_log_qoe")
            put("ttffPolicy", "video_0_zero_measure_videos_1_to_9")
            put("videoCount", 10)
            put("qoe", 1.25)
            put("avgBitrateMbps", 2.5)
            put("avgVmaf", 82.0)
            put("switchPenalty", 0.2)
            put("rebufferingTimeSec", 0.05)
            put("ttffSec", 0.02)
            put("playedTimeSec", 20.0)
            put("wasteRate", 0.1)
            put("consumeTimeMs", 20_000.0)
            put("recvVideoTimeMs", 40_000.0)
            put("receivedBytes", receivedBytes)
            put("consumeBytes", 9_000)
            put("recvVideoBytes", 10_000)
            put("idleTimeSec", 0.25)
            put("avgTaskTimeSec", 0.01)
            put("qoeDetails", qoeDetails)
            put("wasteDetails", wasteDetails)
            put("bitratesMbps", bitrateRows)
            put("videoConsumeTimeMs", consumeTimes)
        }
        return JSONObject().apply {
            put("schemaVersion", 2)
            put("receivedBytes", receivedBytes)
            put("referenceQoe", referenceQoe)
        }.toString()
    }

    private fun config() = XPlayerConfig(
        mpdUrl = "https://example.test/video.mpd",
        baseUrl = "https://example.test/",
        playbackMode = PlaybackMode.SEEDED_SIMULATION,
        algorithmMode = AlgorithmMode.DASHLET,
        videoSources = listOf(
            VideoSource(
                "https://example.test/video.mpd",
                "https://example.test/",
                id = "daily-dweebs",
                title = "The Daily Dweebs",
            )
        ),
        reinjection = 2,
        videoSize = 15,
        randSeed = 42,
    )

    private fun playback(video: Int) = NativePlayerEvent.Playback(
        videoIndex = video,
        visitEpoch = 1,
        playedTimeSec = 2.0,
        bufferedTimeSec = 1.0,
        rebufferingTimeSec = 0.5,
        representationIndex = 0,
        chunkIndex = 1,
        consumedIndex = 0,
        transIndex = 2,
        buffering = false,
        paused = false,
    )

    private fun download(
        qoe: Double = 0.0,
        qoeValid: Boolean,
    ) = NativePlayerEvent.Download(
        snapshotSequence = 1,
        videoCount = 15,
        chunkCount = 16,
        currentVideoIndex = 0,
        inflight = 1,
        queueSize = 0,
        receivedBytes = 100,
        transportReceivedBytes = 120,
        estimatedBandwidthBps = 12_345_678,
        consumedBytes = 80,
        qoe = qoe,
        qoeValid = qoeValid,
        wasteRate = 0.2,
        wasteRateValid = true,
        activeVideoIndex = 0,
        activeChunkIndex = 1,
        activeRepresentationIndex = 0,
        cacheSequence = 1,
        cacheSnapshot = null,
    )
}
