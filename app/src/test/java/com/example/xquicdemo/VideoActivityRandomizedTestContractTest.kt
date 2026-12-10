package com.example.xquicdemo

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/** UI wiring contract for configurable rounds of selected-group experiments. */
class VideoActivityRandomizedTestContractTest {
    @Test
    fun homepageConfiguresRoundCountAndGeneratesEveryRoundSeedAutomatically() {
        val layout = source("src/main/res/layout/activity_video.xml")
        val activity = source("src/main/java/com/example/xquicdemo/VideoActivity.kt")

        assertFalse(layout.contains("@+id/rgAlgorithm"))
        assertFalse(layout.contains("@+id/rbDashlet"))
        assertFalse(layout.contains("@+id/rbDeload"))
        assertFalse(layout.contains("@+id/rbGamora"))
        assertFalse(layout.contains("@+id/rbAmphi"))
        assertTrue(layout.contains("android:id=\"@+id/tvTestProgress\""))
        assertTrue(layout.contains("测试进度：0 / 1 轮 · 本轮 0 / 4 组"))
        assertTrue(layout.contains("android:id=\"@+id/etTestRoundCount\""))
        assertTrue(layout.contains("android:id=\"@+id/tvCurrentSeed\""))
        assertTrue(layout.contains("android:text=\"Seed：每轮自动生成\""))
        assertFalse(layout.contains("android:id=\"@+id/etSeed\""))
        assertFalse(layout.contains("android:id=\"@+id/btnSeedRandom\""))
        assertTrue(layout.contains("android:text=\"开始测试\""))
        assertFalse(layout.contains("android:text=\"开始四组测试\""))
        assertTrue(layout.contains("android:id=\"@+id/cbSubjectiveRating\""))
        assertTrue(layout.contains("android:id=\"@+id/cbTestDashlet\""))
        assertTrue(layout.contains("android:id=\"@+id/cbTestDeload\""))
        assertTrue(layout.contains("android:id=\"@+id/cbTestGamora\""))
        assertTrue(layout.contains("android:id=\"@+id/cbTestAmphi\""))
        assertTrue(layout.contains("测试算法组（至少选择一组）"))
        assertTrue(layout.contains("主观评分（1–10 分）"))
        assertFalse(layout.contains("每组完成后进行主观评分"))
        val subjectiveRating = section(
            layout,
            "android:id=\"@+id/cbSubjectiveRating\"",
            "android:id=\"@+id/btnUploadReports\"",
        )
        assertTrue(subjectiveRating.contains("android:checked=\"false\""))
        assertFalse(subjectiveRating.contains("android:checked=\"true\""))
        assertTrue(layout.contains("android:checked=\"true\""))
        assertTrue(layout.contains("android:id=\"@+id/btnUploadReports\""))
        assertTrue(layout.contains("android:text=\"主动上传\""))
        assertTrue(layout.contains("android:id=\"@+id/btnRemoteReportStatistics\""))
        assertTrue(layout.contains("android:text=\"远程 QoE / Waste 统计\""))
        assertTrue(layout.contains("android:id=\"@+id/tvBandwidthEstimate\""))
        assertTrue(layout.contains("android:id=\"@+id/tvAmphiAllocation\""))
        assertTrue(layout.contains("android:id=\"@+id/tvTtff\""))
        assertTrue(layout.contains("android:id=\"@+id/interactiveCacheGrid\""))
        assertTrue(layout.contains("android:id=\"@+id/tvInteractiveCacheSummary\""))
        assertTrue(layout.contains("android:id=\"@+id/tvTransportProtocol\""))
        assertTrue(layout.contains("QUIC · UDP/443"))
        assertTrue(layout.contains("android:id=\"@+id/etServerAuthority\""))
        assertTrue(layout.contains("android:id=\"@+id/etPlaylistPath\""))
        assertTrue(layout.contains("android:id=\"@+id/cbUseFourKSource\""))
        assertTrue(layout.contains("android:text=\"使用 4K 视频源\""))
        assertTrue(layout.contains("IP/域名:端口"))
        assertTrue(layout.contains("Playlist 路径"))
        assertTrue(
            layout.indexOf("android:id=\"@+id/tvBandwidthEstimate\"") >
                layout.indexOf("android:id=\"@+id/btnStop\"")
        )

        assertFalse(activity.contains("private lateinit var algorithms"))
        assertFalse(activity.contains("private fun selectedAlgorithm"))
        assertTrue(activity.contains("startButton.setOnClickListener { startRandomizedTest() }"))
        assertTrue(activity.contains("XPlayerFeedEndpoint.build("))
        assertTrue(activity.contains("BuildConfig.XPLAYER_4K_FEED_ENDPOINT"))
        assertTrue(activity.contains("applyConfiguredFeedEndpoint(enabled)"))
        assertTrue(activity.contains("loaded.playlist.requireEveryVideoHasFourK()"))
        assertTrue(activity.contains("endpoint = feedEndpoint"))
        assertFalse(activity.contains("endpoint = BuildConfig.XPLAYER_FEED_ENDPOINT"))
        assertFalse(activity.contains("准备就绪；每组完成后"))
        assertFalse(activity.contains("Interactive 仍支持滑动"))
        assertFalse(activity.contains("Seed simulation 保持 reference"))
        assertFalse(layout.contains("Download · waiting for native snapshot"))
        assertFalse(activity.contains("Download · waiting for native snapshot"))
        assertTrue(activity.contains("uploadReportsButton = findViewById(R.id.btnUploadReports)"))
        assertTrue(
            activity.contains(
                "uploadReportsButton.setOnClickListener { requestManualReportUpload() }"
            )
        )
        assertTrue(activity.contains("remoteReportStatisticsButton.setOnClickListener"))
        assertTrue(activity.contains("showRemoteReportStatisticsRangePicker()"))
        assertTrue(activity.contains("RemoteReportStatisticsTimeRange.All"))
        assertTrue(activity.contains("RemoteReportStatisticsTimeRange.HoursAgo(1)"))
        assertTrue(activity.contains("private fun showCustomRemoteReportStatisticsRange()"))
        assertTrue(activity.contains("private fun requestRemoteReportStatistics("))
        assertTrue(activity.contains("remote_algorithm_statistics"))
        assertTrue(activity.contains("RemoteReferenceQoeMetric.SWITCH_PENALTY"))
        assertTrue(activity.contains("RemoteReferenceQoeMetric.TTFF_SEC"))
        val remoteSummary = section(
            activity,
            "private fun formatRemoteReportStatistics(",
            "private fun remoteStatisticsRangeLabel(",
        )
        assertTrue(remoteSummary.contains("RemoteReferenceQoeMetric.QOE"))
        assertTrue(remoteSummary.contains("RemoteReferenceQoeMetric.WASTE_RATE"))
        assertTrue(remoteSummary.contains("RemoteReferenceQoeMetric.AVERAGE_BITRATE_MBPS"))
        assertTrue(remoteSummary.contains("RemoteReferenceQoeMetric.REBUFFERING_TIME_SEC"))
        assertTrue(remoteSummary.contains("RemoteReferenceQoeMetric.TTFF_SEC"))
        assertTrue(remoteSummary.contains("RemoteReferenceQoeMetric.SWITCH_PENALTY"))
        assertFalse(remoteSummary.contains("RemoteReferenceQoeMetric.AVERAGE_VMAF"))
        assertFalse(remoteSummary.contains("RemoteReferenceQoeMetric.RECEIVED_BYTES"))
        assertFalse(remoteSummary.contains("RemoteReferenceQoeMetric.CONSUMED_BYTES"))
        assertFalse(remoteSummary.contains("RemoteReferenceQoeMetric.IDLE_TIME_SEC"))
        val manualUpload = section(
            activity,
            "private fun requestManualReportUpload()",
            "private fun renderTestProgress()",
        )
        assertInOrder(
            manualUpload,
            "reportUploader.retryPending()",
            "manual_report_upload_requested",
            "已触发待上传结果重试",
        )
        assertTrue(activity.contains("RandomizedAlgorithmTestCampaign.create("))
        assertTrue(activity.contains("selectedAlgorithms = selectedAlgorithms"))
        assertTrue(activity.contains("private fun selectedTestAlgorithms()"))
        assertTrue(activity.contains("请至少选择一个测试算法组"))
        assertTrue(activity.contains("seedSource = ::nextRandomTestSeed"))
        assertTrue(activity.contains("private fun selectedTestRoundCount(): Int?"))
        assertTrue(activity.contains("RandomizedAlgorithmTestCampaign.MAX_ROUND_COUNT"))
        assertTrue(activity.contains("private fun nextRandomTestSeed(): Int"))
        assertTrue(activity.contains("private fun renderCurrentSeed(seed: Int?)"))
        assertTrue(activity.contains("private fun renderTestProgress()"))
        assertTrue(activity.contains("displayedCompletedGroups"))
        assertTrue(activity.contains("displayedCompletedRounds"))
        assertTrue(activity.contains("displayedTotalRounds"))
        assertTrue(activity.contains("subjectiveRatingEnabledForTest = subjectiveRatingCheckBox.isChecked"))
        assertTrue(activity.contains("fourKVideoSourceEnabledForTest = fourKVideoSourceCheckBox.isChecked"))
        assertTrue(
            activity.contains(
                "bandwidthEstimateText = findViewById(R.id.tvBandwidthEstimate)"
            )
        )
        assertTrue(activity.contains("amphiAllocationText = findViewById(R.id.tvAmphiAllocation)"))
        assertTrue(activity.contains("ttffText = findViewById(R.id.tvTtff)"))
        assertTrue(activity.contains("XPlayerTelemetryFormatter.ttff(state)"))
        assertTrue(activity.contains("interactiveCacheGrid.updateSnapshot(cache)"))
        assertTrue(
            activity.contains(
                "transportProtocolText = findViewById(R.id.tvTransportProtocol)"
            )
        )
        assertFalse(activity.contains("TCP fallback · TCP/443"))
        assertTrue(activity.contains("QUIC · UDP/443"))
        assertTrue(
            activity.contains(
                "bandwidthEstimateText.visibility = if (videoRunning) View.VISIBLE else View.GONE"
            )
        )
    }

