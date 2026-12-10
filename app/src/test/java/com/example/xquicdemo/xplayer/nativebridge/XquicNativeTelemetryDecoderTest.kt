package com.example.xquicdemo.xplayer.nativebridge

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class XquicNativeTelemetryDecoderTest {
    @Test
    fun parsesPerPathBandwidthsAndAcceptsTheOlderMissingField() {
        val decoded = decodePathBandwidths(
            JSONObject(
                """{
                    "pathBandwidths": [
                        {"pathId": 1, "bandwidthBps": 975000},
                        {"pathId": 0, "bandwidthBps": 2500000}
                    ]
                }"""
            )
        )

        assertEquals(
            listOf(
                NativePathBandwidth(1, 975_000),
                NativePathBandwidth(0, 2_500_000),
            ),
            decoded,
        )
        assertEquals(emptyList<NativePathBandwidth>(), decodePathBandwidths(JSONObject("{}")))
    }

    @Test
    fun rejectsMalformedOrDuplicatePerPathBandwidths() {
        assertNull(
            decodePathBandwidths(
                JSONObject(
                    """{
                        "pathBandwidths": [
                            {"pathId": 0, "bandwidthBps": 1000},
                            {"pathId": 0, "bandwidthBps": 2000}
                        ]
                    }"""
                )
            )
        )
        assertNull(
            decodePathBandwidths(
                JSONObject(
                    """{"pathBandwidths":[{"pathId":1,"bandwidthBps":-1}]}"""
                )
            )
        )
    }

    @Test
    fun parsesACompleteAllocationSnapshotAndKeepsZeroShares() {
        val decoded = decodeVideoBandwidthAllocation(
            JSONObject(
                """{
                    "allocationVersion": 7,
                    "videoBandwidthAllocationRatios": [0.25, 0.0, 0.75]
                }"""
            ),
            videoCount = 3,
        )

        assertEquals(7L, decoded?.version)
        assertEquals(listOf(0.25, 0.0, 0.75), decoded?.ratios)
    }

    @Test
    fun acceptsAnOlderSnapshotOnlyWhenBothAdditiveFieldsAreAbsent() {
        assertEquals(
            DecodedVideoBandwidthAllocation(0L, emptyList()),
            decodeVideoBandwidthAllocation(JSONObject("{}"), videoCount = 3),
        )
        assertNull(
            decodeVideoBandwidthAllocation(
                JSONObject("""{"allocationVersion":7}"""),
                videoCount = 3,
            )
        )
    }

    @Test
    fun rejectsWrongStreamCountAndInvalidRatios() {
        assertNull(
            decodeVideoBandwidthAllocation(
                JSONObject(
                    """{
                        "allocationVersion": 7,
                        "videoBandwidthAllocationRatios": [0.25, 0.75]
                    }"""
                ),
                videoCount = 3,
            )
        )
        assertNull(
            decodeVideoBandwidthAllocation(
                JSONObject(
                    """{
                        "allocationVersion": 7,
                        "videoBandwidthAllocationRatios": [1.1, 0.0, 0.0]
                    }"""
                ),
                videoCount = 3,
            )
        )
    }
}
