package com.example.xquicdemo

import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.content.DialogInterface
import android.content.res.Configuration
import android.text.InputType
import android.util.Log
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.RadioGroup
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast
import androidx.annotation.OptIn
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.media3.common.util.UnstableApi
import androidx.viewpager2.widget.ViewPager2
import com.example.xquicdemo.xplayer.AlgorithmMode
import com.example.xquicdemo.xplayer.CacheGridView
import com.example.xquicdemo.xplayer.PlaybackMode
import com.example.xquicdemo.xplayer.StreamScheduler
import com.example.xquicdemo.xplayer.XPlayerAssetInstaller
import com.example.xquicdemo.xplayer.XPlayerConfig
import com.example.xquicdemo.xplayer.XPlayerFeedEndpoint
import com.example.xquicdemo.xplayer.XPlayerPlaylist
import com.example.xquicdemo.xplayer.XPlayerPlaylistLoader
import com.example.xquicdemo.xplayer.XPlayerTypes
import com.example.xquicdemo.xplayer.diagnostics.DiagnosticChangeGate
import com.example.xquicdemo.xplayer.diagnostics.DiagnosticIntervalGate
import com.example.xquicdemo.xplayer.diagnostics.XPlayerDiagnosticLog
import com.example.xquicdemo.xplayer.diagnostics.XPlayerLogTags
import com.example.xquicdemo.xplayer.experiment.RandomizedAlgorithmTestCampaign
import com.example.xquicdemo.xplayer.experiment.RandomizedAlgorithmTestPlan
import com.example.xquicdemo.xplayer.experiment.RunTransportMode
import com.example.xquicdemo.xplayer.nativebridge.NativePlayerEvent
import com.example.xquicdemo.xplayer.nativebridge.NativePlayerListener
import com.example.xquicdemo.xplayer.nativebridge.NativeXPlayerFacade
import com.example.xquicdemo.xplayer.nativebridge.AndroidNetworkMonitor
import com.example.xquicdemo.xplayer.report.CompletedRunReport
import com.example.xquicdemo.xplayer.report.ExperienceReportFactory
import com.example.xquicdemo.xplayer.report.ExperienceRatingGate
import com.example.xquicdemo.xplayer.report.ExperienceReportUploader
import com.example.xquicdemo.xplayer.report.FourGroupReportAccumulator
import com.example.xquicdemo.xplayer.report.RemoteAlgorithmMetricSummary
import com.example.xquicdemo.xplayer.report.RemoteAlgorithmStatisticsSnapshot
import com.example.xquicdemo.xplayer.report.RemoteReferenceQoeMetric
import com.example.xquicdemo.xplayer.report.RemoteReportStatisticsTimeRange
import com.example.xquicdemo.xplayer.report.RoundReportStageResult
import com.example.xquicdemo.xplayer.report.SessionQoeRecorder
import com.example.xquicdemo.xplayer.ui.InteractivePlayerController
import com.example.xquicdemo.xplayer.ui.InteractiveRendererStartGate
import com.example.xquicdemo.xplayer.ui.SeededSimulationRendererController
import com.example.xquicdemo.xplayer.ui.XPlayerTelemetryFormatter
import com.example.xquicdemo.xplayer.ui.XPlayerTelemetryReducer
import com.example.xquicdemo.xplayer.ui.XPlayerTelemetryState
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.UUID
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.max
import kotlin.random.Random

/** XPlayer experiment runner and real, native-xquic-backed video feed. */
@OptIn(UnstableApi::class)
class VideoActivity : AppCompatActivity() {

    companion object {
        private const val REINJECTION_MODE = com.example.xquicdemo.xplayer.XPlayerTypes.REINJECTION_DEFAULT
        private const val LOGICAL_VIDEO_COUNT = com.example.xquicdemo.xplayer.XPlayerTypes.VIDEO_SIZE_DEFAULT
        private const val PLAYABLE_VIDEO_COUNT = com.example.xquicdemo.xplayer.XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT

        private const val DOWNLOAD_LOG_INTERVAL_MS = 2_000L
        private const val QUIC_STARTUP_TIMEOUT_MS = 15_000L
        private const val QUIC_STARTUP_MAX_ATTEMPTS = 5
        private const val QUIC_RETRY_DELAY_MS = 250L
        private const val DEFAULT_TEST_ROUND_COUNT = 1
        private val NEXT_ACTIVITY_ID = AtomicLong(0L)
        private val NEXT_SESSION_ID = AtomicLong(0L)
    }

    private lateinit var setupPanel: View
    private lateinit var simulationPanel: View
    private lateinit var rendererControls: View
    private lateinit var videoPager: ViewPager2
    private lateinit var playbackModes: RadioGroup
    private lateinit var subjectiveRatingCheckBox: CheckBox
    private lateinit var fourKVideoSourceCheckBox: CheckBox
    private lateinit var testDashletCheckBox: CheckBox
    private lateinit var testDeloadCheckBox: CheckBox
    private lateinit var testGamoraCheckBox: CheckBox
    private lateinit var testAmphiCheckBox: CheckBox
    private lateinit var testRoundCountInput: EditText
    private lateinit var currentSeedText: TextView
    private lateinit var serverAuthorityInput: EditText
    private lateinit var playlistPathInput: EditText
    private lateinit var testProgressText: TextView
    private lateinit var startButton: Button
    private lateinit var stopButton: Button
    private lateinit var uploadReportsButton: Button
    private lateinit var remoteReportStatisticsButton: Button
    private lateinit var settingsToggle: Button
    private lateinit var progress: ProgressBar
    private lateinit var modeBadge: TextView
    private lateinit var transportProtocolText: TextView
    private lateinit var bandwidthEstimateText: TextView
    private lateinit var amphiAllocationText: TextView
    private lateinit var stateText: TextView
    private lateinit var downloadText: TextView
    private lateinit var playProgress: ProgressBar
    private lateinit var bufferProgress: ProgressBar
    private lateinit var cacheGrid: CacheGridView
    private lateinit var cacheSummary: TextView
    private lateinit var interactiveTelemetryPanel: View
    private lateinit var interactiveStateText: TextView
    private lateinit var ttffText: TextView
    private lateinit var interactiveDownloadText: TextView
    private lateinit var interactivePlayProgress: ProgressBar
    private lateinit var interactiveBufferProgress: ProgressBar
    private lateinit var interactiveCacheGrid: CacheGridView
    private lateinit var interactiveCacheSummary: TextView
    private lateinit var rendererState: TextView
    private lateinit var seekPlayback: SeekBar
    private lateinit var positionText: TextView
    private lateinit var durationText: TextView