    @Test
    fun protocolBandwidthAndPlaybackTelemetryOccupySeparateRows() {
        val layout = source("src/main/res/layout/activity_video.xml")
        val protocol = layout.substringAfter("android:id=\"@+id/tvTransportProtocol\"")
            .substringBefore("/>")
        val bandwidth = layout.substringAfter("android:id=\"@+id/tvBandwidthEstimate\"")
            .substringBefore("/>")
        val telemetry = layout.substringAfter("android:id=\"@+id/interactiveTelemetryPanel\"")
            .substringBefore(">")

        assertTrue(protocol.contains("android:layout_gravity=\"top|start\""))
        assertTrue(protocol.contains("android:layout_marginTop=\"62dp\""))
        assertTrue(protocol.contains("android:maxLines=\"1\""))
        assertTrue(bandwidth.contains("android:layout_gravity=\"top|end\""))
        assertTrue(bandwidth.contains("android:layout_marginTop=\"62dp\""))
        assertTrue(bandwidth.contains("android:maxLines=\"2\""))
        assertTrue(bandwidth.contains("路径网速 —"))
        assertTrue(telemetry.contains("android:layout_gravity=\"bottom\""))
        assertTrue(telemetry.contains("android:background=\"#FF0B1117\""))
        assertFalse(telemetry.contains("android:layout_marginTop"))

        val runtimeBadge = layout.substringAfter("android:id=\"@+id/tvModeBadge\"")
            .substringBefore("/>")
        assertTrue(runtimeBadge.contains("android:ellipsize=\"end\""))
        assertTrue(runtimeBadge.contains("android:maxLines=\"2\""))

        val activity = source("src/main/java/com/example/xquicdemo/VideoActivity.kt")
        val badge = section(activity, "private fun badge(", "private fun renderTransportProtocol()")
        assertTrue(badge.contains("return \"第\$round/"))
        assertTrue(badge.contains("\$activeGroup/\${groupCount}组"))
        assertFalse(badge.contains("XPlayer ·"))
        assertFalse(badge.contains("仿真"))
        assertFalse(badge.contains("config.playbackMode.name"))
        assertFalse(badge.contains("-R \${config.reinjection}"))
        assertTrue(activity.contains("setInteractiveTelemetryVisible(interactiveTelemetryExpanded)"))
        assertTrue(activity.contains("updateVideoPagerBottomInset(panel.height)"))
        assertTrue(activity.contains("layoutParams.bottomMargin = safeInset"))
    }

