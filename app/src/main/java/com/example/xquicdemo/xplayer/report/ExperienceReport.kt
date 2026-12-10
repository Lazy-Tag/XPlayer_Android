package com.example.xquicdemo.xplayer.report

import com.example.xquicdemo.xplayer.AlgorithmMode
import com.example.xquicdemo.xplayer.XPlayerConfig
import com.example.xquicdemo.xplayer.experiment.RunTransportMode
import com.example.xquicdemo.xplayer.nativebridge.NativePlayerEvent
import org.json.JSONArray
import org.json.JSONObject
import java.util.UUID

/** One low-frequency, native-telemetry sample attached to a human score. */
data class QoeLogSample(
    val elapsedMs: Long,
    val videoIndex: Int?,
    val visitEpoch: Long?,
    val playedTimeSec: Double?,
    val rebufferingTimeSec: Double?,
    val qoe: Double?,
    val qoeValid: Boolean,
    val wasteRate: Double?,
    val wasteRateValid: Boolean,
    val receivedBytes: Long?,
    val transportReceivedBytes: Long?,
    val estimatedBandwidthBps: Long?,
    val consumedBytes: Long?,
    val inflight: Int?,
    val queueSize: Int?,
)

data class SessionTelemetryLog(
    val latestPlayback: NativePlayerEvent.Playback?,
    val latestDownload: NativePlayerEvent.Download?,
    val samples: List<QoeLogSample>,
)

/**
 * Samples accepted native telemetry at most once per second. This is the
 * time-series diagnostic log; the complete reference-compatible QoE
 * breakdown is uploaded separately as `referenceQoe`.
 */
class SessionQoeRecorder(
    private val startedElapsedMs: Long,
    private val sampleIntervalMs: Long = 1_000L,
    private val maxSamples: Int = 1_024,
) {
    init {
        require(startedElapsedMs >= 0L)
        require(sampleIntervalMs > 0L)
        require(maxSamples > 0)
    }

    private var playback: NativePlayerEvent.Playback? = null
    private var download: NativePlayerEvent.Download? = null
    private var lastSampleElapsedMs = Long.MIN_VALUE
    private var lastSampleVideoIndex: Int? = null
    private var lastSampleQoeValid: Boolean? = null
    private val samples = ArrayList<QoeLogSample>()

    fun onEvent(event: NativePlayerEvent, elapsedRealtimeMs: Long) {
        when (event) {
            is NativePlayerEvent.Playback -> playback = event
            is NativePlayerEvent.Download -> {
                download = event
                val force = playback?.videoIndex != lastSampleVideoIndex ||
                    event.qoeValid != lastSampleQoeValid
                maybeSample(elapsedRealtimeMs, force)
            }
            else -> Unit
        }
    }

    fun snapshot(elapsedRealtimeMs: Long, forceFinalSample: Boolean = true): SessionTelemetryLog {
        maybeSample(elapsedRealtimeMs, forceFinalSample)
        return SessionTelemetryLog(playback, download, samples.toList())
    }

    private fun maybeSample(elapsedRealtimeMs: Long, force: Boolean) {
        val currentDownload = download ?: return
        val relativeMs = (elapsedRealtimeMs - startedElapsedMs).coerceAtLeast(0L)
        if (!force && lastSampleElapsedMs != Long.MIN_VALUE &&
            relativeMs - lastSampleElapsedMs < sampleIntervalMs
        ) return

        val currentPlayback = playback
        val qoe = currentDownload.qoe.takeIf { currentDownload.qoeValid && it.isFinite() }
        val waste = currentDownload.wasteRate.takeIf {
            currentDownload.wasteRateValid && it.isFinite()
        }
        val sample = QoeLogSample(
            elapsedMs = relativeMs,
            videoIndex = currentPlayback?.videoIndex ?: currentDownload.currentVideoIndex,
            visitEpoch = currentPlayback?.visitEpoch,
            playedTimeSec = currentPlayback?.playedTimeSec?.takeIf(Double::isFinite),
            rebufferingTimeSec = currentPlayback?.rebufferingTimeSec?.takeIf(Double::isFinite),
            qoe = qoe,
            qoeValid = qoe != null,
            wasteRate = waste,
            wasteRateValid = waste != null,
            receivedBytes = currentDownload.receivedBytes,
            transportReceivedBytes = currentDownload.transportReceivedBytes,
            estimatedBandwidthBps = currentDownload.estimatedBandwidthBps,
            consumedBytes = currentDownload.consumedBytes,
            inflight = currentDownload.inflight,
            queueSize = currentDownload.queueSize,
        )
        if (samples.size == maxSamples) samples.removeAt(0)
        samples += sample
        lastSampleElapsedMs = relativeMs
        lastSampleVideoIndex = sample.videoIndex
        lastSampleQoeValid = sample.qoeValid
    }
}

