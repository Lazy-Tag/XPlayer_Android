package com.example.xquicdemo

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/** Dependency-free lifecycle contract for the merged stop/reset control. */
class VideoActivityResetAllContractTest {

    @Test
    fun landscapeKeepsVideoUnobstructedAndIdleConfigurationScrollable() {
        val layout = source("src/main/res/layout/activity_video.xml")
        val activity = source("src/main/java/com/example/xquicdemo/VideoActivity.kt")

        assertTrue(layout.contains("<ScrollView\n        android:id=\"@+id/setupPanel\""))
        assertTrue(layout.contains("android:scrollbars=\"vertical\""))

        val runningUi = section(
            activity,
            "private fun renderRunning",
            "private fun stopPlayer",
        )
        assertTrue(runningUi.contains("interactiveTelemetryExpanded = !landscape"))
        assertTrue(runningUi.contains("setInteractiveTelemetryVisible(interactiveTelemetryExpanded)"))
        assertTrue(runningUi.contains("videoPager.visibility == View.VISIBLE && !visible && !landscape"))
        assertTrue(runningUi.contains("updateVideoPagerBottomInset(interactiveTelemetryPanel.height)"))
        assertTrue(runningUi.contains("layoutParams.bottomMargin = safeInset"))
        assertTrue(runningUi.contains("else \"Stats\""))

        val configuration = section(
            activity,
            "override fun onConfigurationChanged",
            "override fun onStart",
        )
        assertTrue(configuration.contains("Configuration.ORIENTATION_LANDSCAPE"))
        assertTrue(configuration.contains("interactiveTelemetryExpanded = !landscape"))
        assertTrue(configuration.contains("setInteractiveTelemetryVisible(interactiveTelemetryExpanded)"))
    }