    private var facade: NativeXPlayerFacade? = null
    private var networkMonitor: AndroidNetworkMonitor? = null
    private var interactiveController: InteractivePlayerController? = null
    private var simulationController: SeededSimulationRendererController? = null
    private var activeConfig: XPlayerConfig? = null
    private var metaChunkCount = 0
    private var metaChunkDurationSec = 0.0
    private var setupExpanded = true
    private var interactiveTelemetryExpanded = true
    private var immersivePlayback = false
    private var activityForeground = false
    private var rendererStartGate: InteractiveRendererStartGate? = null
    private lateinit var reportUploader: ExperienceReportUploader
    private var activeRunId: String? = null
    private var runStartedAtMs = 0L
    private var runStartedElapsedMs = 0L
    private var qoeRecorder: SessionQoeRecorder? = null
    private var latestSimulationPlayback: NativePlayerEvent.Playback? = null
    private var activeTestCampaign: RandomizedAlgorithmTestCampaign? = null
    private var activeTestPlan: RandomizedAlgorithmTestPlan? = null
    private var subjectiveRatingEnabledForTest = false
    private var fourKVideoSourceEnabledForTest = false
    private var displayedCompletedGroups = 0
    private var displayedCurrentRound = 0
    private var displayedCompletedRounds = 0
    private var displayedTotalRounds = DEFAULT_TEST_ROUND_COUNT
    private val experienceRatingGate = ExperienceRatingGate()
    private val roundReportAccumulator = FourGroupReportAccumulator()
    private var pendingCompletedRun: CompletedRunReport? = null
    private var ratingDialog: AlertDialog? = null
    private val telemetryReducer = XPlayerTelemetryReducer()
    private val diagnosticActivityId = NEXT_ACTIVITY_ID.incrementAndGet()
    @Volatile
    private var activeDiagnosticSessionId: Long? = null
    private val nativeChangeGate = DiagnosticChangeGate()
    private val nativeIntervalGate = DiagnosticIntervalGate(DOWNLOAD_LOG_INTERVAL_MS)
    private val playlistExecutor = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "XPlayerPlaylistLoader").apply { isDaemon = true }
    }
    private val mainHandler = Handler(Looper.getMainLooper())
    private var quicStartupTimeout: Runnable? = null
    private var quicRetryRunnable: Runnable? = null
    private var quicStartupAttempt = 0
    private var quicStartupConfirmed = false
    private var playlistLoading = false
    private var playlistLoadGeneration = 0L
    private var activeFeedEndpoint: String? = null
    private var activePlaylistId: String? = null
    private var remoteStatisticsTimeRange: RemoteReportStatisticsTimeRange =
        RemoteReportStatisticsTimeRange.All

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_video)
        title = "XPlayer"
        logUi(
            "activity_create",
            "restored" to (savedInstanceState != null),
            "feed" to XPlayerDiagnosticLog.safeSource(BuildConfig.XPLAYER_FEED_ENDPOINT),
        )
        bindViews()
        reportUploader = ExperienceReportUploader.get(
            applicationContext,
            BuildConfig.XPLAYER_REPORT_URL,
        )
        reportUploader.retryPending()
        testRoundCountInput.setText(DEFAULT_TEST_ROUND_COUNT.toString())
        renderCurrentSeed(null)
        val defaultFeed = XPlayerFeedEndpoint.fromUrl(BuildConfig.XPLAYER_FEED_ENDPOINT)
        serverAuthorityInput.setText(defaultFeed.serverAuthority)
        playlistPathInput.setText(defaultFeed.playlistPath)

        startButton.setOnClickListener { startRandomizedTest() }
        stopButton.setOnClickListener { resetAllPlayerState() }
        uploadReportsButton.setOnClickListener { requestManualReportUpload() }
        remoteReportStatisticsButton.setOnClickListener {
            showRemoteReportStatisticsRangePicker()
        }
        settingsToggle.setOnClickListener {
            if (isRunActive()) {
                interactiveTelemetryExpanded = !interactiveTelemetryExpanded
                setInteractiveTelemetryVisible(interactiveTelemetryExpanded)
                settingsToggle.text = if (interactiveTelemetryExpanded) "Video" else "Stats"
            } else {
                setupExpanded = !setupExpanded
                setupPanel.visibility = if (setupExpanded) View.VISIBLE else View.GONE
                settingsToggle.text = if (setupExpanded) "Hide" else "Setup"
            }
        }
        playbackModes.setOnCheckedChangeListener { _, _ -> renderIdleMode() }
        subjectiveRatingCheckBox.setOnCheckedChangeListener { _, _ -> renderIdleMode() }
        listOf(
            testDashletCheckBox,
            testDeloadCheckBox,
            testGamoraCheckBox,
            testAmphiCheckBox,
        ).forEach { checkBox ->
            checkBox.setOnCheckedChangeListener { _, _ ->
                if (!isRunActive() && !playlistLoading) renderTestProgress()
            }
        }
        fourKVideoSourceCheckBox.setOnCheckedChangeListener { _, enabled ->
            if (!isRunActive() && !playlistLoading) {
                applyConfiguredFeedEndpoint(enabled)
                renderIdleMode()
            }
        }

        renderRunning(false)
        renderTestProgress()
        renderIdleMode()
    }

    private fun bindViews() {
        setupPanel = findViewById(R.id.setupPanel)
        simulationPanel = findViewById(R.id.simulationPanel)
        rendererControls = findViewById(R.id.rendererControls)
        videoPager = findViewById(R.id.videoPager)
        playbackModes = findViewById(R.id.rgPlaybackMode)
        subjectiveRatingCheckBox = findViewById(R.id.cbSubjectiveRating)
        fourKVideoSourceCheckBox = findViewById(R.id.cbUseFourKSource)
        testDashletCheckBox = findViewById(R.id.cbTestDashlet)
        testDeloadCheckBox = findViewById(R.id.cbTestDeload)
        testGamoraCheckBox = findViewById(R.id.cbTestGamora)
        testAmphiCheckBox = findViewById(R.id.cbTestAmphi)
        testRoundCountInput = findViewById(R.id.etTestRoundCount)
        currentSeedText = findViewById(R.id.tvCurrentSeed)
        serverAuthorityInput = findViewById(R.id.etServerAuthority)
        playlistPathInput = findViewById(R.id.etPlaylistPath)
        testProgressText = findViewById(R.id.tvTestProgress)
        startButton = findViewById(R.id.btnStart)
        stopButton = findViewById(R.id.btnStop)
        uploadReportsButton = findViewById(R.id.btnUploadReports)
        remoteReportStatisticsButton = findViewById(R.id.btnRemoteReportStatistics)
        settingsToggle = findViewById(R.id.btnSettingsToggle)
        progress = findViewById(R.id.progress)
        modeBadge = findViewById(R.id.tvModeBadge)
        transportProtocolText = findViewById(R.id.tvTransportProtocol)
        bandwidthEstimateText = findViewById(R.id.tvBandwidthEstimate)
        amphiAllocationText = findViewById(R.id.tvAmphiAllocation)
        stateText = findViewById(R.id.tvState)
        downloadText = findViewById(R.id.tvDownload)
        playProgress = findViewById(R.id.pbPlay)
        bufferProgress = findViewById(R.id.pbBuf)
        cacheGrid = findViewById(R.id.cacheGrid)
        cacheSummary = findViewById(R.id.tvCacheSummary)
        interactiveTelemetryPanel = findViewById(R.id.interactiveTelemetryPanel)
        interactiveTelemetryPanel.addOnLayoutChangeListener { panel, _, _, _, _, _, _, _, _ ->
            if (panel.visibility == View.VISIBLE) {
                updateVideoPagerBottomInset(panel.height)
            }
        }
        interactiveStateText = findViewById(R.id.tvInteractiveState)
        ttffText = findViewById(R.id.tvTtff)
        interactiveDownloadText = findViewById(R.id.tvInteractiveDownload)
        interactivePlayProgress = findViewById(R.id.pbInteractivePlay)
        interactiveBufferProgress = findViewById(R.id.pbInteractiveBuf)
        interactiveCacheGrid = findViewById(R.id.interactiveCacheGrid)
        interactiveCacheSummary = findViewById(R.id.tvInteractiveCacheSummary)
        rendererState = findViewById(R.id.tvRendererState)
        seekPlayback = findViewById(R.id.seekPlayback)
        positionText = findViewById(R.id.tvPosition)
        durationText = findViewById(R.id.tvDuration)
    }

    private fun selectedPlaybackMode(): PlaybackMode = when (playbackModes.checkedRadioButtonId) {
        R.id.rbInteractive -> PlaybackMode.INTERACTIVE_PLAYER
        else -> PlaybackMode.SEEDED_SIMULATION
    }

    private fun selectedTestRoundCount(): Int? {
        val count = testRoundCountInput.text?.toString()?.trim()?.toIntOrNull()
        if (count != null && count in RandomizedAlgorithmTestCampaign.MIN_ROUND_COUNT..
            RandomizedAlgorithmTestCampaign.MAX_ROUND_COUNT
        ) {
            testRoundCountInput.error = null
            return count
        }
        val message = "测试轮数须为 ${RandomizedAlgorithmTestCampaign.MIN_ROUND_COUNT}–" +
            "${RandomizedAlgorithmTestCampaign.MAX_ROUND_COUNT}"
        testRoundCountInput.error = message
        Toast.makeText(this, message, Toast.LENGTH_LONG).show()
        logUi("test_start_rejected", "reason" to "invalid_round_count")
        return null
    }

    private fun selectedTestAlgorithms(): Set<AlgorithmMode> = buildSet {
        if (testDashletCheckBox.isChecked) add(AlgorithmMode.DASHLET)
        if (testDeloadCheckBox.isChecked) add(AlgorithmMode.DELOAD)
        if (testGamoraCheckBox.isChecked) add(AlgorithmMode.GAMORA)
        if (testAmphiCheckBox.isChecked) add(AlgorithmMode.AMPHI)
    }

    private fun requireSelectedTestAlgorithms(): Set<AlgorithmMode>? {
        val selected = selectedTestAlgorithms()
        if (selected.isNotEmpty()) return selected
        val message = "请至少选择一个测试算法组"
        Toast.makeText(this, message, Toast.LENGTH_LONG).show()
        logUi("test_start_rejected", "reason" to "no_algorithm_selected")
        return null
    }

    private fun nextRandomTestSeed(): Int = Random.nextInt(1, Int.MAX_VALUE)

    private fun selectedFeedEndpoint(): XPlayerFeedEndpoint =
        XPlayerFeedEndpoint.build(
            serverAuthority = serverAuthorityInput.text?.toString().orEmpty(),
            playlistPath = playlistPathInput.text?.toString().orEmpty(),
        )

    private fun applyConfiguredFeedEndpoint(useFourKSource: Boolean) {
        val endpoint = XPlayerFeedEndpoint.fromUrl(
            if (useFourKSource) {
                BuildConfig.XPLAYER_4K_FEED_ENDPOINT
            } else {
                BuildConfig.XPLAYER_FEED_ENDPOINT
            },
        )
        serverAuthorityInput.setText(endpoint.serverAuthority)
        playlistPathInput.setText(endpoint.playlistPath)
        serverAuthorityInput.error = null
        playlistPathInput.error = null
    }

    private fun startRandomizedTest() {
        if (isRunActive() || playlistLoading) {
            logUi(
                "test_start_skipped",
                "reason" to if (playlistLoading) "playlist_loading" else "already_running",
            )
            return
        }
        val totalRoundCount = selectedTestRoundCount() ?: return
        val selectedAlgorithms = requireSelectedTestAlgorithms() ?: return
        val feed = try {
            selectedFeedEndpoint()
        } catch (error: IllegalArgumentException) {
            val message = error.message ?: "无效的 Playlist 服务配置"
            serverAuthorityInput.error = message
            playlistPathInput.error = message
            Toast.makeText(this, message, Toast.LENGTH_LONG).show()
            logUi("test_start_rejected", "reason" to "invalid_feed_endpoint")
            return
        }
        serverAuthorityInput.error = null
        playlistPathInput.error = null
        discardIncompleteRoundReports("new_campaign")
        val playbackMode = selectedPlaybackMode()
        activeFeedEndpoint = feed.url
        subjectiveRatingEnabledForTest = subjectiveRatingCheckBox.isChecked
        fourKVideoSourceEnabledForTest = fourKVideoSourceCheckBox.isChecked
        activeTestCampaign = RandomizedAlgorithmTestCampaign.create(
            campaignId = UUID.randomUUID().toString(),
            totalRoundCount = totalRoundCount,
            playbackMode = playbackMode,
            selectedAlgorithms = selectedAlgorithms,
            seedSource = ::nextRandomTestSeed,
        )
        val campaign = checkNotNull(activeTestCampaign)
        activeTestPlan = checkNotNull(campaign.currentPlanOrNull())
        displayedCompletedGroups = 0
        displayedCompletedRounds = 0
        displayedCurrentRound = 1
        displayedTotalRounds = totalRoundCount
        renderCurrentSeed(activeTestPlan?.seed)
        renderTestProgress()
        val plan = checkNotNull(activeTestPlan)
        logUi(
            "test_campaign_started",
            "campaignId" to campaign.campaignId,
            "mode" to campaign.playbackMode.name,
            "roundCount" to campaign.totalRoundCount,
            "selectedAlgorithms" to selectedAlgorithms.joinToString(",") { it.nativeName },
            "subjectiveRatingEnabled" to subjectiveRatingEnabledForTest,
            "fourKVideoSource" to fourKVideoSourceEnabledForTest,
            "feed" to XPlayerDiagnosticLog.safeSource(feed.url),
        )
        logUi(
            "test_round_started",
            "campaignId" to campaign.campaignId,
            "testId" to plan.testId,
            "roundIndex" to campaign.currentRoundIndex,
            "roundCount" to campaign.totalRoundCount,
            "mode" to plan.playbackMode.name,
            "seed" to plan.seed,
            "groupCount" to plan.groupCount,
            "subjectiveRatingEnabled" to subjectiveRatingEnabledForTest,
            "fourKVideoSource" to fourKVideoSourceEnabledForTest,
            "feed" to XPlayerDiagnosticLog.safeSource(feed.url),
            // The complete randomized order stays diagnostic-only. When
            // subjective scoring is disabled, only the active algorithm is
            // rendered so unattended runs remain observable.
            "algorithmOrder" to plan.algorithmOrder.joinToString(",") { it.nativeName },
        )
        startCurrentTestGroup()
    }

    private fun startCurrentTestGroup(resetQuicAttempts: Boolean = true) {
        if (isRunActive() || playlistLoading) {
            logUi(
                "test_group_start_skipped",
                "reason" to if (playlistLoading) "playlist_loading" else "already_running",
            )
            return
        }
        if (resetQuicAttempts) {
            cancelQuicRetry()
            quicStartupAttempt = 0
        }
        check(quicStartupAttempt < QUIC_STARTUP_MAX_ATTEMPTS) {
            "QUIC retry limit was exceeded before starting an attempt"
        }
        quicStartupAttempt += 1
        quicStartupConfirmed = false
        val group = activeTestPlan?.currentGroupOrNull() ?: run {
            logUi("test_group_start_skipped", "reason" to "no_pending_group")
            return
        }
        val campaign = checkNotNull(activeTestCampaign) {
            "the randomized round has no active campaign"
        }
        val feedEndpoint = checkNotNull(activeFeedEndpoint) {
            "the randomized test has no feed endpoint"
        }
        val diagnosticSessionId = NEXT_SESSION_ID.incrementAndGet()
        activeDiagnosticSessionId = diagnosticSessionId
        activeRunId = UUID.randomUUID().toString()
        runStartedAtMs = System.currentTimeMillis()
        runStartedElapsedMs = SystemClock.elapsedRealtime()
        qoeRecorder = SessionQoeRecorder(runStartedElapsedMs)
        latestSimulationPlayback = null
        cancelQuicStartupTimeout()
        experienceRatingGate.beginRun(checkNotNull(activeRunId))
        pendingCompletedRun = null
        ratingDialog?.dismiss()
        ratingDialog = null
        nativeChangeGate.clear()
        nativeIntervalGate.clear()
        logUi(
            "session_start_requested",
            "testId" to group.testId,
            "campaignId" to campaign.campaignId,
            "roundIndex" to campaign.currentRoundIndex,
            "roundCount" to campaign.totalRoundCount,
            "groupIndex" to group.groupIndex,
            "groupCount" to group.groupCount,
            "mode" to group.playbackMode.name,
            "algorithm" to group.algorithm.nativeName,
            "seed" to group.seed,
            "reinjection" to REINJECTION_MODE,
            "quicAttempt" to quicStartupAttempt,
            "quicAttemptLimit" to QUIC_STARTUP_MAX_ATTEMPTS,
        )

        playlistLoading = true
        val generation = ++playlistLoadGeneration
        renderRunning(true)
        modeBadge.text = "XPlayer · 第 $displayedCurrentRound / " +
            "$displayedTotalRounds 轮 · $displayedCompletedGroups / ${group.groupCount} 组"
        stateText.text = "正在通过 QUIC 获取视频列表…" +
            "（$quicStartupAttempt/$QUIC_STARTUP_MAX_ATTEMPTS）"
        logUi(
            "playlist_load_started",
            "testId" to group.testId,
            "campaignId" to campaign.campaignId,
            "roundIndex" to campaign.currentRoundIndex,
            "roundCount" to campaign.totalRoundCount,
            "groupIndex" to group.groupIndex,
            "generation" to generation,
            "mode" to group.playbackMode.name,
            "quicAttempt" to quicStartupAttempt,
        )
        playlistExecutor.execute {
            val result = runCatching {
                val loaded = XPlayerPlaylistLoader(
                    context = applicationContext,
                    endpoint = feedEndpoint,
                ).load()
                if (fourKVideoSourceEnabledForTest) {
                    loaded.playlist.requireEveryVideoHasFourK()
                }
                loaded
            }
            runOnUiThread {
                if (!playlistLoading || generation != playlistLoadGeneration ||
                    activeDiagnosticSessionId != diagnosticSessionId
                ) {
                    logUi("playlist_load_dropped", "generation" to generation)
                    return@runOnUiThread
                }
                playlistLoading = false
                result.fold(
                    onSuccess = { loaded ->
                        activePlaylistId = loaded.playlist.playlistId
                        logUi(
                            "playlist_loaded",
                            "generation" to generation,
                            "playlistId" to loaded.playlist.playlistId,
                            "videoCount" to loaded.playlist.videos.size,
                            "fourKVideoSource" to fourKVideoSourceEnabledForTest,
                            "origin" to loaded.origin.name,
                            "quicAttemptDurationMs" to loaded.quicAttemptDurationMs,
                        )
                        startNativeSession(
                            diagnosticSessionId,
                            group.playbackMode,
                            group.algorithm,
                            group.seed,
                            loaded.playlist,
                        )
                    },
                    onFailure = { error ->
                        if (error is java.io.IOException) {
                            handleQuicStartupFailure(
                                diagnosticSessionId,
                                "playlist_quic_failed",
                                error,
                            )
                        } else {
                            showFatalError("Cannot load XPlayer playlist", error)
                        }
                    },
                )
            }
        }
    }

    private fun startNativeSession(
        diagnosticSessionId: Long,
        playbackMode: PlaybackMode,
        algorithm: AlgorithmMode,
        seed: Int,
        playlist: XPlayerPlaylist,
    ) {
        if (activeDiagnosticSessionId != diagnosticSessionId || facade != null) return
        val installedModelRoot = try {
            val installedModels =
                XPlayerAssetInstaller.installSwitchModels(applicationContext)
            installedModels
        } catch (error: Throwable) {
            showFatalError("Cannot install switch model assets", error)
            return
        }
        val switchModelsPath = XPlayerAssetInstaller
            .directoryForMode(installedModelRoot, playbackMode).absolutePath
        val gamoraModelPath = XPlayerAssetInstaller
            .gamoraPolicyFile(installedModelRoot).absolutePath
        val config = try {
            val sources = playlist.toPlayedVideoSources(deploymentHeaders)
            XPlayerConfig(
                mpdUrl = sources.first().mpdUrl,
                baseUrl = sources.first().baseUrl,
                tenantId = BuildConfig.XPLAYER_TENANT_ID,
                clientId = BuildConfig.XPLAYER_CLIENT_ID,
                playbackMode = playbackMode,
                algorithmMode = algorithm,
                videoSources = sources,
                reinjection = REINJECTION_MODE,
                videoSize = LOGICAL_VIDEO_COUNT,
                randSeed = seed,
                streamScheduler = StreamScheduler.VIDEO_FIRST,
                maxInflight = XPlayerTypes.SMDP_K_DEFAULT,
                switchModelsPath = switchModelsPath,
                gamoraModelPath = gamoraModelPath,
            )
        } catch (error: IllegalArgumentException) {
            showFatalError("Invalid XPlayer configuration", error)
            return
        }
        Log.i(XPlayerLogTags.UI, XPlayerDiagnosticLog.config(diagnosticSessionId, config))
        activeConfig = config
        renderTelemetry(telemetryReducer.reset())
        val session = NativeXPlayerFacade(applicationContext)
        facade = session
        rendererStartGate = InteractiveRendererStartGate(config.playbackMode, activityForeground)
        renderRunning(true)
        modeBadge.text = badge("Starting")

        try {
            session.start(config, NativePlayerListener { event ->
                onNativeEvent(diagnosticSessionId, event)
            })
            // A native implementation may report a terminal startup error
            // synchronously from start(). Do not attach a monitor or arm a
            // timeout after that callback has already closed this attempt.
            if (activeDiagnosticSessionId != diagnosticSessionId || facade !== session) return
            logBridge("native_session_started", diagnosticSessionId)
            networkMonitor = AndroidNetworkMonitor(
                context = applicationContext,
                facade = session,
                diagnosticSessionId = diagnosticSessionId,
                onError = { error ->
                    Log.w(
                        XPlayerLogTags.NETWORK,
                        XPlayerDiagnosticLog.event(
                            "network_monitor_error_forwarded",
                            "session" to diagnosticSessionId,
                            "error" to XPlayerDiagnosticLog.throwable(error),
                        ),
                    )
                },
            ).also { it.start() }
            logUi("network_monitor_started")
            scheduleQuicStartupTimeout(diagnosticSessionId)
        } catch (error: Throwable) {
            handleQuicStartupFailure(diagnosticSessionId, "quic_start_failed", error)
        }
    }

    private fun scheduleQuicStartupTimeout(diagnosticSessionId: Long) {
        cancelQuicStartupTimeout()
        val timeout = Runnable {
            if (activeDiagnosticSessionId != diagnosticSessionId) return@Runnable
            if (quicStartupConfirmed) return@Runnable
            handleQuicStartupFailure(
                diagnosticSessionId,
                "quic_startup_timeout",
                null,
            )
        }
        quicStartupTimeout = timeout
        mainHandler.postDelayed(timeout, QUIC_STARTUP_TIMEOUT_MS)
        logUi(
            "quic_startup_timeout_armed",
            "timeoutMs" to QUIC_STARTUP_TIMEOUT_MS,
            "quicAttempt" to quicStartupAttempt,
            "quicAttemptLimit" to QUIC_STARTUP_MAX_ATTEMPTS,
        )
    }

    private fun cancelQuicStartupTimeout() {
        quicStartupTimeout?.let(mainHandler::removeCallbacks)
        quicStartupTimeout = null
    }

    private fun cancelQuicRetry() {
        quicRetryRunnable?.let(mainHandler::removeCallbacks)
        quicRetryRunnable = null
    }

    private fun handleQuicStartupFailure(
        diagnosticSessionId: Long,
        reason: String,
        cause: Throwable?,
    ) {
        if (activeDiagnosticSessionId != diagnosticSessionId || quicStartupConfirmed) return

        cancelQuicStartupTimeout()
        playlistLoadGeneration += 1L
        playlistLoading = false
        activeDiagnosticSessionId = null
        logUi(
            "quic_startup_attempt_failed",
            "failedSession" to diagnosticSessionId,
            "reason" to reason,
            "failedAttempt" to quicStartupAttempt,
            "attemptLimit" to QUIC_STARTUP_MAX_ATTEMPTS,
            "error" to XPlayerDiagnosticLog.throwable(cause),
        )

        closeQuicAttemptTransport(diagnosticSessionId)
        activeConfig = null
        rendererStartGate = null
        activeRunId = null
        runStartedAtMs = 0L
        runStartedElapsedMs = 0L
        qoeRecorder = null
        latestSimulationPlayback = null
        activePlaylistId = null
        metaChunkCount = 0
        metaChunkDurationSec = 0.0
        renderTelemetry(telemetryReducer.reset())
        cacheGrid.clearSnapshot()
        interactiveCacheGrid.clearSnapshot()

        if (quicStartupAttempt >= QUIC_STARTUP_MAX_ATTEMPTS) {
            val message = "QUIC 第 $quicStartupAttempt/" +
                "$QUIC_STARTUP_MAX_ATTEMPTS 次连接失败，本次测试已退出"
            Log.e(
                XPlayerLogTags.UI,
                uiMessage(
                    "quic_startup_retry_exhausted",
                    "reason" to reason,
                    "attempts" to quicStartupAttempt,
                    "error" to XPlayerDiagnosticLog.throwable(cause),
                ),
            )
            Toast.makeText(this, message, Toast.LENGTH_LONG).show()
            stopPlayer(message)
            return
        }

        val nextAttempt = quicStartupAttempt + 1
        val retryMessage = "QUIC 第 $quicStartupAttempt/" +
            "$QUIC_STARTUP_MAX_ATTEMPTS 次连接失败，准备第 $nextAttempt/" +
            "$QUIC_STARTUP_MAX_ATTEMPTS 次尝试"
        stateText.text = retryMessage
        interactiveStateText.text = retryMessage
        modeBadge.text = badge(retryMessage)
        renderRunning(true)
        val retry = Runnable {
            quicRetryRunnable = null
            if (isFinishing || isDestroyed || activeTestPlan == null) return@Runnable
            startCurrentTestGroup(resetQuicAttempts = false)
        }
        quicRetryRunnable = retry
        mainHandler.postDelayed(retry, QUIC_RETRY_DELAY_MS)
        logUi(
            "quic_startup_retry_scheduled",
            "failedAttempt" to quicStartupAttempt,
            "nextAttempt" to nextAttempt,
            "attemptLimit" to QUIC_STARTUP_MAX_ATTEMPTS,
            "delayMs" to QUIC_RETRY_DELAY_MS,
        )
    }

    private fun handleQuicTransportFailure(
        diagnosticSessionId: Long,
        reason: String,
        cause: Throwable?,
    ) {
        if (activeDiagnosticSessionId != diagnosticSessionId) return
        if (!quicStartupConfirmed) {
            handleQuicStartupFailure(diagnosticSessionId, reason, cause)
            return
        }
        showFatalError("QUIC 运行失败，本次测试已退出", cause)
    }

    private fun closeQuicAttemptTransport(diagnosticSessionId: Long) {
        runCatching { networkMonitor?.close() }.onFailure { error ->
            Log.w(XPlayerLogTags.NETWORK, XPlayerDiagnosticLog.event(
                "quic_retry_network_monitor_close_failed",
                "session" to diagnosticSessionId,
                "error" to XPlayerDiagnosticLog.throwable(error),
            ))
        }
        networkMonitor = null
        runCatching { interactiveController?.close() }
        interactiveController = null
        runCatching { simulationController?.close() }
        simulationController = null
        runCatching { facade?.close() }.onFailure { error ->
            Log.w(XPlayerLogTags.BRIDGE, XPlayerDiagnosticLog.event(
                "quic_retry_native_close_failed",
                "session" to diagnosticSessionId,
                "error" to XPlayerDiagnosticLog.throwable(error),
            ))
        }
        facade = null
        rendererStartGate = null
    }

    private fun onNativeEvent(diagnosticSessionId: Long, event: NativePlayerEvent) {
        logNativeEvent(diagnosticSessionId, event)
        runOnUiThread {
            val config = activeConfig
            if (config == null || activeDiagnosticSessionId != diagnosticSessionId) {
                val staleKey = "stale:$diagnosticSessionId"
                if (nativeChangeGate.shouldLog(staleKey, "dropped")) {
                    Log.w(
                        XPlayerLogTags.BRIDGE,
                        XPlayerDiagnosticLog.event(
                            "native_event_dropped",
                            "session" to diagnosticSessionId,
                            "activeSession" to activeDiagnosticSessionId,
                            "reason" to "stale_or_closed_session",
                            "type" to event.javaClass.simpleName,
                        ),
                    )
                }
                return@runOnUiThread
            }
            qoeRecorder?.onEvent(event, SystemClock.elapsedRealtime())
            val telemetry = telemetryReducer.reduce(event)
            renderTelemetry(telemetry)
            when (event) {
                is NativePlayerEvent.MetadataReady -> {
                    if (!quicStartupConfirmed) {
                        quicStartupConfirmed = true
                        cancelQuicStartupTimeout()
                        logUi(
                            "quic_transport_confirmed",
                            "stage" to "metadata_ready",
                            "quicAttempt" to quicStartupAttempt,
                        )
                    }
                    metaChunkCount = event.chunkCount
                    metaChunkDurationSec = event.chunkDurationSec
                    modeBadge.text = badge("Ready")
                    if (rendererStartGate?.onMetadataReady() == true) {
                        startVideoRenderer(config)
                    }
                }
                is NativePlayerEvent.Playback -> {
                    if (config.playbackMode == PlaybackMode.SEEDED_SIMULATION) {
                        latestSimulationPlayback = event
                        simulationController?.onNativePlayback(event)
                    }
                    renderProgress(event.playedTimeSec, event.bufferedTimeSec)
                }
                is NativePlayerEvent.Download -> Unit
                is NativePlayerEvent.Decision -> {
                    modeBadge.text = badge(
                        "v${event.videoIndex + 1} c${event.chunkIndex} → " +
                            event.representationId,
                    )
                    val session = facade
                    val rendererDecisionReady = when (config.playbackMode) {
                        PlaybackMode.INTERACTIVE_PLAYER ->
                            event.videoIndex == 0 && event.chunkIndex == 0 &&
                                event.visitEpoch == session?.currentRenderVisitEpoch
                        PlaybackMode.SEEDED_SIMULATION -> event.visitEpoch > 0L
                    }
                    if (rendererDecisionReady &&
                        rendererStartGate?.onInitialDecisionReady() == true
                    ) {
                        startVideoRenderer(config)
                    }
                }
                is NativePlayerEvent.SegmentAvailable -> Unit
                is NativePlayerEvent.State -> {
                    modeBadge.text = badge(event.description)
                }
                is NativePlayerEvent.Completed -> {
                    if (event.resultCode != 0) {
                        handleQuicTransportFailure(
                            diagnosticSessionId,
                            "quic_completed_with_error",
                            IllegalStateException("native result ${event.resultCode}"),
                        )
                        return@runOnUiThread
                    }
                    if (!quicStartupConfirmed) {
                        handleQuicStartupFailure(
                            diagnosticSessionId,
                            "quic_completed_before_metadata",
                            IllegalStateException("native completed before metadata ready"),
                        )
                        return@runOnUiThread
                    }
                    cancelQuicStartupTimeout()
                    modeBadge.text = badge(
                        if (event.resultCode == 0) "Completed" else "Stopped (${event.resultCode})",
                    )
                    progress.visibility = View.GONE
                    val completed = if (event.resultCode == 0) {
                        "Completed\n${event.metricsJson}"
                    } else {
                        "Stopped (${event.resultCode})\n${event.metricsJson}"
                    }
                    stateText.text = completed
                    interactiveStateText.text = completed
                    interactiveController?.onNativeCompleted()
                    simulationController?.onNativeCompleted()
                    captureCompletedRun(
                        diagnosticSessionId,
                        config,
                        event.metricsJson,
                        event.resultCode,
                    )
                }
                is NativePlayerEvent.Error -> handleQuicTransportFailure(
                    diagnosticSessionId,
                    "quic_native_error",
                    event.cause ?: IllegalStateException(event.message),
                )
            }
        }
    }

    private fun captureCompletedRun(
        diagnosticSessionId: Long,
        config: XPlayerConfig,
        nativeFinalMetricsJson: String,
        resultCode: Int,
    ) {
        val runId = activeRunId ?: return
        val group = activeTestPlan?.currentGroupOrNull() ?: return
        if (group.algorithm != config.algorithmMode || group.seed != config.randSeed) {
            showFatalError("Completed run does not match the active randomized group", null)
            return
        }
        if (!experienceRatingGate.claimNaturalCompletion(runId, resultCode)) return
        val telemetry = qoeRecorder?.snapshot(SystemClock.elapsedRealtime()) ?: return
        val completed = CompletedRunReport(
            runId = runId,
            testId = group.testId,
            testGroupIndex = group.groupIndex,
            testGroupCount = group.groupCount,
            randomizedAlgorithmOrder = group.randomizedAlgorithmOrder,
            diagnosticSessionId = diagnosticSessionId,
            startedAtMs = runStartedAtMs,
            endedAtMs = System.currentTimeMillis(),
            config = config,
            telemetry = telemetry,
            nativeFinalMetricsJson = nativeFinalMetricsJson,
            transportMode = RunTransportMode.QUIC,
            playlistId = activePlaylistId ?: "unknown",
            mediaSourceProfile = if (fourKVideoSourceEnabledForTest) "4k" else "standard",
        )
        if (!subjectiveRatingEnabledForTest) {
            logUi(
                "subjective_rating_skipped",
                "runId" to runId,
                "testId" to group.testId,
                "groupIndex" to group.groupIndex,
                "groupCount" to group.groupCount,
                "qoeSamples" to telemetry.samples.size,
            )
            try {
                stageReportAndAdvanceTest(completed, rating = null)
            } catch (error: Throwable) {
                Log.e(
                    XPlayerLogTags.BRIDGE,
                    XPlayerDiagnosticLog.event(
                        "qoe_report_queue_failed",
                        "runId" to completed.runId,
                        "error" to XPlayerDiagnosticLog.throwable(error),
                    ),
                )
                showFatalError("QoE 数据保存失败", error)
            }
            return
        }
        pendingCompletedRun = completed
        logUi(
            "experience_rating_requested",
            "runId" to runId,
            "testId" to group.testId,
            "groupIndex" to group.groupIndex,
            "groupCount" to group.groupCount,
            "qoeSamples" to telemetry.samples.size,
        )
        maybeShowRatingDialog()
    }

    private fun maybeShowRatingDialog() {
        if (!activityForeground || isFinishing || isDestroyed || ratingDialog != null) return
        val completed = pendingCompletedRun ?: return
        val labels = Array(10) { index -> "${index + 1} 分" }
        var selectedRating: Int? = null
        var submissionInProgress = false
        lateinit var dialog: AlertDialog
        // AlertController implementations used by several Android/MIUI releases
        // do not attach the single-choice ListView when a message is also set.
        // Keep the instruction in the title so all ten score rows are rendered.
        dialog = AlertDialog.Builder(this)
            .setTitle(
                "第 ${completed.testGroupIndex} / ${completed.testGroupCount} 组体验评分" +
                    " · 请选择 1–10 分"
            )
            .setSingleChoiceItems(labels, -1) { _, index ->
                selectedRating = index + 1
                dialog.getButton(DialogInterface.BUTTON_POSITIVE).isEnabled = true
            }
            .setPositiveButton("提交", null)
            .setCancelable(false)
            .create()
        dialog.setOnShowListener {
            val submit = dialog.getButton(DialogInterface.BUTTON_POSITIVE)
            submit.isEnabled = false
            submit.setOnClickListener {
                if (submissionInProgress) return@setOnClickListener
                val rating = selectedRating ?: return@setOnClickListener
                submissionInProgress = true
                submit.isEnabled = false
                try {
                    stageReportAndAdvanceTest(completed, rating)
                } catch (error: Throwable) {
                    submissionInProgress = false
                    submit.isEnabled = true
                    Log.e(
                        XPlayerLogTags.BRIDGE,
                        XPlayerDiagnosticLog.event(
                            "experience_rating_queue_failed",
                            "runId" to completed.runId,
                            "error" to XPlayerDiagnosticLog.throwable(error),
                        ),
                    )
                    Toast.makeText(
                        this,
                        "评分保存失败，请重试",
                        Toast.LENGTH_LONG,
                    ).show()
                }
            }
        }
        dialog.setOnDismissListener {
            if (ratingDialog === dialog) ratingDialog = null
        }
        ratingDialog = dialog
        dialog.show()
    }

    private fun stageReportAndAdvanceTest(
        completed: CompletedRunReport,
        rating: Int?,
    ) {
        val plan = checkNotNull(activeTestPlan) {
            "the randomized test was cancelled before report submission"
        }
        val campaign = checkNotNull(activeTestCampaign) {
            "the randomized campaign was cancelled before report submission"
        }
        val currentGroup = checkNotNull(plan.currentGroupOrNull()) {
            "the randomized test has no active group"
        }
        check(plan.testId == completed.testId &&
            currentGroup.groupIndex == completed.testGroupIndex &&
            currentGroup.algorithm == completed.config.algorithmMode
        ) {
            "the report no longer belongs to the active randomized group"
        }
        check((rating != null) == subjectiveRatingEnabledForTest) {
            "the report rating does not match the active test setting"
        }

        val report = ExperienceReportFactory.create(
            completed = completed,
            rating = rating,
            appVersionName = BuildConfig.VERSION_NAME,
            appVersionCode = BuildConfig.VERSION_CODE.toLong(),
        )
        val stageResult = roundReportAccumulator.stage(report)
        val completeRoundQueued = when (stageResult) {
            is RoundReportStageResult.Pending -> {
                check(currentGroup.groupIndex < currentGroup.groupCount) {
                    "the final selected group must produce a complete report batch"
                }
                logUi(
                    "experience_report_staged",
                    "runId" to completed.runId,
                    "testId" to stageResult.testId,
                    "groupIndex" to completed.testGroupIndex,
                    "groupCount" to completed.testGroupCount,
                    "stagedReports" to stageResult.stagedCount,
                    "uploadEligible" to false,
                    "subjectiveRatingEnabled" to subjectiveRatingEnabledForTest,
                    "rating" to rating,
                )
                false
            }
            is RoundReportStageResult.Complete -> {
                check(currentGroup.groupIndex == currentGroup.groupCount) {
                    "only the final selected group may publish a round batch"
                }
                reportUploader.enqueueCompleteRound(stageResult.batch)
                roundReportAccumulator.commit(stageResult.batch)
                logUi(
                    "experience_report_round_queued",
                    "testId" to stageResult.batch.testId,
                    "groupCount" to stageResult.batch.reportCount,
                    "reportIds" to stageResult.batch.reportIds.joinToString(","),
                    "subjectiveRatingEnabled" to subjectiveRatingEnabledForTest,
                    "uploadEligible" to true,
                )
                true
            }
        }

        val nextGroup = plan.completeCurrent(completed.config.algorithmMode)
        displayedCompletedGroups = plan.completedCount
        renderTestProgress()
        pendingCompletedRun = null
        ratingDialog?.dismiss()
        ratingDialog = null
        val savedLabel = if (completeRoundQueued) {
            "本轮 ${plan.groupCount} 组结果已进入上传队列"
        } else {
            "本组结果已暂存，完成 ${plan.groupCount} 组后上传"
        }
        stopPlayer(
            if (completeRoundQueued) {
                "Completed · complete round queued"
            } else {
                "Completed · report staged"
            },
            cancelTestPlan = false,
        )
        if (nextGroup != null) {
            check(!completeRoundQueued) {
                "a complete report batch cannot have another group in the same round"
            }
            logUi(
                "test_group_advanced",
                "campaignId" to campaign.campaignId,
                "roundIndex" to campaign.currentRoundIndex,
                "roundCount" to campaign.totalRoundCount,
                "testId" to plan.testId,
                "completedGroups" to plan.completedCount,
                "groupCount" to plan.groupCount,
                "subjectiveRatingEnabled" to subjectiveRatingEnabledForTest,
            )
            Toast.makeText(
                this,
                "$savedLabel · 已完成 ${plan.completedCount} / ${plan.groupCount} 组",
                Toast.LENGTH_SHORT,
            ).show()
            startCurrentTestGroup()
        } else {
            check(completeRoundQueued) {
                "a randomized round cannot complete before its report batch is queued"
            }
            val completedRoundIndex = campaign.currentRoundIndex
            logUi(
                "test_round_completed",
                "campaignId" to campaign.campaignId,
                "testId" to plan.testId,
                "roundIndex" to completedRoundIndex,
                "roundCount" to campaign.totalRoundCount,
                "seed" to plan.seed,
                "completedGroups" to plan.completedCount,
                "subjectiveRatingEnabled" to subjectiveRatingEnabledForTest,
            )
            val nextPlan = campaign.completeCurrentRound(plan)
            displayedCompletedRounds = campaign.completedRoundCount
            if (nextPlan != null) {
                activeTestPlan = nextPlan
                displayedCurrentRound = campaign.currentRoundIndex
                displayedCompletedGroups = 0
                renderCurrentSeed(nextPlan.seed)
                renderTestProgress()
                logUi(
                    "test_round_advanced",
                    "campaignId" to campaign.campaignId,
                    "completedRounds" to campaign.completedRoundCount,
                    "roundCount" to campaign.totalRoundCount,
                    "nextRoundIndex" to campaign.currentRoundIndex,
                    "nextTestId" to nextPlan.testId,
                    "nextSeed" to nextPlan.seed,
                )
                logUi(
                    "test_round_started",
                    "campaignId" to campaign.campaignId,
                    "testId" to nextPlan.testId,
                    "roundIndex" to campaign.currentRoundIndex,
                    "roundCount" to campaign.totalRoundCount,
                    "mode" to nextPlan.playbackMode.name,
                    "seed" to nextPlan.seed,
                    "groupCount" to nextPlan.groupCount,
                    "subjectiveRatingEnabled" to subjectiveRatingEnabledForTest,
                    "algorithmOrder" to nextPlan.algorithmOrder.joinToString(",") {
                        it.nativeName
                    },
                )
                Toast.makeText(
                    this,
                    "第 $completedRoundIndex / ${campaign.totalRoundCount} 轮完成，" +
                        "开始下一轮",
                    Toast.LENGTH_SHORT,
                ).show()
                startCurrentTestGroup()
            } else {
                val campaignId = campaign.campaignId
                activeTestPlan = null
                activeTestCampaign = null
                activeFeedEndpoint = null
                displayedCurrentRound = displayedTotalRounds
                displayedCompletedGroups = plan.groupCount
                renderTestProgress()
                logUi(
                    "test_campaign_completed",
                    "campaignId" to campaignId,
                    "completedRounds" to displayedCompletedRounds,
                    "roundCount" to displayedTotalRounds,
                )
                stateText.text = "$displayedTotalRounds 轮测试已全部完成"
                interactiveStateText.text = stateText.text
                modeBadge.text = "XPlayer · 已完成 $displayedTotalRounds / " +
                    "$displayedTotalRounds 轮"
                Toast.makeText(
                    this,
                    "$displayedTotalRounds 轮测试已完成，报告将自动上传",
                    Toast.LENGTH_LONG,
                ).show()
            }
        }
    }

    private fun renderTelemetry(state: XPlayerTelemetryState) {
        val playback = XPlayerTelemetryFormatter.playback(state)
        val interactiveRenderer =
            activeConfig?.playbackMode == PlaybackMode.INTERACTIVE_PLAYER
        val download = XPlayerTelemetryFormatter.download(state, interactiveRenderer)
        stateText.text = playback
        interactiveStateText.text = playback
        ttffText.text = XPlayerTelemetryFormatter.ttff(state)
        downloadText.text = download
        interactiveDownloadText.text = download
        bandwidthEstimateText.text = buildString {
            append(XPlayerTelemetryFormatter.estimatedBandwidth(state))
            append('\n')
            append(XPlayerTelemetryFormatter.pathBandwidths(state))
        }
        val showAmphiAllocation = activeConfig?.algorithmMode == AlgorithmMode.AMPHI
        amphiAllocationText.visibility =
            if (showAmphiAllocation) View.VISIBLE else View.GONE
        amphiAllocationText.text = if (showAmphiAllocation) {
            XPlayerTelemetryFormatter.amphiBandwidthAllocation(state)
        } else {
            ""
        }
        val cache = state.cache
        if (cache == null) {
            interactiveCacheGrid.clearSnapshot()
        } else {
            interactiveCacheGrid.updateSnapshot(cache)
        }
        interactiveCacheSummary.text = XPlayerTelemetryFormatter.cacheSummary(state)
        state.playback?.let { renderProgress(it.playedTimeSec, it.bufferedTimeSec) }
    }

    private fun renderProgress(playedSec: Double, bufferAheadSec: Double) {
        val totalSec = max(1.0, metaChunkCount * metaChunkDurationSec)
        playProgress.progress = (playedSec / totalSec * playProgress.max)
            .toInt().coerceIn(0, playProgress.max)
        bufferProgress.progress = ((playedSec + bufferAheadSec) / totalSec * bufferProgress.max)
            .toInt().coerceIn(0, bufferProgress.max)
        interactivePlayProgress.progress = (playedSec / totalSec * interactivePlayProgress.max)
            .toInt().coerceIn(0, interactivePlayProgress.max)
        interactiveBufferProgress.progress =
            ((playedSec + bufferAheadSec) / totalSec * interactiveBufferProgress.max)
                .toInt().coerceIn(0, interactiveBufferProgress.max)
    }

    private fun startVideoRenderer(config: XPlayerConfig) {
        if (activeConfig !== config || interactiveController != null ||
            simulationController != null
        ) return
        val session = facade ?: return
        val diagnosticSessionId = activeDiagnosticSessionId ?: return
        try {
            logUi(
                "renderer_start_requested",
                "mode" to config.playbackMode.name,
                "sourceCount" to config.videoSources.size,
            )
            if (config.playbackMode == PlaybackMode.INTERACTIVE_PLAYER) {
                interactiveController = InteractivePlayerController(
                    context = this,
                    pager = videoPager,
                    seekBar = seekPlayback,
                    positionLabel = positionText,
                    durationLabel = durationText,
                    rendererState = rendererState,
                    facade = session,
                    config = config,
                    diagnosticSessionId = diagnosticSessionId,
                    onFatalError = { _, error ->
                        handleRendererFailure(
                            diagnosticSessionId = diagnosticSessionId,
                            message = "Interactive video renderer failed",
                            error = error,
                        )
                    },
                )
            } else {
                simulationController = SeededSimulationRendererController(
                    context = this,
                    pager = videoPager,
                    seekBar = seekPlayback,
                    positionLabel = positionText,
                    durationLabel = durationText,
                    rendererState = rendererState,
                    facade = session,
                    config = config,
                    logicalVideoCount = PLAYABLE_VIDEO_COUNT,
                    diagnosticSessionId = diagnosticSessionId,
                    initialPlayback = latestSimulationPlayback,
                    onFatalError = { _, error ->
                        handleRendererFailure(
                            diagnosticSessionId = diagnosticSessionId,
                            message = "Seeded video renderer failed",
                            error = error,
                        )
                    },
                )
            }
            logUi("renderer_started")
        } catch (error: Throwable) {
            showFatalError("Unable to start video renderer", error)
        }
    }

    /**
     * A decoder/Surface/Media3 failure is not evidence that QUIC failed.
     * Retrying the transport here would misclassify a successful connection
     * and cannot repair an unsupported or incorrectly grouped rendition.
     */
    private fun handleRendererFailure(
        diagnosticSessionId: Long,
        message: String,
        error: Throwable?,
    ) {
        if (activeDiagnosticSessionId != diagnosticSessionId) return
        logUi(
            "renderer_failure_no_quic_retry",
            "transport" to RunTransportMode.QUIC.name,
            "reason" to "renderer_not_transport",
            "error" to XPlayerDiagnosticLog.throwable(error),
        )
        showFatalError(message, error)
    }

    private fun renderIdleMode() {
        if (isRunActive() || playlistLoading) return
        videoPager.visibility = View.GONE
        rendererControls.visibility = View.GONE
        setInteractiveTelemetryVisible(false)
        simulationPanel.visibility = View.GONE
        stateText.text = ""
        modeBadge.text = "XPlayer · Ready"
    }

    private fun requestManualReportUpload() {
        reportUploader.retryPending()
        logUi("manual_report_upload_requested")
        Toast.makeText(
            this,
            "已触发待上传结果重试",
            Toast.LENGTH_SHORT,
        ).show()
    }

    private fun showRemoteReportStatisticsRangePicker() {
        val labels = arrayOf(
            "全部",
            "最近 1 小时",
            "最近 6 小时",
            "最近 24 小时",
            "最近 72 小时",
            "最近 168 小时",
            "自定义小时区间",
        )
        val initial = when (val range = remoteStatisticsTimeRange) {
            RemoteReportStatisticsTimeRange.All -> 0
            is RemoteReportStatisticsTimeRange.HoursAgo -> when {
                range.newerHoursAgo != 0 -> 6
                range.olderHoursAgo == 1 -> 1
                range.olderHoursAgo == 6 -> 2
                range.olderHoursAgo == 24 -> 3
                range.olderHoursAgo == 72 -> 4
                range.olderHoursAgo == 168 -> 5
                else -> 6
            }
        }
        var selected = initial
        AlertDialog.Builder(this)
            .setTitle("远程统计时间范围")
            .setSingleChoiceItems(labels, initial) { _, which -> selected = which }
            .setPositiveButton("查询") { _, _ ->
                when (selected) {
                    0 -> requestRemoteReportStatistics(RemoteReportStatisticsTimeRange.All)
                    1 -> requestRemoteReportStatistics(
                        RemoteReportStatisticsTimeRange.HoursAgo(1),
                    )
                    2 -> requestRemoteReportStatistics(
                        RemoteReportStatisticsTimeRange.HoursAgo(6),
                    )
                    3 -> requestRemoteReportStatistics(
                        RemoteReportStatisticsTimeRange.HoursAgo(24),
                    )
                    4 -> requestRemoteReportStatistics(
                        RemoteReportStatisticsTimeRange.HoursAgo(72),
                    )
                    5 -> requestRemoteReportStatistics(
                        RemoteReportStatisticsTimeRange.HoursAgo(168),
                    )
                    else -> showCustomRemoteReportStatisticsRange()
                }
            }
            .setNegativeButton("取消", null)
            .show()
    }

    private fun showCustomRemoteReportStatisticsRange() {
        val current = remoteStatisticsTimeRange as?
            RemoteReportStatisticsTimeRange.HoursAgo
        val padding = (20 * resources.displayMetrics.density).toInt()
        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(padding, padding / 2, padding, 0)
        }
        val explanation = TextView(this).apply {
            text = "按服务端接收时间查询：[较早边界, 较近边界)。" +
                "例如 48 和 24 表示 48–24 小时前。"
        }
        val olderInput = EditText(this).apply {
            hint = "较早边界（小时前）"
            inputType = InputType.TYPE_CLASS_NUMBER
            setText((current?.olderHoursAgo ?: 24).toString())
            selectAll()
        }
        val newerInput = EditText(this).apply {
            hint = "较近边界（小时前，可为 0）"
            inputType = InputType.TYPE_CLASS_NUMBER
            setText((current?.newerHoursAgo ?: 0).toString())
        }
        container.addView(explanation)
        container.addView(olderInput)
        container.addView(newerInput)

        val dialog = AlertDialog.Builder(this)
            .setTitle("自定义小时区间")
            .setView(container)
            .setPositiveButton("查询", null)
            .setNegativeButton("取消", null)
            .create()
        dialog.setOnShowListener {
            dialog.getButton(DialogInterface.BUTTON_POSITIVE).setOnClickListener {
                val older = olderInput.text?.toString()?.trim()?.toIntOrNull()
                val newer = newerInput.text?.toString()?.trim()?.toIntOrNull()
                if (older == null || newer == null || newer < 0 || older <= newer ||
                    older > RemoteReportStatisticsTimeRange.MAX_HOURS_AGO
                ) {
                    olderInput.error = "须大于较近边界，最大 " +
                        RemoteReportStatisticsTimeRange.MAX_HOURS_AGO
                    newerInput.error = "须为非负整数"
                    return@setOnClickListener
                }
                dialog.dismiss()
                requestRemoteReportStatistics(
                    RemoteReportStatisticsTimeRange.HoursAgo(older, newer),
                )
            }
        }
        dialog.show()
    }

    private fun requestRemoteReportStatistics(range: RemoteReportStatisticsTimeRange) {
        remoteStatisticsTimeRange = range
        remoteReportStatisticsButton.isEnabled = false
        logUi(
            "remote_report_statistics_requested",
            "range" to remoteStatisticsRangeLabel(range),
        )
        reportUploader.readRemoteAlgorithmStatistics(range) { result ->
            runOnUiThread {
                if (isFinishing || isDestroyed) return@runOnUiThread
                remoteReportStatisticsButton.isEnabled = !isRunActive() && !playlistLoading
                result.fold(
                    onSuccess = { snapshot ->
                        snapshot.algorithms.forEach { summary ->
                            val qoe = summary.metric(RemoteReferenceQoeMetric.QOE)
                            val waste = summary.metric(RemoteReferenceQoeMetric.WASTE_RATE)
                            val bitrate = summary.metric(
                                RemoteReferenceQoeMetric.AVERAGE_BITRATE_MBPS,
                            )
                            val rebuffer = summary.metric(
                                RemoteReferenceQoeMetric.REBUFFERING_TIME_SEC,
                            )
                            val ttff = summary.metric(RemoteReferenceQoeMetric.TTFF_SEC)
                            val switchPenalty = summary.metric(
                                RemoteReferenceQoeMetric.SWITCH_PENALTY,
                            )
                            logUi(
                                "remote_algorithm_statistics",
                                "range" to remoteStatisticsRangeLabel(range),
                                "algorithm" to summary.algorithm.nativeName,
                                "reports" to summary.reportCount,
                                "samples" to qoe.sampleCount,
                                "averageQoe" to qoe.average,
                                "averageWasteRate" to waste.average,
                                "averageBitrateMbps" to bitrate.average,
                                "averageRebufferingTimeSec" to rebuffer.average,
                                "averageTtffSec" to ttff.average,
                                "averageSwitchPenalty" to switchPenalty.average,
                            )
                        }
                        AlertDialog.Builder(this)
                            .setTitle("远程算法 QoE 统计")
                            .setMessage(formatRemoteReportStatistics(snapshot))
                            .setPositiveButton("关闭", null)
                            .show()
                    },
                    onFailure = { error ->
                        Log.e(
                            XPlayerLogTags.BRIDGE,
                            XPlayerDiagnosticLog.event(
                                "remote_report_statistics_failed",
                                "error" to XPlayerDiagnosticLog.throwable(error),
                            ),
                        )
                        Toast.makeText(
                            this,
                            "读取远程 QoE 统计失败",
                            Toast.LENGTH_LONG,
                        ).show()
                    }
                )
            }
        }
    }

    private fun formatRemoteReportStatistics(
        snapshot: RemoteAlgorithmStatisticsSnapshot,
    ): String = buildString {
        append("Reference QoE · ${remoteStatisticsWindowLabel(snapshot)}\n")
        append("有效 ${snapshot.referenceMetricReportCount} / ")
        append("报告 ${snapshot.totalReportCount}\n\n")
        snapshot.algorithms.forEachIndexed { index, summary ->
            val label = when (summary.algorithm) {
                AlgorithmMode.DASHLET -> "Dashlet"
                AlgorithmMode.DELOAD -> "DeLoad"
                AlgorithmMode.GAMORA -> "Gamora"
                AlgorithmMode.AMPHI -> "Amphi"
            }
            val qoeSamples = summary.metric(RemoteReferenceQoeMetric.QOE).sampleCount
            val wasteSamples = summary.metric(RemoteReferenceQoeMetric.WASTE_RATE).sampleCount
            append("▌$label  ·  样本 $qoeSamples / ${summary.reportCount}\n")
            append("QoE  ")
            append(remoteMetricValue(summary, RemoteReferenceQoeMetric.QOE, 4))
            append("     Waste  ")
            append(remoteMetricValue(summary, RemoteReferenceQoeMetric.WASTE_RATE, 2, "%", 100.0))
            if (wasteSamples != qoeSamples) append("（Waste 样本 $wasteSamples）")
            append("\n")
            append("码率  ")
            append(remoteMetricValue(summary, RemoteReferenceQoeMetric.AVERAGE_BITRATE_MBPS, 3, " Mbps"))
            append("\n")
            append("Rebuffer  ")
            append(remoteMetricValue(summary, RemoteReferenceQoeMetric.REBUFFERING_TIME_SEC, 3, " s"))
            append("     TTFF  ")
            append(remoteMetricValue(summary, RemoteReferenceQoeMetric.TTFF_SEC, 3, " s"))
            append("\n")
            append("Switch penalty  ")
            append(remoteMetricValue(summary, RemoteReferenceQoeMetric.SWITCH_PENALTY, 3, " Mbps"))
            if (index != snapshot.algorithms.lastIndex) append("\n\n")
        }
        if (snapshot.missingReferenceMetricReportCount > 0) {
            append("\n\n未纳入平均值：")
            append("无 Reference 指标 ${snapshot.missingReferenceMetricReportCount} 份")
        }
    }

    private fun remoteMetricValue(
        summary: RemoteAlgorithmMetricSummary,
        metric: RemoteReferenceQoeMetric,
        decimals: Int,
        suffix: String = "",
        multiplier: Double = 1.0,
    ): String {
        val value = summary.metric(metric)
        val average = value.average ?: return "—"
        return String.format(
            Locale.US,
            "%.${decimals}f%s",
            average * multiplier,
            suffix,
        )
    }

    private fun remoteStatisticsRangeLabel(range: RemoteReportStatisticsTimeRange): String =
        when (range) {
            RemoteReportStatisticsTimeRange.All -> "all"
            is RemoteReportStatisticsTimeRange.HoursAgo ->
                "${range.olderHoursAgo}-${range.newerHoursAgo}_hours_ago"
        }

    private fun remoteStatisticsWindowLabel(
        snapshot: RemoteAlgorithmStatisticsSnapshot,
    ): String {
        val fromMs = snapshot.fromMs ?: return "全部"
        val toMs = snapshot.toMs ?: return "全部"
        val formatter = SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.getDefault())
        return "${formatter.format(Date(fromMs))} 至 ${formatter.format(Date(toMs))}" +
            "（服务端接收时间）"
    }

    private fun renderTestProgress() {
        val groupCount = activeTestPlan?.groupCount ?: selectedTestAlgorithms().size
        val progress = when {
            displayedCompletedRounds == displayedTotalRounds &&
                displayedCurrentRound > 0 ->
                "测试进度：已完成 $displayedCompletedRounds / " +
                    "$displayedTotalRounds 轮 · 本轮 " +
                    "$displayedCompletedGroups / $groupCount 组"
            displayedCurrentRound > 0 ->
                "测试进度：第 $displayedCurrentRound / $displayedTotalRounds 轮 · " +
                    "本轮 $displayedCompletedGroups / " +
                    "$groupCount 组"
            else ->
                "测试进度：0 / $displayedTotalRounds 轮 · 本轮 0 / " +
                    "$groupCount 组"
        }
        val algorithmSuffix = activeTestPlan
            ?.currentGroupOrNull()
            ?.algorithm
            ?.nativeName
            ?.takeIf { !subjectiveRatingEnabledForTest }
            ?.let { " · 当前算法：$it" }
            .orEmpty()
        testProgressText.text = progress + algorithmSuffix
    }

    private fun renderCurrentSeed(seed: Int?) {
        currentSeedText.text = if (seed == null) {
            "Seed：每轮自动生成"
        } else {
            "当前 Seed：$seed"
        }
    }

    private fun renderRunning(running: Boolean) {
        val videoRunning = running && activeConfig != null
        val landscape = resources.configuration.orientation ==
            Configuration.ORIENTATION_LANDSCAPE
        startButton.isEnabled = !running
        // The single stop/reset control is also useful before Start, and must
        // remain available while a retry is waiting between QUIC attempts.
        stopButton.isEnabled = true
        setEnabledRecursively(setupPanel, !running)
        progress.visibility = if (running) View.VISIBLE else View.GONE
        transportProtocolText.visibility = if (videoRunning) View.VISIBLE else View.GONE
        bandwidthEstimateText.visibility = if (videoRunning) View.VISIBLE else View.GONE
        if (videoRunning) renderTransportProtocol()
        videoPager.visibility = if (videoRunning) View.VISIBLE else View.GONE
        rendererControls.visibility = View.GONE
        setInteractiveTelemetryVisible(false)
        simulationPanel.visibility =
            if (running && !videoRunning) View.VISIBLE else View.GONE

        if (videoRunning) {
            setupExpanded = false
            interactiveTelemetryExpanded = !landscape
            setupPanel.visibility = View.GONE
            setInteractiveTelemetryVisible(interactiveTelemetryExpanded)
            settingsToggle.text = if (interactiveTelemetryExpanded) "Video" else "Stats"
            supportActionBar?.hide()
            setInteractiveFullscreen(true)
        } else if (!running) {
            setupExpanded = true
            setupPanel.visibility = View.VISIBLE
            settingsToggle.text = "Hide"
            supportActionBar?.show()
            setInteractiveFullscreen(false)
        }
    }

    /**
     * Docks telemetry below the decoded video instead of drawing it over the
     * player. The measured inset tracks font scale and the optional Amphi row.
     */
    private fun setInteractiveTelemetryVisible(visible: Boolean) {
        interactiveTelemetryPanel.visibility = if (visible) View.VISIBLE else View.GONE
        if (!visible) {
            updateVideoPagerBottomInset(0)
        } else {
            interactiveTelemetryPanel.post {
                if (interactiveTelemetryPanel.visibility == View.VISIBLE) {
                    updateVideoPagerBottomInset(interactiveTelemetryPanel.height)
                }
            }
        }

        val landscape = resources.configuration.orientation ==
            Configuration.ORIENTATION_LANDSCAPE
        rendererControls.visibility =
            if (videoPager.visibility == View.VISIBLE && !visible && !landscape) {
                View.VISIBLE
            } else {
                View.GONE
            }
    }

    private fun updateVideoPagerBottomInset(bottomInsetPx: Int) {
        val layoutParams = videoPager.layoutParams as? FrameLayout.LayoutParams ?: return
        val safeInset = bottomInsetPx.coerceAtLeast(0)
        if (layoutParams.bottomMargin == safeInset) return
        layoutParams.bottomMargin = safeInset
        videoPager.layoutParams = layoutParams
    }

    private fun stopPlayer(status: String, cancelTestPlan: Boolean = true) {
        cancelQuicStartupTimeout()
        cancelQuicRetry()
        playlistLoadGeneration += 1L
        playlistLoading = false
        val diagnosticSessionId = activeDiagnosticSessionId
        val plan = activeTestPlan
        val campaign = activeTestCampaign
        logUi(
            "session_stop",
            "status" to XPlayerDiagnosticLog.redactText(status),
            "testId" to plan?.testId,
            "campaignId" to campaign?.campaignId,
            "cancelTestPlan" to cancelTestPlan,
            "hadMonitor" to (networkMonitor != null),
            "hadRenderer" to (interactiveController != null || simulationController != null),
            "hadNativeSession" to (facade != null),
        )
        ratingDialog?.dismiss()
        ratingDialog = null
        pendingCompletedRun = null
        try {
            networkMonitor?.close()
        } catch (error: Throwable) {
            Log.w(
                XPlayerLogTags.NETWORK,
                XPlayerDiagnosticLog.event(
                    "network_monitor_close_failed",
                    "session" to diagnosticSessionId,
                    "error" to XPlayerDiagnosticLog.throwable(error),
                ),
            )
        }
        networkMonitor = null
        try {
            interactiveController?.close()
        } catch (error: Throwable) {
            Log.w(
                XPlayerLogTags.MEDIA3,
                XPlayerDiagnosticLog.event(
                    "renderer_close_failed",
                    "session" to diagnosticSessionId,
                    "error" to XPlayerDiagnosticLog.throwable(error),
                ),
            )
        }
        interactiveController = null
        try {
            simulationController?.close()
        } catch (error: Throwable) {
            Log.w(
                XPlayerLogTags.MEDIA3,
                XPlayerDiagnosticLog.event(
                    "seeded_renderer_close_failed",
                    "session" to diagnosticSessionId,
                    "error" to XPlayerDiagnosticLog.throwable(error),
                ),
            )
        }
        simulationController = null
        try {
            facade?.close()
        } catch (error: Throwable) {
            Log.w(
                XPlayerLogTags.BRIDGE,
                XPlayerDiagnosticLog.event(
                    "native_session_close_failed",
                    "session" to diagnosticSessionId,
                    "error" to XPlayerDiagnosticLog.throwable(error),
                ),
            )
        }
        facade = null
        if (diagnosticSessionId != null) logBridge("native_session_closed", diagnosticSessionId)
        activeConfig = null
        rendererStartGate = null
        activeRunId = null
        runStartedAtMs = 0L
        runStartedElapsedMs = 0L
        qoeRecorder = null
        latestSimulationPlayback = null
        quicStartupAttempt = 0
        quicStartupConfirmed = false
        metaChunkCount = 0
        metaChunkDurationSec = 0.0
        activePlaylistId = null
        playProgress.progress = 0
        bufferProgress.progress = 0
        interactivePlayProgress.progress = 0
        interactiveBufferProgress.progress = 0
        cacheGrid.clearSnapshot()
        interactiveCacheGrid.clearSnapshot()
        telemetryReducer.reset()
        nativeChangeGate.clear()
        nativeIntervalGate.clear()
        progress.visibility = View.GONE
        stateText.text = status
        interactiveStateText.text = status
        downloadText.text = ""
        interactiveDownloadText.text = ""
        ttffText.text = "TTFF：—"
        cacheSummary.text = "Cache grid · waiting for metadata"
        interactiveCacheSummary.text = "缓存窗口：等待元数据"
        renderRunning(false)
        modeBadge.text = "XPlayer · $status"
        activeDiagnosticSessionId = null
        if (cancelTestPlan) {
            discardIncompleteRoundReports(status)
            if (plan != null && !plan.isComplete) {
                logUi(
                    "test_round_cancelled",
                    "campaignId" to campaign?.campaignId,
                    "testId" to plan.testId,
                    "roundIndex" to campaign?.currentRoundIndex,
                    "roundCount" to campaign?.totalRoundCount,
                    "seed" to plan.seed,
                    "completedGroups" to plan.completedCount,
                )
            }
            if (campaign != null && !campaign.isComplete) {
                logUi(
                    "test_campaign_cancelled",
                    "campaignId" to campaign.campaignId,
                    "completedRounds" to campaign.completedRoundCount,
                    "roundCount" to campaign.totalRoundCount,
                )
            }
            activeTestCampaign = null
            activeTestPlan = null
            activeFeedEndpoint = null
            displayedCompletedGroups = 0
            displayedCompletedRounds = 0
            displayedCurrentRound = 0
            displayedTotalRounds = testRoundCountInput.text?.toString()?.trim()
                ?.toIntOrNull()
                ?.takeIf {
                    it in RandomizedAlgorithmTestCampaign.MIN_ROUND_COUNT..
                        RandomizedAlgorithmTestCampaign.MAX_ROUND_COUNT
                }
                ?: DEFAULT_TEST_ROUND_COUNT
            renderCurrentSeed(null)
        }
        renderTestProgress()
    }

    private fun discardIncompleteRoundReports(reason: String) {
        val discarded = roundReportAccumulator.discard() ?: return
        logUi(
            "incomplete_round_reports_discarded",
            "testId" to discarded.testId,
            "reportCount" to discarded.reportCount,
            "requiredReportCount" to discarded.requiredReportCount,
            "reason" to XPlayerDiagnosticLog.redactText(reason),
        )
    }

    /**
     * Returns the whole screen to a startable baseline. The currently visible
     * valid round count is deliberately retained. Seeds are campaign state,
     * so reset clears the current seed and the next Start generates a new one.
     */
    private fun resetAllPlayerState() {
        val retainedRoundCount = testRoundCountInput.text?.toString()?.trim()?.toIntOrNull()
            ?.takeIf {
                it in RandomizedAlgorithmTestCampaign.MIN_ROUND_COUNT..
                    RandomizedAlgorithmTestCampaign.MAX_ROUND_COUNT
            }
            ?: DEFAULT_TEST_ROUND_COUNT
        logUi(
            "reset_all_requested",
            "hadNativeSession" to (facade != null),
            "retainedRoundCount" to retainedRoundCount,
        )

        // stopPlayer is intentionally unconditional: its null-safe close path
        // makes this button idempotent before start, while running, and after a
        // previous stop/error/completion.
        stopPlayer("Initialized")
        // Feed metadata is never persisted or cached in the Activity. Every
        // group starts with a fresh QUIC GET, like a real short-video feed.

        playbackModes.check(R.id.rbSimulation)
        subjectiveRatingCheckBox.isChecked = false
        fourKVideoSourceCheckBox.isChecked = false
        testDashletCheckBox.isChecked = true
        testDeloadCheckBox.isChecked = true
        testGamoraCheckBox.isChecked = true
        testAmphiCheckBox.isChecked = true
        applyConfiguredFeedEndpoint(false)
        testRoundCountInput.setText(retainedRoundCount.toString())
        renderCurrentSeed(null)
        displayedCompletedGroups = 0
        displayedCompletedRounds = 0
        displayedCurrentRound = 0
        displayedTotalRounds = retainedRoundCount
        setupExpanded = true
        interactiveTelemetryExpanded = true

        seekPlayback.progress = 0
        positionText.text = "00:00"
        durationText.text = "--:--"
        rendererState.text = "Video renderer ready"

        // Re-render the empty reducer so both the visible simulation panel and
        // the hidden interactive overlay start from exactly the same baseline.
        renderTelemetry(telemetryReducer.reset())
        renderRunning(false)
        renderIdleMode()
        logUi(
            "reset_all_completed",
            "mode" to PlaybackMode.SEEDED_SIMULATION.name,
            "completedGroups" to displayedCompletedGroups,
            "groupCount" to selectedTestAlgorithms().size,
            "completedRounds" to displayedCompletedRounds,
            "roundCount" to displayedTotalRounds,
        )
    }

    private fun showFatalError(message: String, error: Throwable?) {
        Log.e(
            XPlayerLogTags.UI,
            uiMessage(
                "fatal_error",
                "message" to XPlayerDiagnosticLog.redactText(message),
                "error" to XPlayerDiagnosticLog.throwable(error),
            ),
        )
        if (isFinishing || isDestroyed) return
        runOnUiThread {
            val detail = XPlayerDiagnosticLog.redactText(error?.message).takeIf { it.isNotBlank() }
            Toast.makeText(this, "$message${detail?.let { ": $it" }.orEmpty()}", Toast.LENGTH_LONG).show()
            stopPlayer("Error: $message")
        }
    }

    private fun logNativeEvent(diagnosticSessionId: Long, event: NativePlayerEvent) {
        when (event) {
            is NativePlayerEvent.MetadataReady -> logBridge(
                "native_metadata_ready",
                diagnosticSessionId,
                "videoCount" to event.videoCount,
                "chunkCount" to event.chunkCount,
                "chunkDurationSec" to event.chunkDurationSec,
            )
            is NativePlayerEvent.Playback -> {
                val identity = "${event.videoIndex}:${event.chunkIndex}:${event.representationIndex}"
                if (nativeChangeGate.shouldLog("playback:$diagnosticSessionId", identity)) {
                    logBridge(
                        "native_playback",
                        diagnosticSessionId,
                        "epoch" to event.visitEpoch,
                        "video" to event.videoIndex,
                        "chunk" to event.chunkIndex,
                        "consumedIndex" to event.consumedIndex,
                        "transIndex" to event.transIndex,
                        "representation" to event.representationIndex,
                        "playedSec" to event.playedTimeSec,
                        "bufferedSec" to event.bufferedTimeSec,
                        "rebufferingSec" to event.rebufferingTimeSec,
                        "currentVideoTtffSec" to event.currentVideoTtffSec,
                        "totalTtffSec" to event.totalTtffSec,
                        "buffering" to event.buffering,
                        "paused" to event.paused,
                    )
                }
            }
            is NativePlayerEvent.Download -> {
                if (nativeIntervalGate.shouldLog(
                        "download:$diagnosticSessionId",
                        SystemClock.elapsedRealtime(),
                    )
                ) {
                    logBridge(
                        "native_download",
                        diagnosticSessionId,
                        "inflight" to event.inflight,
                        "queue" to event.queueSize,
                        "activeVideo" to event.activeVideoIndex,
                        "activeChunk" to event.activeChunkIndex,
                        "activeRepresentation" to event.activeRepresentationIndex,
                        "receivedBytes" to event.receivedBytes,
                        "transportReceivedBytes" to event.transportReceivedBytes,
                        "consumedBytes" to event.consumedBytes,
                        "qoe" to event.qoe,
                        "qoeValid" to event.qoeValid,
                        "wasteRate" to event.wasteRate,
                        "wasteRateValid" to event.wasteRateValid,
                        "snapshotSequence" to event.snapshotSequence,
                        "cacheSequence" to event.cacheSequence,
                        "cacheArraysPresent" to (event.cacheSnapshot != null),
                    )
                }
            }
            is NativePlayerEvent.Decision -> logBridge(
                "native_decision",
                diagnosticSessionId,
                "epoch" to event.visitEpoch,
                "video" to event.videoIndex,
                "chunk" to event.chunkIndex,
                "representation" to event.representationIndex,
                "representationId" to XPlayerDiagnosticLog.redactText(event.representationId),
            )
            is NativePlayerEvent.SegmentAvailable -> logBridge(
                "native_segment_available",
                diagnosticSessionId,
                "epoch" to event.visitEpoch,
                "video" to event.videoIndex,
                "chunk" to event.chunkIndex,
                "representation" to event.representationIndex,
            )
            is NativePlayerEvent.State -> {
                val state = XPlayerDiagnosticLog.redactText(event.description)
                if (nativeChangeGate.shouldLog("state:$diagnosticSessionId", state)) {
                    logBridge("native_state", diagnosticSessionId, "state" to state)
                }
            }
            is NativePlayerEvent.Completed -> logBridge(
                "native_completed",
                diagnosticSessionId,
                "result" to event.resultCode,
                "metricsBytes" to event.metricsJson.toByteArray(Charsets.UTF_8).size,
                "metricsFingerprint" to XPlayerDiagnosticLog.fingerprint(event.metricsJson),
            )
            is NativePlayerEvent.Error -> Log.e(
                XPlayerLogTags.BRIDGE,
                XPlayerDiagnosticLog.event(
                    "native_error",
                    "session" to diagnosticSessionId,
                    "message" to XPlayerDiagnosticLog.redactText(event.message),
                    "error" to XPlayerDiagnosticLog.throwable(event.cause),
                ),
            )
        }
    }

    private fun logUi(event: String, vararg fields: Pair<String, Any?>) {
        Log.i(XPlayerLogTags.UI, uiMessage(event, *fields))
    }

    private fun uiMessage(event: String, vararg fields: Pair<String, Any?>): String =
        XPlayerDiagnosticLog.event(
            event,
            "activity" to diagnosticActivityId,
            "session" to activeDiagnosticSessionId,
            *fields,
        )

    private fun logBridge(
        event: String,
        diagnosticSessionId: Long,
        vararg fields: Pair<String, Any?>,
    ) {
        Log.i(
            XPlayerLogTags.BRIDGE,
            XPlayerDiagnosticLog.event(event, "session" to diagnosticSessionId, *fields),
        )
    }

    private fun badge(state: String): String {
        val groupCount = activeTestPlan?.groupCount ?: selectedTestAlgorithms().size
        val activeGroup = (displayedCompletedGroups + 1)
            .coerceAtMost(groupCount.coerceAtLeast(1))
        val round = displayedCurrentRound.coerceAtLeast(1)
        val algorithmLabel = activeTestPlan
            ?.currentGroupOrNull()
            ?.algorithm
            ?.nativeName
            ?.takeIf { !subjectiveRatingEnabledForTest }
            ?.let { " · 当前算法：$it" }
            .orEmpty()
        return "第$round/${displayedTotalRounds}轮 " +
            "$activeGroup/${groupCount}组" +
            "$algorithmLabel\n$state"
    }

    private fun renderTransportProtocol() {
        transportProtocolText.text = "QUIC · UDP/443"
        transportProtocolText.setTextColor(0xFF8EF0B2.toInt())
    }

    private fun isRunActive(): Boolean = activeConfig != null && facade != null

    private fun setEnabledRecursively(view: View, enabled: Boolean) {
        view.isEnabled = enabled
        if (view is ViewGroup) {
            for (index in 0 until view.childCount) {
                setEnabledRecursively(view.getChildAt(index), enabled)
            }
        }
    }

    @Suppress("DEPRECATION")
    private fun setInteractiveFullscreen(enabled: Boolean) {
        immersivePlayback = enabled
        window.decorView.systemUiVisibility = if (enabled) {
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                View.SYSTEM_UI_FLAG_FULLSCREEN or
                View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE
        } else {
            View.SYSTEM_UI_FLAG_LAYOUT_STABLE
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus && immersivePlayback) setInteractiveFullscreen(true)
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        val videoRunning = isRunActive()
        if (videoRunning) {
            val landscape = newConfig.orientation == Configuration.ORIENTATION_LANDSCAPE
            interactiveTelemetryExpanded = !landscape
            setInteractiveTelemetryVisible(interactiveTelemetryExpanded)
            settingsToggle.text = if (interactiveTelemetryExpanded) "Video" else "Stats"
        }
        logUi(
            "configuration_changed",
            "orientation" to when (newConfig.orientation) {
                Configuration.ORIENTATION_LANDSCAPE -> "landscape"
                Configuration.ORIENTATION_PORTRAIT -> "portrait"
                else -> "undefined"
            },
            "videoRunning" to videoRunning,
            "telemetryExpanded" to interactiveTelemetryExpanded,
        )
    }

    override fun onStart() {
        super.onStart()
        activityForeground = true
        logUi(
            "activity_start",
            "hasNativeSession" to (facade != null),
            "hasRenderer" to (interactiveController != null || simulationController != null),
        )
        interactiveController?.setForeground(true)
        simulationController?.setForeground(true)
        if (rendererStartGate?.onForegroundChanged(true) == true) {
            activeConfig?.let(::startVideoRenderer)
        }
        maybeShowRatingDialog()
    }

    override fun onResume() {
        super.onResume()
        logUi("activity_resume")
    }

    override fun onPause() {
        logUi("activity_pause")
        super.onPause()
    }

    override fun onStop() {
        activityForeground = false
        logUi(
            "activity_stop",
            "hasNativeSession" to (facade != null),
            "hasRenderer" to (interactiveController != null || simulationController != null),
        )
        rendererStartGate?.onForegroundChanged(false)
        interactiveController?.setForeground(false)
        simulationController?.setForeground(false)
        super.onStop()
    }

    override fun onDestroy() {
        logUi("activity_destroy", "finishing" to isFinishing)
        stopPlayer("Destroyed")
        playlistExecutor.shutdownNow()
        super.onDestroy()
    }
}
