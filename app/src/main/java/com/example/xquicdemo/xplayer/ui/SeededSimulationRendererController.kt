package com.example.xquicdemo.xplayer.ui

import android.content.Context
import android.util.Log
import android.widget.SeekBar
import android.widget.TextView
import androidx.media3.common.AudioAttributes
import androidx.media3.common.MediaItem
import androidx.media3.common.PlaybackException
import androidx.media3.common.Player
import androidx.media3.common.util.UnstableApi
import androidx.media3.exoplayer.ExoPlayer
import androidx.media3.exoplayer.dash.DashMediaSource
import androidx.media3.exoplayer.dash.DefaultDashChunkSource
import androidx.media3.exoplayer.trackselection.DefaultTrackSelector
import androidx.viewpager2.widget.ViewPager2
import com.example.xquicdemo.xplayer.PlaybackMode
import com.example.xquicdemo.xplayer.XPlayerConfig
import com.example.xquicdemo.xplayer.diagnostics.XPlayerDiagnosticLog
import com.example.xquicdemo.xplayer.diagnostics.XPlayerLogTags
import com.example.xquicdemo.xplayer.media.NativeAbrTrackSelection
import com.example.xquicdemo.xplayer.media.NativeDecisionAwareDashChunkSource
import com.example.xquicdemo.xplayer.media.NativeXquicDataSource
import com.example.xquicdemo.xplayer.media.nativePlaybackMediaId
import com.example.xquicdemo.xplayer.nativebridge.NativePlayerEvent
import com.example.xquicdemo.xplayer.nativebridge.NativeXPlayerFacade
import java.io.Closeable
import java.util.Locale

/**
 * Read-only visual mirror for the reference seeded consumer.
 *
 * Native remains the sole playback/QoE clock. This class never submits a
 * renderer, position, navigation, buffering, or consumption event to native;
 * it only decodes the same SegmentStore bytes and follows PlaybackSnapshot.
 */
