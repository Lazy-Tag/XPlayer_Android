package com.example.xquicdemo

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/** Source-level UI contract for scoring and automatic group/round progression. */
class VideoActivityRatingContractTest {
    @Test
    fun scoreIsPersistedBeforeAdvancingToTheNextRandomizedGroup() {
        val activity = File("src/main/java/com/example/xquicdemo/VideoActivity.kt").readText()
        val dialog = section(activity, "private fun maybeShowRatingDialog()", "private fun renderTelemetry")

        assertTrue(dialog.contains("setSingleChoiceItems(labels, -1)"))
        assertFalse(
            "AlertDialog message suppresses the single-choice list on some Android/MIUI releases",
            dialog.contains(".setMessage("),
        )
        assertTrue(dialog.contains("dialog.getButton(DialogInterface.BUTTON_POSITIVE).isEnabled = true"))
        assertTrue(dialog.contains("submit.isEnabled = false"))
        assertTrue(dialog.contains("selectedRating = index + 1"))
        assertFalse(dialog.contains("selectedRating = 5"))
        assertInOrder(
            dialog,
            "if (submissionInProgress) return@setOnClickListener",
            "submissionInProgress = true",
            "submit.isEnabled = false",
            "stageReportAndAdvanceTest(completed, rating)",
        )
        assertTrue(dialog.contains("submissionInProgress = false"))
        assertTrue(dialog.contains("submit.isEnabled = true"))

        val advance = section(
            activity,
            "private fun stageReportAndAdvanceTest(",
            "private fun renderTelemetry",
        )
        assertInOrder(
            advance,
            "ExperienceReportFactory.create(",
            "roundReportAccumulator.stage(report)",
            "is RoundReportStageResult.Pending",
            "is RoundReportStageResult.Complete",
            "reportUploader.enqueueCompleteRound(stageResult.batch)",
            "roundReportAccumulator.commit(stageResult.batch)",
            "plan.completeCurrent(completed.config.algorithmMode)",
            "displayedCompletedGroups = plan.completedCount",
            "pendingCompletedRun = null",
            "ratingDialog?.dismiss()",
            "cancelTestPlan = false",
            "if (nextGroup != null)",
            "startCurrentTestGroup()",
        )
        assertFalse(advance.contains("reportUploader.enqueue(report)"))
        assertInOrder(
            advance,
            "campaign.completeCurrentRound(plan)",
            "if (nextPlan != null)",
            "activeTestPlan = nextPlan",
            "renderCurrentSeed(nextPlan.seed)",
            "startCurrentTestGroup()",
        )
        assertTrue(advance.contains("activeTestCampaign = null"))
        assertTrue(advance.contains("轮测试已全部完成"))

        val stop = section(activity, "private fun stopPlayer", "private fun resetAllPlayerState")
        assertInOrder(
            stop,
            "networkMonitor?.close()",
            "interactiveController?.close()",
            "simulationController?.close()",
            "facade?.close()",
            "activeConfig = null",
            "renderRunning(false)",
        )
        val render = section(activity, "private fun renderRunning", "private fun stopPlayer")
        assertTrue(render.contains("startButton.isEnabled = !running"))
        assertTrue(render.contains("setEnabledRecursively(setupPanel, !running)"))
        assertTrue(render.contains("setupPanel.visibility = View.VISIBLE"))
        assertTrue(render.contains("videoPager.visibility = if (videoRunning) View.VISIBLE else View.GONE"))
    }

    private fun section(source: String, startMarker: String, endMarker: String): String {
        val start = source.indexOf(startMarker)
        assertTrue("missing $startMarker", start >= 0)
        val end = source.indexOf(endMarker, start + startMarker.length)
        assertTrue("missing $endMarker", end > start)
        return source.substring(start, end)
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