data class CompletedRunReport(
    val runId: String,
    /** Shared by the selected randomized algorithm runs using one seed. */
    val testId: String,
    /** One-based position in the randomized selected-group test. */
    val testGroupIndex: Int,
    val testGroupCount: Int,
    val randomizedAlgorithmOrder: List<AlgorithmMode>,
    val diagnosticSessionId: Long,
    val startedAtMs: Long,
    val endedAtMs: Long,
    val config: XPlayerConfig,
    val telemetry: SessionTelemetryLog,
    val nativeFinalMetricsJson: String,
    val completionReason: String = "natural_end",
    val transportMode: RunTransportMode = RunTransportMode.QUIC,
    val fallbackReason: String? = null,
    val quicAttemptDurationMs: Long? = null,
    val playlistId: String = "unknown",
    val mediaSourceProfile: String = "standard",
) {
    init {
        require(runId.isNotBlank())
        require(testId.isNotBlank())
        require(testGroupCount in 1..AlgorithmMode.values().size) {
            "a test must contain between one and four selected groups"
        }
        require(testGroupIndex in 1..testGroupCount)
        require(randomizedAlgorithmOrder.size == testGroupCount)
        require(randomizedAlgorithmOrder.distinct().size == testGroupCount)
        require(randomizedAlgorithmOrder[testGroupIndex - 1] == config.algorithmMode) {
            "reported algorithm must match its randomized test position"
        }
        require((transportMode == RunTransportMode.TCP_FALLBACK) == (fallbackReason != null)) {
            "fallback reason must be present only for TCP fallback runs"
        }
        require(quicAttemptDurationMs == null || quicAttemptDurationMs >= 0L)
        require(playlistId.isNotBlank())
        require(mediaSourceProfile in setOf("standard", "4k"))
    }
}

/** Prevents cancellation and duplicate completion callbacks from prompting. */
class ExperienceRatingGate {
    private var activeRunId: String? = null
    private var claimed = false

    fun beginRun(runId: String) {
        require(runId.isNotBlank())
        activeRunId = runId
        claimed = false
    }

    fun claimNaturalCompletion(runId: String, resultCode: Int): Boolean {
        if (resultCode != 0 || runId != activeRunId || claimed) return false
        claimed = true
        return true
    }
}

