package com.example.xquicdemo.xplayer.report

import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class CompleteRoundReportBatchTest {
    private val order = listOf("dashlet", "amphi", "gamora", "deload")

    @Test
    fun firstThreeReportsStayInMemoryAndFourthProducesOneCompleteBatch() {
        val accumulator = FourGroupReportAccumulator()
        repeat(3) { zeroBased ->
            val result = accumulator.stage(report(zeroBased + 1))
            assertTrue(result is RoundReportStageResult.Pending)
            assertEquals(zeroBased + 1, accumulator.stagedCount)
        }

        val complete = accumulator.stage(report(4)) as RoundReportStageResult.Complete
        assertEquals(4, complete.batch.reportCount)
        assertEquals((1..4).toList(), complete.batch.reports().map {
            it.getInt("testGroupIndex")
        })
        // The fourth report is not committed until the atomic outbox write succeeds.
        assertEquals(3, accumulator.stagedCount)

        accumulator.commit(complete.batch)
        assertEquals(0, accumulator.stagedCount)
    }

    @Test
    fun failedFinalPersistenceCanRetryWithoutDuplicatingTheFourthReport() {
        val accumulator = FourGroupReportAccumulator()
        (1..3).forEach { accumulator.stage(report(it)) }

        val firstAttempt = accumulator.stage(report(4, reportId = "report-4-a"))
            as RoundReportStageResult.Complete
        assertEquals(3, accumulator.stagedCount)
        val retry = accumulator.stage(report(4, reportId = "report-4-b"))
            as RoundReportStageResult.Complete

        assertEquals("report-4-b", retry.batch.reportIds.last())
        accumulator.commit(retry.batch)
        assertEquals(0, accumulator.stagedCount)
        assertEquals(4, firstAttempt.batch.reportCount)
    }

    @Test
    fun cancellingAnIncompleteRoundDiscardsEveryStagedGroup() {
        val accumulator = FourGroupReportAccumulator()
        accumulator.stage(report(1))
        accumulator.stage(report(2))

        val discarded = requireNotNull(accumulator.discard())
        assertEquals("campaign:r1", discarded.testId)
        assertEquals(2, discarded.reportCount)
        assertEquals(0, accumulator.stagedCount)

        val next = accumulator.stage(report(1, testId = "campaign:r2"))
        assertTrue(next is RoundReportStageResult.Pending)
    }

    @Test
    fun envelopeRoundTripRemainsAnExactFourGroupUnit() {
        val batch = CompleteRoundReportBatch.create((1..4).map(::report))
        val decoded = CompleteRoundReportBatch.fromEnvelope(
            batch.toEnvelope("batch-fixed"),
        )

        assertEquals("campaign:r1", decoded.testId)
        assertEquals(4, decoded.reportCount)
        assertEquals(batch.reportIds, decoded.reportIds)
    }

    @Test
    fun amphiOnlyRoundImmediatelyProducesOneUploadBatch() {
        val accumulator = FourGroupReportAccumulator()
        val complete = accumulator.stage(
            report(
                groupIndex = 1,
                selectedOrder = listOf("amphi"),
            ),
        ) as RoundReportStageResult.Complete

        assertEquals(1, complete.batch.reportCount)
        assertEquals(listOf("amphi"), complete.batch.reports().map {
            it.getJSONObject("config").getString("algorithm")
        })
        assertEquals(0, accumulator.stagedCount)
        accumulator.commit(complete.batch)
        assertEquals(0, accumulator.stagedCount)
    }

    @Test
    fun selectedTwoGroupRoundStagesThenCompletes() {
        val selectedOrder = listOf("gamora", "amphi")
        val accumulator = FourGroupReportAccumulator()
        assertTrue(
            accumulator.stage(report(1, selectedOrder = selectedOrder)) is
                RoundReportStageResult.Pending,
        )
        val complete = accumulator.stage(report(2, selectedOrder = selectedOrder)) as
            RoundReportStageResult.Complete

        assertEquals(2, complete.batch.reportCount)
        assertEquals(selectedOrder, complete.batch.reports().map {
            it.getJSONObject("config").getString("algorithm")
        })
        accumulator.commit(complete.batch)
    }

    @Test(expected = IllegalArgumentException::class)
    fun missingGroupCannotBecomeAnUploadBatch() {
        CompleteRoundReportBatch.create(listOf(report(1), report(2), report(4), report(4)))
    }

    @Test(expected = IllegalArgumentException::class)
    fun aDifferentRoundCannotEnterTheCurrentAccumulator() {
        val accumulator = FourGroupReportAccumulator()
        accumulator.stage(report(1))
        accumulator.stage(report(2, testId = "campaign:r2"))
    }

    @Test
    fun uploaderPublishesOneAtomicEnvelopeBeforeStartingNetworkDrain() {
        val uploader = File(
            "src/main/java/com/example/xquicdemo/xplayer/report/ExperienceReportUploader.kt"
        ).readText()
        val enqueue = uploader.substringAfter("fun enqueueCompleteRound(")
            .substringBefore("private fun persistCompleteRound(")
        assertInOrder(
            enqueue,
            "persistCompleteRound(batch, UUID.randomUUID().toString())",
            "drainSoon(0L)",
        )
        val persist = uploader.substringAfter("private fun persistCompleteRound(")
            .substringBefore("fun retryPending()")
        assertInOrder(
            persist,
            "batch.toEnvelope(batchId)",
            "output.write(bytes)",
            "output.fd.sync()",
            "temporary.renameTo(destination)",
        )
        assertFalse(uploader.contains("fun enqueue(report: JSONObject)"))
        assertTrue(uploader.contains("private fun postCompleteRound(bytes: ByteArray)"))
        assertTrue(uploader.contains("CompleteRoundReportBatch.fromEnvelope"))
        assertTrue(uploader.contains("migrateLegacyStandaloneReports()"))
        assertTrue(uploader.contains("incomplete_round"))
        val init = uploader.substringAfter("init {").substringBefore("/** Atomically publishes")
        assertFalse(init.contains("migrateLegacyStandaloneReports()"))
        val drain = uploader.substringAfter("private fun drain()")
            .substringBefore("private fun post(file: File)")
        assertInOrder(
            drain,
            "migrateLegacyStandaloneReports()",
            "file.name.endsWith(BATCH_SUFFIX)",
            "post(file)",
        )
    }

    private fun report(
        groupIndex: Int,
        testId: String = "campaign:r1",
        reportId: String = "report-$groupIndex",
        selectedOrder: List<String> = order,
    ): JSONObject = JSONObject().apply {
        put("schemaVersion", 2)
        put("type", "xplayer_experience")
        put("reportId", reportId)
        put("testId", testId)
        put("testGroupIndex", groupIndex)
        put("testGroupCount", selectedOrder.size)
        put("randomizedAlgorithmOrder", JSONArray(selectedOrder))
        put("subjectiveRatingEnabled", false)
        put("config", JSONObject().apply {
            put("algorithm", selectedOrder[groupIndex - 1])
            put("seed", 42)
            put("mode", "SEEDED_SIMULATION")
        })
    }

    private fun assertInOrder(source: String, vararg markers: String) {
        var cursor = 0
        markers.forEach { marker ->
            val index = source.indexOf(marker, cursor)
            assertTrue("expected `$marker` after $cursor", index >= cursor)
            cursor = index + marker.length
        }
    }
}