    @Test
    fun singleStopAndInitializeButtonClosesEveryOwnerAndRestoresBaseline() {
        val layout = source("src/main/res/layout/activity_video.xml")
        val activity = source("src/main/java/com/example/xquicdemo/VideoActivity.kt")

        assertFalse(layout.contains("android:id=\"@+id/btnResetAll\""))
        assertFalse(activity.contains("resetAllButton"))
        assertTrue(layout.contains("android:id=\"@+id/btnStop\""))
        assertTrue(layout.contains("android:text=\"停止并初始化\""))
        assertTrue(activity.contains("stopButton = findViewById(R.id.btnStop)"))
        assertTrue(
            activity.contains(
                "stopButton.setOnClickListener { resetAllPlayerState() }"
            )
        )
        assertTrue(Regex("@\\+id/btnStop").findAll(layout).count() == 1)

        val reset = section(
            activity,
            "private fun resetAllPlayerState()",
            "private fun showFatalError",
        )
        assertInOrder(
            reset,
            "val retainedRoundCount =",
            "stopPlayer(\"Initialized\")",
            "Feed metadata is never persisted",
            "playbackModes.check(R.id.rbSimulation)",
            "subjectiveRatingCheckBox.isChecked = false",
            "fourKVideoSourceCheckBox.isChecked = false",
            "applyConfiguredFeedEndpoint(false)",
            "testRoundCountInput.setText(retainedRoundCount.toString())",
            "renderCurrentSeed(null)",
            "displayedCompletedGroups = 0",
            "displayedCompletedRounds = 0",
            "displayedCurrentRound = 0",
            "displayedTotalRounds = retainedRoundCount",
            "seekPlayback.progress = 0",
            "renderTelemetry(telemetryReducer.reset())",
            "renderRunning(false)",
            "renderIdleMode()",
        )
        assertTrue(activity.contains("private const val DEFAULT_TEST_ROUND_COUNT = 1"))
        assertTrue(reset.contains("?: DEFAULT_TEST_ROUND_COUNT"))
        assertFalse(
            "full reset must not become a no-op when no session exists",
            reset.contains("if (facade == null) return"),
        )
        assertFalse(
            "full reset must leave seed generation to the next campaign start",
            reset.contains("Random.nextInt"),
        )
        assertFalse(activity.contains("R.id.rgAlgorithm"))
        assertFalse(activity.contains("selectedAlgorithm()"))

        val stop = section(
            activity,
            "private fun stopPlayer",
            "private fun resetAllPlayerState",
        )
        assertInOrder(
            stop,
            "cancelQuicRetry()",
            "networkMonitor?.close()",
            "networkMonitor = null",
            "interactiveController?.close()",
            "interactiveController = null",
            "facade?.close()",
            "facade = null",
            "activeConfig = null",
            "cacheGrid.clearSnapshot()",
            "interactiveCacheGrid.clearSnapshot()",
            "telemetryReducer.reset()",
            "nativeChangeGate.clear()",
            "nativeIntervalGate.clear()",
            "renderRunning(false)",
            "activeDiagnosticSessionId = null",
            "if (cancelTestPlan)",
            "discardIncompleteRoundReports(status)",
        )
        assertTrue(stop.contains("incomplete_round_reports_discarded"))

        val runningUi = section(
            activity,
            "private fun renderRunning",
            "private fun stopPlayer",
        )
        assertTrue(runningUi.contains("stopButton.isEnabled = true"))
        assertTrue(runningUi.contains("startButton.isEnabled = !running"))

        val seededController = source(
            "src/main/java/com/example/xquicdemo/xplayer/ui/" +
                "SeededSimulationRendererController.kt",
        )
        val interactiveController = source(
            "src/main/java/com/example/xquicdemo/xplayer/ui/InteractivePlayerController.kt",
        )
        val seededClose = section(
            seededController,
            "override fun close()",
            "private fun prepareVideo",
        )
        assertInOrder(
            seededClose,
            "released = true",
            "pager.isUserInputEnabled = true",
            "seekBar.isEnabled = true",
            "mediaAccess.close()",
        )
        val interactiveInit = section(
            interactiveController,
            "init {",
            "fun setForeground",
        )
        assertTrue(interactiveInit.contains("pager.isUserInputEnabled = true"))
        assertTrue(interactiveInit.contains("seekBar.isEnabled = true"))
        val interactiveClose = section(
            interactiveController,
            "override fun close()",
            "private fun prepareVideo",
        )
        assertTrue(interactiveClose.contains("removeOnItemTouchListener(listener)"))
        assertTrue(interactiveClose.contains("seekBar.setOnSeekBarChangeListener(null)"))
        assertTrue(interactiveController.contains("if (released || terminal) return"))
        assertTrue(interactiveController.contains("mainHandler.removeCallbacks(positionTicker)"))
        assertTrue(interactiveController.contains("fun onNativeCompleted()"))
        val nativeEvents = section(
            activity,
            "private fun onNativeEvent",
            "private fun captureCompletedRun",
        )
        assertInOrder(
            nativeEvents,
            "if (event.resultCode == 0)",
            "interactiveController?.onNativeCompleted()",
            "simulationController?.onNativeCompleted()",
            "captureCompletedRun(",
        )
    }

    private fun source(relativePath: String): String {
        val file = File(relativePath)
        assertTrue("contract source must exist: $relativePath", file.isFile)
        return file.readText()
    }

    private fun section(source: String, startMarker: String, endMarker: String): String {
        val start = source.indexOf(startMarker)
        assertTrue("missing start marker `$startMarker`", start >= 0)
        val end = source.indexOf(endMarker, start + startMarker.length)
        assertTrue("missing end marker `$endMarker`", end > start)
        return source.substring(start, end)
    }

    private fun assertInOrder(source: String, vararg required: String) {
        var cursor = 0
        required.forEach { needle ->
            val index = source.indexOf(needle, cursor)
            assertTrue("expected `$needle` after offset $cursor", index >= cursor)
            cursor = index + needle.length
        }
    }
}