@UnstableApi
class SeededSimulationRendererController(
    context: Context,
    private val pager: ViewPager2,
    private val seekBar: SeekBar,
    private val positionLabel: TextView,
    private val durationLabel: TextView,
    private val rendererState: TextView,
    private val facade: NativeXPlayerFacade,
    private val config: XPlayerConfig,
    private val logicalVideoCount: Int,
    private val diagnosticSessionId: Long,
    initialPlayback: NativePlayerEvent.Playback?,
    private val onFatalError: (String, Throwable?) -> Unit,
) : Closeable {
    init {
        require(config.playbackMode == PlaybackMode.SEEDED_SIMULATION)
        require(logicalVideoCount > 0)
        require(config.videoSources.size >= logicalVideoCount)
    }

    private val mediaAccess = requireNotNull(facade.mediaAccess) {
        "Seeded visualization requires a native xquic media store"
    }
    private val adapter = InteractiveVideoPagerAdapter(
        itemCountProvider = { logicalVideoCount },
        itemLabelProvider = { position ->
            val title = config.videoSources[position].title
            if (title.isBlank()) "Video ${position + 1}" else "${position + 1} · $title"
        },
    )
    private val trackSelector = DefaultTrackSelector(
        context,
        NativeAbrTrackSelection.Factory(mediaAccess),
    ).apply {
        // The mirror must expose the same decoder-supported ladder as native
        // ABR. A display-size viewport would remove 2K/4K even when the device
        // decoder can render and downscale them.
        setParameters(buildUponParameters().clearViewportSizeConstraints())
    }
    private val player = ExoPlayer.Builder(context)
        .setTrackSelector(trackSelector)
        .setLoadControl(InteractivePlaybackBufferPolicy.createLoadControl())
        .build()
        .apply { setAudioAttributes(AudioAttributes.DEFAULT, true) }

    private var latestPlayback = initialPlayback
    private var activeVideoIndex = initialPlayback?.videoIndex
        ?.coerceIn(0, logicalVideoCount - 1) ?: 0
    private var activeVisitEpoch = initialPlayback?.visitEpoch?.takeIf { it > 0L } ?: 1L
    private var foreground = true
    private var completed = false
    private var released = false

    private val listener = object : Player.Listener {
        override fun onPlaybackStateChanged(playbackState: Int) {
            Log.i(
                XPlayerLogTags.MEDIA3,
                XPlayerDiagnosticLog.event(
                    "seeded_playback_state",
                    "session" to diagnosticSessionId,
                    "video" to activeVideoIndex,
                    "epoch" to activeVisitEpoch,
                    "state" to playbackStateName(playbackState),
                    "positionMs" to player.currentPosition.coerceAtLeast(0L),
                    "bufferedPositionMs" to player.bufferedPosition.coerceAtLeast(0L),
                    "totalBufferedDurationMs" to player.totalBufferedDuration.coerceAtLeast(0L),
                    "isLoading" to player.isLoading,
                ),
            )
            rendererState.text = statusText(
                when (playbackState) {
                    Player.STATE_IDLE -> "Opening"
                    Player.STATE_BUFFERING -> "Buffering"
                    Player.STATE_READY -> if (player.isPlaying) "Playing" else "Mirroring paused"
                    Player.STATE_ENDED -> "Waiting for native switch"
                    else -> "Unknown"
                }
            )
        }

        override fun onRenderedFirstFrame() {
            Log.i(
                XPlayerLogTags.MEDIA3,
                XPlayerDiagnosticLog.event(
                    "seeded_first_frame",
                    "session" to diagnosticSessionId,
                    "video" to activeVideoIndex,
                    "epoch" to activeVisitEpoch,
                    "positionMs" to player.currentPosition.coerceAtLeast(0L),
                ),
            )
        }

        override fun onPlayerError(error: PlaybackException) {
            Log.e(
                XPlayerLogTags.MEDIA3,
                XPlayerDiagnosticLog.event(
                    "seeded_renderer_error",
                    "session" to diagnosticSessionId,
                    "video" to activeVideoIndex,
                    "epoch" to activeVisitEpoch,
                    "error" to XPlayerDiagnosticLog.throwable(error),
                ),
            )
            onFatalError("Seeded Media3 renderer failed: ${error.errorCodeName}", error)
        }
    }

    init {
        pager.orientation = ViewPager2.ORIENTATION_VERTICAL
        pager.isUserInputEnabled = false
        pager.offscreenPageLimit = 1
        pager.adapter = adapter
        adapter.setPlayer(player)
        // The native seeded consumer can auto-switch multiple times while an
        // asynchronous MediaCodec still owns output buffers. Moving ExoPlayer
        // between per-page SurfaceViews at that cadence races Qualcomm OMX
        // surface teardown (queueBuffer/native_flush IllegalStateException).
        // Seeded mode has no gestures, so retain one stable visible surface;
        // only the MediaSource and the textual logical-video identity change.
        adapter.setActivePosition(SeededSimulationMirrorPolicy.STABLE_SURFACE_PAGE_INDEX)
        pager.setCurrentItem(SeededSimulationMirrorPolicy.STABLE_SURFACE_PAGE_INDEX, false)
        player.addListener(listener)
        seekBar.isEnabled = false
        prepareVideo(
            activeVideoIndex,
            activeVisitEpoch,
            initialPlayback?.playedTimeSec?.secondsToMs() ?: 0L,
        )
        initialPlayback?.let(::onNativePlayback)
    }

    fun onNativePlayback(snapshot: NativePlayerEvent.Playback) {
        if (released || completed || snapshot.videoIndex !in 0 until logicalVideoCount) return
        latestPlayback = snapshot
        val plan = SeededSimulationMirrorPolicy.plan(
            activeVideoIndex = activeVideoIndex,
            activeVisitEpoch = activeVisitEpoch,
            rendererPositionMs = player.currentPosition,
            snapshot = snapshot,
            foreground = foreground,
            completed = completed,
            // While Media3 is preparing/buffering its position commonly stays
            // at zero. Seeking on every native snapshot would cancel the
            // incremental SegmentStore read before the extractor can become
            // READY, creating a self-sustaining visual stall. Once READY, a
            // local seek is safe and keeps the read-only mirror synchronized.
            rendererReadyForDriftCorrection =
                player.playbackState == Player.STATE_READY,
            driftCorrectionMs = DRIFT_CORRECTION_MS,
        )
        val targetMs = snapshot.playedTimeSec.secondsToMs()
        when (val action = plan.positionAction) {
            is SeededSimulationMirrorPolicy.PositionAction.Open -> {
                activeVideoIndex = action.videoIndex
                activeVisitEpoch = action.visitEpoch
                adapter.setActivePosition(plan.surfacePageIndex)
                pager.setCurrentItem(plan.surfacePageIndex, false)
                prepareVideo(activeVideoIndex, activeVisitEpoch, action.positionMs)
            }
            is SeededSimulationMirrorPolicy.PositionAction.Seek -> {
                Log.i(
                    XPlayerLogTags.MEDIA3,
                    XPlayerDiagnosticLog.event(
                        "seeded_drift_correction",
                        "session" to diagnosticSessionId,
                        "video" to activeVideoIndex,
                        "epoch" to activeVisitEpoch,
                        "rendererPositionMs" to player.currentPosition.coerceAtLeast(0L),
                        "nativePositionMs" to action.positionMs,
                    ),
                )
                player.seekTo(action.positionMs)
            }
            SeededSimulationMirrorPolicy.PositionAction.None -> Unit
        }

        player.playWhenReady = plan.shouldPlay
        renderPosition(targetMs)
        rendererState.text = statusText(
            when {
                snapshot.paused == true -> "Native operation paused"
                snapshot.buffering == true -> "Native rebuffering"
                else -> "Seeded playback"
            }
        )
    }

    fun setForeground(isForeground: Boolean) {
        if (released) return
        foreground = isForeground
        if (!isForeground) {
            player.pause()
        } else {
            latestPlayback?.let(::onNativePlayback)
        }
    }

    fun onNativeCompleted() {
        if (released || completed) return
        completed = true
        player.pause()
        rendererState.text = statusText("Completed")
    }

    override fun close() {
        if (released) return
        released = true
        // The views are shared by the next run. Restore them before any close
        // operation that could throw so a failed teardown cannot poison a
        // subsequent Interactive session.
        pager.isUserInputEnabled = true
        seekBar.isEnabled = true
        mediaAccess.close()
        player.removeListener(listener)
        adapter.release()
        pager.adapter = null
        player.release()
    }

    private fun prepareVideo(videoIndex: Int, epoch: Long, positionMs: Long) {
        val source = config.videoSources[videoIndex]
        val dataSourceFactory = NativeXquicDataSource.Factory(
            access = mediaAccess,
            videoIndex = videoIndex,
            renderVisitEpoch = epoch,
        )
        val dashChunkSourceFactory = NativeDecisionAwareDashChunkSource.Factory(
            DefaultDashChunkSource.Factory(dataSourceFactory, 1)
        )
        val mediaSource = DashMediaSource.Factory(dashChunkSourceFactory, dataSourceFactory)
            .createMediaSource(
                MediaItem.Builder()
                    .setMediaId(nativePlaybackMediaId(videoIndex, epoch))
                    .setUri(source.mpdUrl)
                    .build()
            )
        player.setMediaSource(mediaSource, positionMs.coerceAtLeast(0L))
        player.prepare()
        player.playWhenReady = foreground && latestPlayback?.buffering != true &&
            latestPlayback?.paused != true
        renderPosition(positionMs)
        Log.i(
            XPlayerLogTags.MEDIA3,
            XPlayerDiagnosticLog.event(
                "seeded_media_prepare",
                "session" to diagnosticSessionId,
                "video" to videoIndex,
                "epoch" to epoch,
                "positionMs" to positionMs,
            ),
        )
    }

    private fun renderPosition(positionMs: Long) {
        val durationMs = mediaAccess.playableDurationUs()?.div(1_000L)?.coerceAtLeast(0L) ?: 0L
        seekBar.progress = if (durationMs > 0L) {
            (positionMs.coerceAtMost(durationMs) * seekBar.max / durationMs).toInt()
        } else 0
        positionLabel.text = formatTime(positionMs)
        durationLabel.text = if (durationMs > 0L) formatTime(durationMs) else "--:--"
    }

    private fun statusText(state: String): String {
        val title = config.videoSources[activeVideoIndex].title
        val identity = if (title.isBlank()) {
            "Video ${activeVideoIndex + 1}/$logicalVideoCount"
        } else {
            "${activeVideoIndex + 1}/$logicalVideoCount · $title"
        }
        // Do not leak the active randomized group through visible playback UI.
        return "$identity · $state"
    }

    private fun playbackStateName(state: Int): String = when (state) {
        Player.STATE_IDLE -> "IDLE"
        Player.STATE_BUFFERING -> "BUFFERING"
        Player.STATE_READY -> "READY"
        Player.STATE_ENDED -> "ENDED"
        else -> "UNKNOWN_$state"
    }

    private fun formatTime(timeMs: Long): String {
        val totalSeconds = timeMs.coerceAtLeast(0L) / 1_000L
        return String.format(
            Locale.US,
            "%02d:%02d",
            totalSeconds / 60L,
            totalSeconds % 60L,
        )
    }

    private fun Double.secondsToMs(): Long =
        if (isFinite() && this > 0.0) (this * 1_000.0).toLong() else 0L

    companion object {
        internal const val DRIFT_CORRECTION_MS = 750L
    }
}
