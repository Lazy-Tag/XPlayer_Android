package com.example.xquicdemo.xplayer.ui

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import android.view.GestureDetector
import android.view.MotionEvent
import android.widget.SeekBar
import android.widget.TextView
import androidx.media3.common.C
import androidx.media3.common.AudioAttributes
import androidx.media3.common.Format
import androidx.media3.common.MediaItem
import androidx.media3.common.PlaybackParameters
import androidx.media3.common.PlaybackException
import androidx.media3.common.Player
import androidx.media3.common.VideoSize
import androidx.media3.common.util.UnstableApi
import androidx.media3.exoplayer.ExoPlayer
import androidx.media3.exoplayer.DecoderReuseEvaluation
import androidx.media3.exoplayer.DefaultLoadControl
import androidx.media3.exoplayer.analytics.AnalyticsListener
import androidx.media3.exoplayer.dash.DashMediaSource
import androidx.media3.exoplayer.dash.DefaultDashChunkSource
import androidx.media3.exoplayer.trackselection.DefaultTrackSelector
import androidx.recyclerview.widget.RecyclerView
import androidx.viewpager2.widget.ViewPager2
import com.example.xquicdemo.xplayer.VideoSource
import com.example.xquicdemo.xplayer.XPlayerConfig
import com.example.xquicdemo.xplayer.diagnostics.XPlayerDiagnosticLog
import com.example.xquicdemo.xplayer.diagnostics.XPlayerLogTags
import com.example.xquicdemo.xplayer.media.NativeAbrTrackSelection
import com.example.xquicdemo.xplayer.media.NativeDecisionAwareDashChunkSource
import com.example.xquicdemo.xplayer.media.NativeXquicDataSource
import com.example.xquicdemo.xplayer.media.nativePlaybackMediaId
import com.example.xquicdemo.xplayer.nativebridge.InteractiveEventType
import com.example.xquicdemo.xplayer.nativebridge.NativeXPlayerFacade
import java.io.Closeable
import java.util.Locale

/**
 * Real vertical-feed player. Native XPlayer remains the only video ABR and
 * network authority; Media3 only parses, decodes and renders native bytes.
 */
