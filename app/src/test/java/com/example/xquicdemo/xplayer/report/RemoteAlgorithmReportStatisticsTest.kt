package com.example.xquicdemo.xplayer.report

import com.example.xquicdemo.xplayer.AlgorithmMode
import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Test

class RemoteAlgorithmReportStatisticsTest {
    @Test
    fun allIsDefaultAndCustomRangesUseWholeHourBoundaries() {
        assertNull(RemoteReportStatisticsTimeRange.All.resolve(nowMs = 100L * HOUR))

        val window = RemoteReportStatisticsTimeRange.HoursAgo(
            olderHoursAgo = 48,
            newerHoursAgo = 24,
        ).resolve(nowMs = 100L * HOUR)
        requireNotNull(window)
        assertEquals(52L * HOUR, window.fromMs)
        assertEquals(76L * HOUR, window.toMs)
        assertEquals(24L * HOUR, window.toMs - window.fromMs)

        assertThrows(IllegalArgumentException::class.java) {
            RemoteReportStatisticsTimeRange.HoursAgo(olderHoursAgo = 24, newerHoursAgo = 24)
        }
    }

    @Test
    fun parserRequiresAllAlgorithmsAndEveryReferenceQoeSubmetric() {
        val parsed = RemoteAlgorithmStatisticsParser.parse(snapshotJson())

        assertEquals(4, parsed.totalReportCount)
        assertEquals(3, parsed.referenceMetricReportCount)
        assertEquals(AlgorithmMode.values().toList(), parsed.algorithms.map { it.algorithm })
        val dashlet = parsed.algorithms.first()
        assertEquals(1, dashlet.reportCount)
        assertEquals(2.5, dashlet.metric(RemoteReferenceQoeMetric.QOE).average!!, 0.0)
        assertEquals(
            3.0,
            dashlet.metric(RemoteReferenceQoeMetric.AVERAGE_BITRATE_MBPS).average!!,
            0.0,
        )
        assertEquals(
            0.2,
            dashlet.metric(RemoteReferenceQoeMetric.SWITCH_PENALTY).average!!,
            0.0,
        )
        assertEquals(
            0.1,
            dashlet.metric(RemoteReferenceQoeMetric.WASTE_RATE).average!!,
            0.0,
        )
    }

    @Test
    fun parserRejectsMissingSubmetricAndOutOfRangeWaste() {
        val missing = snapshotJson()
        missing.getJSONArray("algorithms").getJSONObject(0)
            .getJSONObject("metrics").remove("switchPenalty")
        assertThrows(IllegalArgumentException::class.java) {
            RemoteAlgorithmStatisticsParser.parse(missing)
        }

        val badWaste = snapshotJson()
        badWaste.getJSONArray("algorithms").getJSONObject(0)
            .getJSONObject("metrics").getJSONObject("wasteRate")
            .put("average", 1.01)
        assertThrows(IllegalArgumentException::class.java) {
            RemoteAlgorithmStatisticsParser.parse(badWaste)
        }
    }

    private fun snapshotJson(): JSONObject = JSONObject().apply {
        put("schemaVersion", 2)
        put("metricSource", "reference_xqc_log_qoe")
        put("timeBasis", "server_received_at_ms")
        put("generatedAtMs", 100L * HOUR)
        put("fromMs", JSONObject.NULL)
        put("toMs", JSONObject.NULL)
        put("totalReportCount", 4)
        put("referenceMetricReportCount", 3)
        put("missingReferenceMetricReportCount", 1)
        put("algorithms", JSONArray().apply {
            AlgorithmMode.values().forEachIndexed { algorithmIndex, algorithm ->
                put(JSONObject().apply {
                    put("algorithm", algorithm.nativeName)
                    put("reportCount", 1)
                    put("metrics", JSONObject().apply {
                        RemoteReferenceQoeMetric.values().forEachIndexed { index, metric ->
                            val hasSample = algorithmIndex != 2
                            val average = when (metric) {
                                RemoteReferenceQoeMetric.QOE -> 2.5
                                RemoteReferenceQoeMetric.AVERAGE_BITRATE_MBPS -> 3.0
                                RemoteReferenceQoeMetric.SWITCH_PENALTY -> 0.2
                                RemoteReferenceQoeMetric.WASTE_RATE -> 0.1
                                else -> index.toDouble()
                            }
                            put(metric.wireName, JSONObject().apply {
                                put("sampleCount", if (hasSample) 1 else 0)
                                put("average", if (hasSample) average else JSONObject.NULL)
                            })
                        }
                    })
                })
            }
        })
    }

    private companion object {
        const val HOUR = 60L * 60L * 1_000L
    }
}
