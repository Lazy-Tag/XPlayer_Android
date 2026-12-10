package com.example.xquicdemo.xplayer.report

import com.example.xquicdemo.xplayer.AlgorithmMode
import org.json.JSONObject

data class RemoteReportStatisticsWindow(
    val fromMs: Long,
    val toMs: Long,
) {
    init {
        require(fromMs >= 0L) { "fromMs must be non-negative" }
        require(toMs > fromMs) { "toMs must be after fromMs" }
        require(toMs - fromMs >= RemoteReportStatisticsTimeRange.HOUR_MS) {
            "statistics range must span at least one hour"
        }
    }
}

/** Server receive-time range; [All] is the default and has no query fields. */
sealed class RemoteReportStatisticsTimeRange {
    object All : RemoteReportStatisticsTimeRange()

    /**
     * A rolling interval [now - olderHoursAgo, now - newerHoursAgo).
     * `HoursAgo(48, 24)` selects the previous 24-hour window.
     */
    data class HoursAgo(
        val olderHoursAgo: Int,
        val newerHoursAgo: Int = 0,
    ) : RemoteReportStatisticsTimeRange() {
        init {
            require(newerHoursAgo >= 0) { "newerHoursAgo must be non-negative" }
            require(olderHoursAgo > newerHoursAgo) {
                "olderHoursAgo must be greater than newerHoursAgo"
            }
            require(olderHoursAgo <= MAX_HOURS_AGO) {
                "statistics range is too old"
            }
        }
    }

    fun resolve(nowMs: Long): RemoteReportStatisticsWindow? {
        require(nowMs >= 0L) { "nowMs must be non-negative" }
        return when (this) {
            All -> null
            is HoursAgo -> {
                val fromMs = (nowMs - olderHoursAgo.toLong() * HOUR_MS).coerceAtLeast(0L)
                val toMs = (nowMs - newerHoursAgo.toLong() * HOUR_MS).coerceAtLeast(0L)
                RemoteReportStatisticsWindow(fromMs, toMs)
            }
        }
    }

    companion object {
        const val HOUR_MS = 60L * 60L * 1_000L
        const val MAX_HOURS_AGO = 10 * 366 * 24
    }
}

data class RemoteAlgorithmMetricSummary(
    val algorithm: AlgorithmMode,
    val reportCount: Int,
    val metrics: Map<RemoteReferenceQoeMetric, RemoteMetricAverage>,
) {
    fun metric(metric: RemoteReferenceQoeMetric): RemoteMetricAverage =
        requireNotNull(metrics[metric]) { "missing remote metric ${metric.wireName}" }
}

/** Run-level fields exported by reference `xqc_log_qoe()`. */
enum class RemoteReferenceQoeMetric(val wireName: String) {
    QOE("qoe"),
    AVERAGE_BITRATE_MBPS("avgBitrateMbps"),
    AVERAGE_VMAF("avgVmaf"),
    SWITCH_PENALTY("switchPenalty"),
    REBUFFERING_TIME_SEC("rebufferingTimeSec"),
    TTFF_SEC("ttffSec"),
    WASTE_RATE("wasteRate"),
    PLAYED_TIME_SEC("playedTimeSec"),
    CONSUME_TIME_MS("consumeTimeMs"),
    RECEIVE_VIDEO_TIME_MS("recvVideoTimeMs"),
    IDLE_TIME_SEC("idleTimeSec"),
    AVERAGE_TASK_TIME_SEC("avgTaskTimeSec"),
    RECEIVED_BYTES("receivedBytes"),
    CONSUMED_BYTES("consumeBytes"),
    RECEIVED_VIDEO_BYTES("recvVideoBytes"),
}

data class RemoteMetricAverage(
    val sampleCount: Int,
    val average: Double?,
)

data class RemoteAlgorithmStatisticsSnapshot(
    val generatedAtMs: Long,
    val fromMs: Long?,
    val toMs: Long?,
    val totalReportCount: Int,
    val referenceMetricReportCount: Int,
    val missingReferenceMetricReportCount: Int,
    val algorithms: List<RemoteAlgorithmMetricSummary>,
)