@UnstableApi
class InteractivePlayerController(
    context: Context,
    private val pager: ViewPager2,
    private val seekBar: SeekBar,
    private val positionLabel: TextView,
    private val durationLabel: TextView,
    private val rendererState: TextView,
    private val facade: NativeXPlayerFacade,
    private val config: XPlayerConfig,
    private val diagnosticSessionId: Long,
    private val onFatalError: (String, Throwable?) -> Unit,
) : Closeable {

    private val mainHandler = Handler(Looper.getMainLooper())
    private val gestures = InteractiveGestureReducer(
        videoCount = config.videoSources.size,
        initialVisitEpoch = facade.currentRenderVisitEpoch,
    )
    private val rendererEvents = InteractiveRendererEventReducer()
    private val mediaAccess = requireNotNull(facade.mediaAccess) {
        "Interactive mode requires a native xquic media store"
    }

    private val adapter = InteractiveVideoPagerAdapter(
        itemCountProvider = { config.videoSources.size },
        itemLabelProvider = { position ->
            config.videoSources[position].title.ifBlank { "Video ${position + 1}" }
        },
    )
    private val trackSelector = DefaultTrackSelector(
        context,
        NativeAbrTrackSelection.Factory(
            access = mediaAccess,
        ),
    ).apply {
        // XPlayer's native ABR evaluates the encoded ladder, not the phone's
        // display resolution. DefaultTrackSelector otherwise constrains its
        // adaptive definition to the physical viewport and silently removes
        // decodable 2K/4K tracks on a 1080p display. Keep renderer capability
        // checks, but allow MediaCodec to downscale any supported rendition.
        setParameters(buildUponParameters().clearViewportSizeConstraints())
    }
    private val player = ExoPlayer.Builder(context)
        .setTrackSelector(trackSelector)
        .setLoadControl(InteractivePlaybackBufferPolicy.createLoadControl())
        .build()
        .apply { setAudioAttributes(AudioAttributes.DEFAULT, true) }

    private var activeVideoIndex = 0
    private var activeVisitEpoch = facade.currentRenderVisitEpoch
    private var pageSelectionInitialized = false
    private var userSeeking = false
    private var released = false
    private var terminal = false
    private var pagerTouchListener: RecyclerView.OnItemTouchListener? = null
    private var lastProgressPositionMs = C.TIME_UNSET
    private var lastProgressRealtimeMs = SystemClock.elapsedRealtime()
    private var stallWarningEmitted = false

    private val positionTicker = object : Runnable {
        override fun run() {
            if (released || terminal) return
            val positionMs = player.currentPosition.coerceAtLeast(0L)
            val durationMs = playableDurationMs()
            gestures.reduce(InteractiveGestureReducer.Input.Position(positionMs))
            facade.reportPosition(positionMs)
            renderPosition(positionMs, durationMs)
            observePlaybackProgress(positionMs)
            if (!terminal) mainHandler.postDelayed(this, POSITION_TICK_MS)
        }
    }

    private val analyticsListener = object : AnalyticsListener {
        override fun onVideoDecoderInitialized(
            eventTime: AnalyticsListener.EventTime,
            decoderName: String,
            initializedTimestampMs: Long,
            initializationDurationMs: Long,
        ) {
            logMedia(
                "video_decoder_initialized",
                "decoder" to decoderName,
                "initializationDurationMs" to initializationDurationMs,
            )
        }

        override fun onVideoInputFormatChanged(
            eventTime: AnalyticsListener.EventTime,
            format: Format,
            decoderReuseEvaluation: DecoderReuseEvaluation?,
        ) {
            logMedia(
                "video_input_format",
                "representationId" to format.id,
                "mime" to format.sampleMimeType,
                "codecs" to format.codecs,
                "bitrate" to format.bitrate,
                "width" to format.width,
                "height" to format.height,
                "decoderReuseResult" to decoderReuseEvaluation?.result,
            )
        }

        override fun onDroppedVideoFrames(
            eventTime: AnalyticsListener.EventTime,
            droppedFrames: Int,
            elapsedMs: Long,
        ) {
            if (droppedFrames <= 0) return
            Log.w(
                XPlayerLogTags.MEDIA3,
                mediaMessage(
                    "dropped_video_frames",
                    "count" to droppedFrames,
                    "elapsedMs" to elapsedMs,
                    "positionMs" to player.currentPosition.coerceAtLeast(0L),
                ),
            )
        }
    }

    private val pageCallback = object : ViewPager2.OnPageChangeCallback() {
        override fun onPageSelected(position: Int) {
            if (released || terminal) return
            if (!pageSelectionInitialized) {
                pageSelectionInitialized = true
                activeVideoIndex = position
                adapter.setActivePosition(position)
                logUi("page_selected_initial", "video" to position, "epoch" to activeVisitEpoch)
                return
            }
            if (position == activeVideoIndex) return

            val command = gestures.reduce(
                InteractiveGestureReducer.Input.PageSelected(
                    videoIndex = position,
                    leavingPositionMs = player.currentPosition.coerceAtLeast(0L),
                )
            ).filterIsInstance<InteractiveGestureReducer.Command.Navigate>().single()
            logUi(
                "navigate_request",
                "fromVideo" to activeVideoIndex,
                "toVideo" to command.toVideoIndex,
                "leavingPositionMs" to player.currentPosition.coerceAtLeast(0L),
                "restoredPositionMs" to command.restoredPositionMs,
                "expectedEpoch" to command.visitEpoch,
            )
            activeVideoIndex = command.toVideoIndex
            val epoch = facade.navigateTo(command.toVideoIndex, command.restoredPositionMs)
            check(epoch == command.visitEpoch) { "UI/native visit epoch diverged" }
            activeVisitEpoch = epoch
            logUi(
                "navigate_committed",
                "video" to activeVideoIndex,
                "epoch" to epoch,
                "restoredPositionMs" to command.restoredPositionMs,
            )
            // navigateTo has settled the old native visit. Reset renderer
            // callback state before replacing the Media3 source so a
            // BUFFERING -> BUFFERING replacement still starts the new visit.
            rendererEvents.reduce(InteractiveRendererEventReducer.Input.NavigationCommitted)
            adapter.setActivePosition(position)
            prepareVideo(
                position,
                epoch,
                command.restoredPositionMs,
                gestures.playing,
            )
        }
    }

    private val playerListener = object : Player.Listener {
        override fun onPlaybackStateChanged(playbackState: Int) {
            logMedia(
                "playback_state",
                "state" to playbackStateName(playbackState),
                "playWhenReady" to player.playWhenReady,
                "isPlaying" to player.isPlaying,
                "suppressionReason" to player.playbackSuppressionReason,
                "positionMs" to player.currentPosition.coerceAtLeast(0L),
                "bufferedPositionMs" to player.bufferedPosition.coerceAtLeast(0L),
                "totalBufferedDurationMs" to player.totalBufferedDuration.coerceAtLeast(0L),
                "isLoading" to player.isLoading,
            )
            reportBufferingState(playbackState)
            rendererState.text = when (playbackState) {
                Player.STATE_IDLE -> statusText("Idle")
                Player.STATE_BUFFERING -> statusText("Buffering")
                Player.STATE_READY -> statusText(if (player.isPlaying) "Playing" else "Ready / paused")
                Player.STATE_ENDED -> {
                    if (!terminal) {
                        // Claim terminal state before the synchronous native
                        // ENDED call. Native closes its owner loop in response,
                        // so no position/gesture callback may be submitted
                        // after this point even if COMPLETED delivery is late.
                        terminal = true
                        mainHandler.removeCallbacks(positionTicker)
                        pager.isUserInputEnabled = false
                        seekBar.isEnabled = false
                        logBridge(
                            "renderer_event",
                            "type" to InteractiveEventType.ENDED.name,
                            "positionMs" to player.currentPosition.coerceAtLeast(0L),
                        )
                        facade.reportRendererEvent(
                            InteractiveEventType.ENDED,
                            player.currentPosition,
                        )
                    }
                    statusText("Ended")
                }
                else -> statusText("Unknown")
            }
        }

        override fun onIsPlayingChanged(isPlaying: Boolean) {
            logMedia(
                "is_playing_changed",
                "isPlaying" to isPlaying,
                "playWhenReady" to player.playWhenReady,
                "state" to playbackStateName(player.playbackState),
                "positionMs" to player.currentPosition.coerceAtLeast(0L),
            )
            rendererState.text = statusText(if (isPlaying) "Playing" else "Paused")
        }

        override fun onPlayWhenReadyChanged(playWhenReady: Boolean, reason: Int) {
            logMedia(
                "play_when_ready_changed",
                "playWhenReady" to playWhenReady,
                "reason" to playWhenReadyReasonName(reason),
                "state" to playbackStateName(player.playbackState),
            )
        }

        override fun onPlaybackSuppressionReasonChanged(playbackSuppressionReason: Int) {
            logMedia(
                "playback_suppression_changed",
                "reason" to playbackSuppressionReason,
                "isPlaying" to player.isPlaying,
            )
        }

        override fun onMediaItemTransition(mediaItem: MediaItem?, reason: Int) {
            logMedia(
                "media_item_transition",
                "mediaId" to mediaItem?.mediaId,
                "reason" to mediaTransitionReasonName(reason),
            )
        }

        override fun onPlaybackParametersChanged(playbackParameters: PlaybackParameters) {
            logMedia(
                "playback_parameters_changed",
                "speed" to playbackParameters.speed,
                "pitch" to playbackParameters.pitch,
            )
        }

        override fun onVideoSizeChanged(videoSize: VideoSize) {
            logMedia(
                "video_size_changed",
                "width" to videoSize.width,
                "height" to videoSize.height,
                "rotationDegrees" to videoSize.unappliedRotationDegrees,
                "pixelRatio" to videoSize.pixelWidthHeightRatio,
            )
        }

        override fun onRenderedFirstFrame() {
            if (released || terminal) return
            val shouldReport = rendererEvents.reduce(
                InteractiveRendererEventReducer.Input.FirstFrameRendered
            ).contains(InteractiveRendererEventReducer.Command.FIRST_FRAME)
            if (shouldReport) {
                logMedia(
                    "first_frame",
                    "positionMs" to player.currentPosition.coerceAtLeast(0L),
                )
                logBridge(
                    "renderer_event",
                    "type" to InteractiveEventType.FIRST_FRAME.name,
                    "positionMs" to player.currentPosition.coerceAtLeast(0L),
                )
                facade.reportRendererEvent(InteractiveEventType.FIRST_FRAME, player.currentPosition)
                rendererState.text = statusText("First frame rendered")
            }
        }

        override fun onPlayerError(error: PlaybackException) {
            Log.e(
                XPlayerLogTags.MEDIA3,
                mediaMessage(
                    "player_error",
                    "errorCode" to error.errorCode,
                    "errorCodeName" to error.errorCodeName,
                    "error" to XPlayerDiagnosticLog.throwable(error),
                ),
            )
            onFatalError("Media3 renderer failed: ${error.errorCodeName}", error)
        }
    }

    init {
        require(config.videoSources.isNotEmpty())
        logMedia(
            "controller_create",
            "sourceCount" to config.videoSources.size,
            "algorithm" to config.algorithmMode.nativeName,
            "reinjection" to config.reinjection,
            "initialEpoch" to activeVisitEpoch,
        )
        pager.orientation = ViewPager2.ORIENTATION_VERTICAL
        // A previous seeded-mirror run intentionally disables gestures and
        // seeking.  Each interactive controller owns these shared views for
        // its lifetime, so restore the interactive contract explicitly.
        pager.isUserInputEnabled = true
        seekBar.isEnabled = true
        pager.offscreenPageLimit = 1
        pager.adapter = adapter
        pager.registerOnPageChangeCallback(pageCallback)

        adapter.setPlayer(player)
        player.addListener(playerListener)
        player.addAnalyticsListener(analyticsListener)
        player.playWhenReady = true
        installGestureObserver(context)
        installSeekBar()
        prepareVideo(
            videoIndex = 0,
            epoch = facade.currentRenderVisitEpoch,
            positionMs = gestures.savedPositionMs(0),
        )
        mainHandler.post(positionTicker)
    }

    fun setForeground(foreground: Boolean) {
        if (released || terminal) return
        gestures.reduce(InteractiveGestureReducer.Input.Position(player.currentPosition.coerceAtLeast(0L)))
        val command = gestures.reduce(
            if (foreground) InteractiveGestureReducer.Input.Foreground
            else InteractiveGestureReducer.Input.Background
        ).filterIsInstance<InteractiveGestureReducer.Command.ForegroundChanged>().singleOrNull()
            ?: return
        logUi(
            "foreground_changed",
            "foreground" to command.foreground,
            "resumeRenderer" to command.resumeRenderer,
            "positionMs" to command.positionMs,
        )
        facade.setForeground(command.foreground, command.positionMs)
        if (command.foreground) {
            if (command.resumeRenderer) player.play()
        } else {
            player.pause()
        }
    }

    override fun close() {
        if (released) return
        released = true
        terminal = true
        logMedia(
            "controller_close",
            "positionMs" to player.currentPosition.coerceAtLeast(0L),
            "state" to playbackStateName(player.playbackState),
        )
        mainHandler.removeCallbacksAndMessages(null)
        var failure: Throwable? = null
        // NativeAbrTrackSelection and DataSource reads may be blocked. Closing
        // native access first wakes both before Player.release waits for Loader.
        try {
            mediaAccess.close()
        } catch (error: Throwable) {
            failure = error
        }
        pager.unregisterOnPageChangeCallback(pageCallback)
        pagerTouchListener?.let { listener ->
            (pager.getChildAt(0) as? RecyclerView)?.removeOnItemTouchListener(listener)
        }
        pagerTouchListener = null
        seekBar.setOnSeekBarChangeListener(null)
        player.removeListener(playerListener)
        player.removeAnalyticsListener(analyticsListener)
        adapter.release()
        pager.adapter = null
        try {
            player.release()
        } catch (error: Throwable) {
            if (failure == null) failure = error else failure.addSuppressed(error)
        }
        if (failure != null) {
            Log.e(
                XPlayerLogTags.MEDIA3,
                mediaMessage(
                    "controller_close_failed",
                    "error" to XPlayerDiagnosticLog.throwable(failure),
                ),
            )
            throw failure
        }
        logMedia("controller_closed")
    }

    /**
     * Quiesces every renderer-to-native producer while retaining the last
     * decoded frame behind the rating dialog. This is idempotent and is also
     * called from the native COMPLETED event as a second line of defense.
     */
    fun onNativeCompleted() {
        if (released || terminal) return
        terminal = true
        mainHandler.removeCallbacks(positionTicker)
        pager.isUserInputEnabled = false
        seekBar.isEnabled = false
        player.pause()
        rendererState.text = statusText("Completed")
    }

    private fun prepareVideo(
        videoIndex: Int,
        epoch: Long,
        positionMs: Long,
        resumeWhenReady: Boolean = true,
    ) {
        val source = config.videoSources[videoIndex]
        logMedia(
            "media_prepare",
            "targetVideo" to videoIndex,
            "targetEpoch" to epoch,
            "positionMs" to positionMs,
            "resumeWhenReady" to resumeWhenReady,
            "source" to XPlayerDiagnosticLog.safeSource(source.mpdUrl),
        )
        val dataSourceFactory = NativeXquicDataSource.Factory(
            access = mediaAccess,
            videoIndex = videoIndex,
            renderVisitEpoch = epoch,
        )
        val dashChunkSourceFactory = NativeDecisionAwareDashChunkSource.Factory(
            DefaultDashChunkSource.Factory(
                dataSourceFactory,
                /* maxSegmentsPerLoad= */ 1,
            )
        )
        val mediaSource = DashMediaSource.Factory(
            dashChunkSourceFactory,
            dataSourceFactory,
        ).createMediaSource(
            MediaItem.Builder()
                .setMediaId(nativePlaybackMediaId(videoIndex, epoch))
                .setUri(source.mpdUrl)
                .build()
        )

        player.setMediaSource(mediaSource, positionMs)
        resetStallWatchdog(positionMs)
        player.prepare()
        player.playWhenReady = resumeWhenReady
        // Media3 can keep STATE_BUFFERING across source replacement without a
        // state-change callback. Sampling after prepare closes that callback
        // gap; the reducer makes this idempotent if Media3 did notify us.
        reportBufferingState(player.playbackState)
        rendererState.text = statusText("Opening native MPD")
    }

    private fun installGestureObserver(context: Context) {
        val recyclerView = pager.getChildAt(0) as RecyclerView
        val detector = GestureDetector(
            context,
            object : GestureDetector.SimpleOnGestureListener() {
                override fun onDown(event: MotionEvent): Boolean = true

                override fun onSingleTapConfirmed(event: MotionEvent): Boolean {
                    if (released || terminal) return false
                    gestures.reduce(
                        InteractiveGestureReducer.Input.Position(player.currentPosition.coerceAtLeast(0L))
                    )
                    when (val command = gestures.reduce(InteractiveGestureReducer.Input.Tap).singleOrNull()) {
                        is InteractiveGestureReducer.Command.Pause -> {
                            logUi("tap_pause", "positionMs" to command.positionMs)
                            facade.pause(command.positionMs)
                            player.pause()
                        }
                        is InteractiveGestureReducer.Command.Resume -> {
                            logUi("tap_resume", "positionMs" to command.positionMs)
                            facade.resume(command.positionMs)
                            player.play()
                        }
                        else -> Unit
                    }
                    return true
                }

                override fun onLongPress(event: MotionEvent) {
                    if (released || terminal) return
                    gestures.reduce(
                        InteractiveGestureReducer.Input.Position(player.currentPosition.coerceAtLeast(0L))
                    )
                    val command = gestures.reduce(InteractiveGestureReducer.Input.HoldStarted)
                        .filterIsInstance<InteractiveGestureReducer.Command.SetSpeed>()
                        .singleOrNull() ?: return
                    logUi(
                        "hold_speed_started",
                        "speed" to command.speed,
                        "positionMs" to command.positionMs,
                    )
                    facade.setPlaybackSpeed(command.speed, command.positionMs)
                    player.setPlaybackSpeed(command.speed)
                    rendererState.text = statusText("${command.speed.toInt()}× hold")
                }
            },
        )
        val listener = object : RecyclerView.SimpleOnItemTouchListener() {
            override fun onInterceptTouchEvent(rv: RecyclerView, event: MotionEvent): Boolean {
                detector.onTouchEvent(event)
                restoreSpeedOnRelease(event)
                return false
            }

            override fun onTouchEvent(rv: RecyclerView, event: MotionEvent) {
                detector.onTouchEvent(event)
                restoreSpeedOnRelease(event)
            }
        }
        pagerTouchListener = listener
        recyclerView.addOnItemTouchListener(listener)
    }

    private fun restoreSpeedOnRelease(event: MotionEvent) {
        if (released || terminal) return
        if (event.actionMasked != MotionEvent.ACTION_UP &&
            event.actionMasked != MotionEvent.ACTION_CANCEL
        ) return
        gestures.reduce(
            InteractiveGestureReducer.Input.Position(player.currentPosition.coerceAtLeast(0L))
        )
        val command = gestures.reduce(InteractiveGestureReducer.Input.HoldEnded)
            .filterIsInstance<InteractiveGestureReducer.Command.SetSpeed>()
            .singleOrNull() ?: return
        logUi(
            "hold_speed_ended",
            "speed" to command.speed,
            "positionMs" to command.positionMs,
        )
        facade.setPlaybackSpeed(command.speed, command.positionMs)
        player.setPlaybackSpeed(command.speed)
        rendererState.text = statusText(if (player.isPlaying) "Playing" else "Paused")
    }

    private fun installSeekBar() {
        seekBar.setOnSeekBarChangeListener(
            object : SeekBar.OnSeekBarChangeListener {
                override fun onStartTrackingTouch(seekBar: SeekBar) {
                    if (released || terminal) return
                    userSeeking = true
                    logUi(
                        "seek_drag_started",
                        "positionMs" to player.currentPosition.coerceAtLeast(0L),
                    )
                }

                override fun onProgressChanged(seekBar: SeekBar, progress: Int, fromUser: Boolean) {
                    if (!fromUser || released || terminal) return
                    val durationMs = playableDurationMs().takeIf { it > 0L } ?: return
                    positionLabel.text = formatTime(durationMs * progress / seekBar.max)
                }

                override fun onStopTrackingTouch(seekBar: SeekBar) {
                    if (released || terminal) {
                        userSeeking = false
                        return
                    }
                    val durationMs = playableDurationMs().takeIf { it > 0L }
                    if (durationMs != null) {
                        val targetMs = durationMs * seekBar.progress / seekBar.max
                        val command = gestures.reduce(InteractiveGestureReducer.Input.Seek(targetMs))
                            .filterIsInstance<InteractiveGestureReducer.Command.Seek>()
                            .single()
                        logUi(
                            "seek_request",
                            "positionMs" to command.positionMs,
                            "expectedEpoch" to command.visitEpoch,
                        )
                        val epoch = facade.seekTo(command.positionMs)
                        check(epoch == command.visitEpoch) { "UI/native seek epoch diverged" }
                        activeVisitEpoch = epoch
                        logUi(
                            "seek_committed",
                            "positionMs" to command.positionMs,
                            "epoch" to epoch,
                        )
                        rendererEvents.reduce(InteractiveRendererEventReducer.Input.SeekCommitted)
                        // The visit epoch is captured by each DataSource.Factory. Rebuild
                        // the source so every post-seek MPD/range read carries the new epoch.
                        prepareVideo(activeVideoIndex, epoch, command.positionMs, gestures.playing)
                    }
                    userSeeking = false
                }
            }
        )
    }

    private fun renderPosition(positionMs: Long, durationMs: Long) {
        if (!userSeeking) {
            seekBar.progress = if (durationMs > 0L) {
                (positionMs * seekBar.max / durationMs).toInt().coerceIn(0, seekBar.max)
            } else {
                0
            }
            positionLabel.text = formatTime(positionMs)
        }
        durationLabel.text = if (durationMs > 0L) formatTime(durationMs) else "--:--"
    }

    private fun playableDurationMs(): Long {
        val nativeDurationUs = mediaAccess.playableDurationUs()
        if (nativeDurationUs != null && nativeDurationUs > 0L) {
            return nativeDurationUs / 1_000L
        }
        return player.duration.takeIf { it != C.TIME_UNSET }
            ?.coerceAtLeast(0L) ?: 0L
    }

    private fun resetStallWatchdog(positionMs: Long) {
        lastProgressPositionMs = positionMs
        lastProgressRealtimeMs = SystemClock.elapsedRealtime()
        stallWarningEmitted = false
    }

    private fun observePlaybackProgress(positionMs: Long) {
        val nowMs = SystemClock.elapsedRealtime()
        if (player.playbackState != Player.STATE_READY || !player.isPlaying) {
            resetStallWatchdog(positionMs)
            return
        }
        if (lastProgressPositionMs == C.TIME_UNSET ||
            positionMs < lastProgressPositionMs ||
            positionMs - lastProgressPositionMs >= MIN_PROGRESS_MS
        ) {
            resetStallWatchdog(positionMs)
            return
        }
        if (!stallWarningEmitted && nowMs - lastProgressRealtimeMs >= STALL_WARNING_AFTER_MS) {
            stallWarningEmitted = true
            Log.w(
                XPlayerLogTags.MEDIA3,
                mediaMessage(
                    "playback_position_stalled",
                    "positionMs" to positionMs,
                    "bufferedPositionMs" to player.bufferedPosition.coerceAtLeast(0L),
                    "totalBufferedDurationMs" to player.totalBufferedDuration.coerceAtLeast(0L),
                    "state" to playbackStateName(player.playbackState),
                    "isLoading" to player.isLoading,
                    "stallMs" to nowMs - lastProgressRealtimeMs,
                ),
            )
        }
    }

    private fun reportBufferingState(playbackState: Int) {
        if (released || terminal) return
        rendererEvents.reduce(
            InteractiveRendererEventReducer.Input.BufferingChanged(
                playbackState == Player.STATE_BUFFERING
            )
        ).forEach { command ->
            val type = when (command) {
                InteractiveRendererEventReducer.Command.BUFFERING_START ->
                    InteractiveEventType.BUFFERING_START
                InteractiveRendererEventReducer.Command.BUFFERING_END ->
                    InteractiveEventType.BUFFERING_END
                InteractiveRendererEventReducer.Command.FIRST_FRAME -> return@forEach
            }
            val positionMs = player.currentPosition.coerceAtLeast(0L)
            logBridge(
                "renderer_event",
                "type" to type.name,
                "positionMs" to positionMs,
                // Media3 reports the joint decodable A/V buffer here. Native
                // playback snapshots only describe downloaded video media and
                // can extend past this boundary while companion audio waits.
                "media3BufferedPositionMs" to player.bufferedPosition.coerceAtLeast(0L),
                "media3BufferAheadMs" to player.totalBufferedDuration.coerceAtLeast(0L),
                "isLoading" to player.isLoading,
            )
            facade.reportRendererEvent(type, positionMs)
        }
    }

    private fun logUi(event: String, vararg fields: Pair<String, Any?>) {
        Log.i(XPlayerLogTags.UI, message(event, *fields))
    }

    private fun logMedia(event: String, vararg fields: Pair<String, Any?>) {
        Log.i(XPlayerLogTags.MEDIA3, mediaMessage(event, *fields))
    }

    private fun logBridge(event: String, vararg fields: Pair<String, Any?>) {
        Log.i(XPlayerLogTags.BRIDGE, message(event, *fields))
    }

    private fun mediaMessage(event: String, vararg fields: Pair<String, Any?>): String =
        message(event, *fields)

    private fun message(event: String, vararg fields: Pair<String, Any?>): String =
        XPlayerDiagnosticLog.event(
            event,
            "session" to diagnosticSessionId,
            "video" to activeVideoIndex,
            "epoch" to activeVisitEpoch,
            *fields,
        )

    private fun playbackStateName(state: Int): String = when (state) {
        Player.STATE_IDLE -> "IDLE"
        Player.STATE_BUFFERING -> "BUFFERING"
        Player.STATE_READY -> "READY"
        Player.STATE_ENDED -> "ENDED"
        else -> "UNKNOWN_$state"
    }

    private fun playWhenReadyReasonName(reason: Int): String = when (reason) {
        Player.PLAY_WHEN_READY_CHANGE_REASON_USER_REQUEST -> "USER_REQUEST"
        Player.PLAY_WHEN_READY_CHANGE_REASON_AUDIO_FOCUS_LOSS -> "AUDIO_FOCUS_LOSS"
        Player.PLAY_WHEN_READY_CHANGE_REASON_AUDIO_BECOMING_NOISY -> "AUDIO_BECOMING_NOISY"
        Player.PLAY_WHEN_READY_CHANGE_REASON_REMOTE -> "REMOTE"
        Player.PLAY_WHEN_READY_CHANGE_REASON_END_OF_MEDIA_ITEM -> "END_OF_MEDIA_ITEM"
        else -> "UNKNOWN_$reason"
    }

    private fun mediaTransitionReasonName(reason: Int): String = when (reason) {
        Player.MEDIA_ITEM_TRANSITION_REASON_REPEAT -> "REPEAT"
        Player.MEDIA_ITEM_TRANSITION_REASON_AUTO -> "AUTO"
        Player.MEDIA_ITEM_TRANSITION_REASON_SEEK -> "SEEK"
        Player.MEDIA_ITEM_TRANSITION_REASON_PLAYLIST_CHANGED -> "PLAYLIST_CHANGED"
        else -> "UNKNOWN_$reason"
    }

    private fun statusText(state: String): String {
        val title = config.videoSources.getOrNull(activeVideoIndex)?.title.orEmpty()
        val identity = if (title.isBlank()) {
            "Video ${activeVideoIndex + 1}/${config.videoSources.size}"
        } else {
            "${activeVideoIndex + 1}/${config.videoSources.size} · $title"
        }
        // Keep the subjective-test algorithm blinded in every participant-facing
        // surface. The exact algorithm remains in structured logs and reports.
        return "$identity · $state"
    }

    private fun formatTime(timeMs: Long): String {
        val totalSeconds = timeMs.coerceAtLeast(0L) / 1_000L
        val hours = totalSeconds / 3_600L
        val minutes = (totalSeconds % 3_600L) / 60L
        val seconds = totalSeconds % 60L
        return if (hours > 0L) {
            String.format(Locale.US, "%d:%02d:%02d", hours, minutes, seconds)
        } else {
            String.format(Locale.US, "%02d:%02d", minutes, seconds)
        }
    }

    companion object {
        // 4 Hz is sufficient for native playback feedback and avoids forcing
        // synchronous JNI + UI work on the main thread every 100 ms.
        private const val POSITION_TICK_MS = 250L
        private const val MIN_PROGRESS_MS = 50L
        private const val STALL_WARNING_AFTER_MS = 2_000L
    }
}

/** Buffer thresholds sized for XPlayer's two-second experiment segments. */
@UnstableApi
internal object InteractivePlaybackBufferPolicy {
    const val MIN_BUFFER_MS = 1_000
    const val MAX_BUFFER_MS = 12_000
    const val BUFFER_FOR_PLAYBACK_MS = 250
    const val BUFFER_AFTER_REBUFFER_MS = 500

    fun createLoadControl(): DefaultLoadControl = DefaultLoadControl.Builder()
        .setBufferDurationsMs(
            MIN_BUFFER_MS,
            MAX_BUFFER_MS,
            BUFFER_FOR_PLAYBACK_MS,
            BUFFER_AFTER_REBUFFER_MS,
        )
        // A low-bitrate representation must not stop time-based buffering
        // merely because Media3's byte target was reached.
        .setPrioritizeTimeOverSizeThresholds(true)
        .build()
}