    @Test
    fun disabledSubjectiveRatingStagesQoeAndOnlyUploadsACompleteRound() {
        val activity = source("src/main/java/com/example/xquicdemo/VideoActivity.kt")
        val capture = section(
            activity,
            "private fun captureCompletedRun(",
            "private fun maybeShowRatingDialog()",
        )
        assertInOrder(
            capture,
            "if (!subjectiveRatingEnabledForTest)",
            "stageReportAndAdvanceTest(completed, rating = null)",
            "return",
            "pendingCompletedRun = completed",
            "maybeShowRatingDialog()",
        )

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
            "uploadEligible\" to false",
            "is RoundReportStageResult.Complete",
            "reportUploader.enqueueCompleteRound(stageResult.batch)",
            "roundReportAccumulator.commit(stageResult.batch)",
            "plan.completeCurrent(completed.config.algorithmMode)",
            "stopPlayer(",
            "cancelTestPlan = false",
            "if (nextGroup != null)",
            "startCurrentTestGroup()",
        )
        assertFalse(advance.contains("reportUploader.enqueue(report)"))
        assertTrue(advance.contains("a randomized round cannot complete before its report batch is queued"))
    }

    @Test
    fun disabledSubjectiveRatingRevealsOnlyTheCurrentAlgorithm() {
        val activity = source("src/main/java/com/example/xquicdemo/VideoActivity.kt")
        val progress = section(
            activity,
            "private fun renderTestProgress()",
            "private fun renderCurrentSeed(",
        )

        assertTrue(progress.contains("activeTestPlan"))
        assertTrue(progress.contains("currentGroupOrNull()"))
        assertTrue(progress.contains("takeIf { !subjectiveRatingEnabledForTest }"))
        assertTrue(progress.contains("当前算法：\$it"))
        assertFalse(progress.contains("algorithmOrder"))

        val badge = section(
            activity,
            "private fun badge(",
            "private fun renderTransportProtocol()",
        )
        assertTrue(badge.contains("currentGroupOrNull()"))
        assertTrue(badge.contains("takeIf { !subjectiveRatingEnabledForTest }"))
        assertTrue(badge.contains("当前算法：\$it"))
    }

    @Test
    fun rendererStatusDoesNotRevealTheRandomizedAlgorithm() {
        val interactive = source(
            "src/main/java/com/example/xquicdemo/xplayer/ui/" +
                "InteractivePlayerController.kt",
        )
        val simulation = source(
            "src/main/java/com/example/xquicdemo/xplayer/ui/" +
                "SeededSimulationRendererController.kt",
        )

        assertFalse(
            interactive.substringAfter("private fun statusText")
                .substringBefore("private fun formatTime")
                .contains("algorithmMode"),
        )
        assertFalse(
            simulation.substringAfter("private fun statusText")
                .substringBefore("private fun formatTime")
                .contains("algorithmMode"),
        )
    }

    @Test
    fun eachGroupUsesThePlanSeedAndRatingStartsTheNextGroup() {
        val activity = source("src/main/java/com/example/xquicdemo/VideoActivity.kt")
        val start = section(
            activity,
            "private fun startCurrentTestGroup(",
            "private fun startNativeSession",
        )
        assertInOrder(
            start,
            "activeTestPlan?.currentGroupOrNull()",
            "group.playbackMode",
            "group.algorithm",
            "group.seed",
            "startNativeSession(",
        )

        val rating = section(
            activity,
            "private fun maybeShowRatingDialog()",
            "private fun renderTelemetry",
        )
        assertInOrder(
            rating,
            "roundReportAccumulator.stage(report)",
            "reportUploader.enqueueCompleteRound(stageResult.batch)",
            "plan.completeCurrent(completed.config.algorithmMode)",
            "stopPlayer(",
            "cancelTestPlan = false",
            "startCurrentTestGroup()",
        )
        assertInOrder(
            rating,
            "campaign.completeCurrentRound(plan)",
            "activeTestPlan = nextPlan",
            "renderCurrentSeed(nextPlan.seed)",
            "test_round_started",
            "startCurrentTestGroup()",
        )
    }

    private fun source(path: String): String {
        val file = File(path)
        assertTrue("missing source $path", file.isFile)
        return file.readText()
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