object ExperienceReportFactory {
    fun create(
        completed: CompletedRunReport,
        rating: Int?,
        appVersionName: String,
        appVersionCode: Long,
        reportId: String = UUID.randomUUID().toString(),
    ): JSONObject {
        require(rating == null || rating in 1..10) { "rating must be null or in 1..10" }
        require(completed.endedAtMs >= completed.startedAtMs)

        val latestPlayback = completed.telemetry.latestPlayback
        val latestDownload = completed.telemetry.latestDownload
        val nativeMetrics = completed.nativeFinalMetricsJson
            .takeIf(String::isNotBlank)
            ?.let { runCatching { JSONObject(it) }.getOrNull() }
            ?: JSONObject()
        val referenceQoe = nativeMetrics.optJSONObject("referenceQoe")
        if (completed.transportMode == RunTransportMode.QUIC) {
            require(referenceQoe != null) {
                "native QUIC final metrics must contain referenceQoe"
            }
            require(referenceQoe.optInt("schemaVersion", -1) == 1 &&
                referenceQoe.optString("calculation") == "reference_xqc_log_qoe" &&
                referenceQoe.optString("ttffPolicy") ==
                    "video_0_zero_measure_videos_1_to_9" &&
                referenceQoe.optInt("videoCount", -1) == 10 &&
                referenceQoe.optJSONArray("qoeDetails")?.length() == 10 &&
                referenceQoe.optJSONArray("wasteDetails")?.length() == 10 &&
                referenceQoe.optJSONArray("bitratesMbps")?.length() == 10 &&
                referenceQoe.optJSONArray("videoConsumeTimeMs")?.length() == 10
            ) {
                "native referenceQoe has an incompatible schema"
            }
        }
        val nativeSummaryMetrics = JSONObject(nativeMetrics.toString()).apply {
            remove("referenceQoe")
        }

        return JSONObject().apply {
            put("schemaVersion", 2)
            put("type", "xplayer_experience")
            put("reportId", reportId)
            put("runId", completed.runId)
            put("testId", completed.testId)
            put("testGroupIndex", completed.testGroupIndex)
            put("testGroupCount", completed.testGroupCount)
            put("randomizedAlgorithmOrder", JSONArray().apply {
                completed.randomizedAlgorithmOrder.forEach { put(it.nativeName) }
            })
            put("diagnosticSessionId", completed.diagnosticSessionId)
            put("createdAtMs", completed.endedAtMs)
            put("startedAtMs", completed.startedAtMs)
            put("completionReason", completed.completionReason)
            put("transportMode", completed.transportMode.name)
            put("quicAttempted", true)
            put("algorithmEvidenceEligible", completed.transportMode == RunTransportMode.QUIC)
            put("fallbackReason", completed.fallbackReason ?: JSONObject.NULL)
            put("quicAttemptDurationMs", completed.quicAttemptDurationMs ?: JSONObject.NULL)
            put("subjectiveRatingEnabled", rating != null)
            put("rating", rating ?: JSONObject.NULL)
            put("config", JSONObject().apply {
                put("mode", completed.config.playbackMode.name)
                put("algorithm", completed.config.algorithmMode.nativeName)
                put("seed", completed.config.randSeed)
                put("reinjection", completed.config.reinjection)
                put("logicalVideoCount", completed.config.videoSize)
                put("physicalVideoCount", completed.config.videoSources.size)
                put("playlistId", completed.playlistId)
                put("mediaSourceProfile", completed.mediaSourceProfile)
                put("sourceIds", JSONArray().apply {
                    completed.config.videoSources.forEachIndexed { index, source ->
                        put(source.id.ifBlank { "video-${index + 1}" })
                    }
                })
                // Do not upload media URLs, query parameters, headers, or device IDs.
            })
            put("metricScope", JSONObject().apply {
                put("rating", if (rating != null) "run_experience" else "not_collected")
                put("qoe", "current_video_cumulative")
                put("wasteRate", "run_cumulative")
                put("bytes", "run_cumulative")
                put("rebuffering", "run_cumulative")
                put(
                    "referenceQoe",
                    if (completed.transportMode == RunTransportMode.QUIC) {
                        "reference_xqc_log_qoe_10_video_run"
                    } else {
                        "unavailable_tcp_fallback"
                    },
                )
                put(
                    "algorithmEvidence",
                    if (completed.transportMode == RunTransportMode.QUIC) {
                        "native_xquic"
                    } else {
                        "unavailable_tcp_fallback"
                    },
                )
            })
            put("telemetrySummary", JSONObject().apply {
                put("videoIndex", latestPlayback?.videoIndex ?: latestDownload?.currentVideoIndex)
                put("visitEpoch", latestPlayback?.visitEpoch)
                putFiniteOrNull(
                    "qoe",
                    latestDownload?.qoe?.takeIf { latestDownload.qoeValid },
                )
                put("qoeValid", latestDownload?.qoeValid == true &&
                    latestDownload.qoe.isFinite())
                putFiniteOrNull(
                    "wasteRate",
                    latestDownload?.wasteRate?.takeIf { latestDownload.wasteRateValid },
                )
                put("wasteRateValid", latestDownload?.wasteRateValid == true &&
                    latestDownload.wasteRate.isFinite())
                putFiniteOrNull("playedTimeSec", latestPlayback?.playedTimeSec)
                putFiniteOrNull("rebufferingTimeSec", latestPlayback?.rebufferingTimeSec)
                put("receivedBytes", latestDownload?.receivedBytes)
                put("transportReceivedBytes", latestDownload?.transportReceivedBytes)
                put("consumedBytes", latestDownload?.consumedBytes)
                put("nativeFinalMetrics", nativeSummaryMetrics)
            })
            put("referenceQoe", referenceQoe ?: JSONObject.NULL)
            put("qoeLog", JSONArray().apply {
                completed.telemetry.samples.forEach { sample ->
                    put(JSONObject().apply {
                        put("elapsedMs", sample.elapsedMs)
                        put("videoIndex", sample.videoIndex)
                        put("visitEpoch", sample.visitEpoch)
                        putFiniteOrNull("playedTimeSec", sample.playedTimeSec)
                        putFiniteOrNull("rebufferingTimeSec", sample.rebufferingTimeSec)
                        putFiniteOrNull("qoe", sample.qoe)
                        put("qoeValid", sample.qoeValid)
                        putFiniteOrNull("wasteRate", sample.wasteRate)
                        put("wasteRateValid", sample.wasteRateValid)
                        put("receivedBytes", sample.receivedBytes)
                        put("transportReceivedBytes", sample.transportReceivedBytes)
                        put("estimatedBandwidthBps", sample.estimatedBandwidthBps)
                        put("consumedBytes", sample.consumedBytes)
                        put("inflight", sample.inflight)
                        put("queueSize", sample.queueSize)
                    })
                }
            })
            put("app", JSONObject().apply {
                put("versionName", appVersionName)
                put("versionCode", appVersionCode)
            })
        }
    }

    private fun JSONObject.putFiniteOrNull(name: String, value: Double?) {
        put(name, value?.takeIf(Double::isFinite) ?: JSONObject.NULL)
    }
}