object RemoteAlgorithmStatisticsParser {
    fun parse(json: JSONObject): RemoteAlgorithmStatisticsSnapshot {
        require(json.optInt("schemaVersion", -1) == SCHEMA_VERSION) {
            "unsupported statistics schema"
        }
        require(json.optString("metricSource") == REFERENCE_CALCULATION) {
            "statistics metric source is incompatible"
        }
        require(json.optString("timeBasis") == SERVER_RECEIVE_TIME) {
            "statistics time basis is incompatible"
        }
        val generatedAtMs = json.nonNegativeLong("generatedAtMs")
        val fromMs = json.nullableNonNegativeLong("fromMs")
        val toMs = json.nullableNonNegativeLong("toMs")
        require((fromMs == null) == (toMs == null)) {
            "statistics range must contain both boundaries or neither"
        }
        if (fromMs != null && toMs != null) {
            RemoteReportStatisticsWindow(fromMs, toMs)
        }

        val totalReports = json.nonNegativeInt("totalReportCount")
        val referenceReports = json.nonNegativeInt("referenceMetricReportCount")
        val missingReports = json.nonNegativeInt("missingReferenceMetricReportCount")
        require(referenceReports + missingReports == totalReports) {
            "statistics report counts are inconsistent"
        }

        val rows = json.optJSONArray("algorithms")
            ?: throw IllegalArgumentException("statistics algorithms are missing")
        require(rows.length() == AlgorithmMode.values().size) {
            "statistics must contain all four algorithms"
        }
        val parsed = (0 until rows.length()).map { index ->
            val row = rows.optJSONObject(index)
                ?: throw IllegalArgumentException("statistics algorithm row is invalid")
            val algorithm = AlgorithmMode.values().firstOrNull {
                it.nativeName == row.optString("algorithm")
            } ?: throw IllegalArgumentException("statistics algorithm is unknown")
            val reportCount = row.nonNegativeInt("reportCount")
            val metricsJson = row.optJSONObject("metrics")
                ?: throw IllegalArgumentException("statistics metrics are missing")
            require(metricsJson.length() == RemoteReferenceQoeMetric.values().size) {
                "statistics must contain every Reference QoE metric"
            }
            val metrics = RemoteReferenceQoeMetric.values().associateWith { metric ->
                val metricJson = metricsJson.optJSONObject(metric.wireName)
                    ?: throw IllegalArgumentException(
                        "statistics metric ${metric.wireName} is missing",
                    )
                val sampleCount = metricJson.nonNegativeInt("sampleCount")
                require(sampleCount <= reportCount) {
                    "statistics sample count exceeds report count"
                }
                val average = metricJson.nullableFiniteDouble("average")
                require((average == null) == (sampleCount == 0)) {
                    "statistics average does not match sampleCount"
                }
                if (metric == RemoteReferenceQoeMetric.WASTE_RATE && average != null) {
                    require(average in 0.0..1.0) {
                        "average waste rate must be in 0..1"
                    }
                }
                RemoteMetricAverage(sampleCount = sampleCount, average = average)
            }
            RemoteAlgorithmMetricSummary(
                algorithm = algorithm,
                reportCount = reportCount,
                metrics = metrics,
            )
        }
        require(parsed.map { it.algorithm }.toSet().size == AlgorithmMode.values().size) {
            "statistics contains duplicate algorithms"
        }
        require(parsed.sumOf { it.reportCount } == totalReports) {
            "per-algorithm report counts do not match totalReportCount"
        }

        return RemoteAlgorithmStatisticsSnapshot(
            generatedAtMs = generatedAtMs,
            fromMs = fromMs,
            toMs = toMs,
            totalReportCount = totalReports,
            referenceMetricReportCount = referenceReports,
            missingReferenceMetricReportCount = missingReports,
            algorithms = AlgorithmMode.values().map { algorithm ->
                parsed.single { it.algorithm == algorithm }
            },
        )
    }

    private fun JSONObject.nonNegativeInt(name: String): Int {
        val value = opt(name)
        require(value is Number && value !is Double && value !is Float) {
            "$name must be an integer"
        }
        val number = value.toLong()
        require(number in 0..Int.MAX_VALUE.toLong()) { "$name is out of range" }
        return number.toInt()
    }

    private fun JSONObject.nonNegativeLong(name: String): Long {
        val value = opt(name)
        require(value is Number && value !is Double && value !is Float) {
            "$name must be an integer"
        }
        return value.toLong().also { require(it >= 0L) { "$name must be non-negative" } }
    }

    private fun JSONObject.nullableNonNegativeLong(name: String): Long? =
        if (!has(name) || isNull(name)) null else nonNegativeLong(name)

    private fun JSONObject.nullableFiniteDouble(name: String): Double? {
        if (!has(name) || isNull(name)) return null
        val value = opt(name)
        require(value is Number) { "$name must be a number or null" }
        return value.toDouble().also { require(it.isFinite()) { "$name must be finite" } }
    }

    private const val SCHEMA_VERSION = 2
    private const val REFERENCE_CALCULATION = "reference_xqc_log_qoe"
    private const val SERVER_RECEIVE_TIME = "server_received_at_ms"
}
