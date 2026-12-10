package com.example.xquicdemo.xplayer.ui

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.widget.SeekBar
import android.widget.TextView
import androidx.media3.common.AudioAttributes
import androidx.media3.common.C
import androidx.media3.common.MediaItem
import androidx.media3.common.PlaybackException
import androidx.media3.common.Player
import androidx.media3.common.util.UnstableApi
import androidx.media3.datasource.DefaultHttpDataSource
import androidx.media3.exoplayer.ExoPlayer
import androidx.media3.exoplayer.dash.DashMediaSource
import androidx.media3.exoplayer.dash.DefaultDashChunkSource
import androidx.media3.exoplayer.trackselection.DefaultTrackSelector
import androidx.viewpager2.widget.ViewPager2
import com.example.xquicdemo.xplayer.PlaybackMode
import com.example.xquicdemo.xplayer.XPlayerConfig
import com.example.xquicdemo.xplayer.diagnostics.XPlayerDiagnosticLog
import com.example.xquicdemo.xplayer.diagnostics.XPlayerLogTags
import java.io.Closeable
import java.util.Locale

/**
 * Explicit whole-run TCP fallback used only after the native QUIC attempt has
 * failed. It never feeds data or playback events back into XPlayer, so a TCP
 * run cannot be mistaken for an ABR/multipath result.
 */
@UnstableApi
class TcpFallbackPlayerController(
    context: Context,
    private val pager: ViewPager2,
    private val seekBar: SeekBar,
    private val positionLabel: TextView,
    private val durationLabel: TextView,
    private val rendererState: TextView,
    private val config: XPlayerConfig,
    private val diagnosticSessionId: Long,
    private val fallbackReason: String,
    private val onCompleted: () -> Unit,
    private val onFatalError: (String, Throwable?) -> Unit,
) : Closeable {
    private val mainHandler = Handler(Looper.getMainLooper())
    private val adapter = InteractiveVideoPagerAdapter(
        itemCountProvider = { config.videoSources.size },
        itemLabelProvider = { index ->
            config.videoSources[index].title.ifBlank { "Video ${index + 1}" }
        },
    )
    private val trackSelector = DefaultTrackSelector(context)
    private val player = ExoPlayer.Builder(context)
        .setTrackSelector(trackSelector)
        .setLoadControl(InteractivePlaybackBufferPolicy.createLoadControl())
        .build()
        .apply { setAudioAttributes(AudioAttributes.DEFAULT, true) }

    private var activeVideoIndex = 0
    private var initialPageSelected = false
    private var foreground = true
    private var completed = false
    private var released = false

    private val ticker = object : Runnable {
        override fun run() {
            if (released || completed) return
            renderPosition()
            mainHandler.postDelayed(this, POSITION_TICK_MS)
        }
    }

    private val pageCallback = object : ViewPager2.OnPageChangeCallback() {
        override fun onPageSelected(position: Int) {
            if (released || completed) return
            if (!initialPageSelected) {
                initialPageSelected = true
                activeVideoIndex = position
                adapter.setActivePosition(position)
                return
            }
            if (position == activeVideoIndex) return
            activeVideoIndex = position
            adapter.setActivePosition(position)
            prepareVideo(position, 0L)
        }
    }

    private val playerListener = object : Player.Listener {
        override fun onPlaybackStateChanged(playbackState: Int) {
            rendererState.text = statusText(
                when (playbackState) {
                    Player.STATE_IDLE -> "TCP opening"
                    Player.STATE_BUFFERING -> "TCP buffering"
                    Player.STATE_READY -> if (player.isPlaying) "TCP playing" else "TCP paused"
                    Player.STATE_ENDED -> "TCP item ended"
                    else -> "TCP unknown"
                }
            )
            log(
                "tcp_fallback_playback_state",
                "state" to playbackState,
                "positionMs" to player.currentPosition.coerceAtLeast(0L),
            )
            if (playbackState == Player.STATE_ENDED) advanceOrComplete()
        }

        override fun onRenderedFirstFrame() {
            log(
                "tcp_fallback_first_frame",
                "positionMs" to player.currentPosition.coerceAtLeast(0L),
            )
        }

        override fun onPlayerError(error: PlaybackException) {
            Log.e(
                XPlayerLogTags.MEDIA3,
                message(
                    "tcp_fallback_error",
                    "error" to XPlayerDiagnosticLog.throwable(error),
                ),
            )
            onFatalError("TCP fallback renderer failed: ${error.errorCodeName}", error)
        }
    }

    private val seekListener = object : SeekBar.OnSeekBarChangeListener {
        override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) = Unit
        override fun onStartTrackingTouch(seekBar: SeekBar?) = Unit
        override fun onStopTrackingTouch(seekBar: SeekBar?) {
            if (released || completed) return
            val duration = player.duration.takeIf { it != C.TIME_UNSET && it > 0L } ?: return
            val target = duration * (seekBar?.progress ?: 0) / (seekBar?.max ?: 1).coerceAtLeast(1)
            player.seekTo(target)
            log("tcp_fallback_seek", "targetMs" to target)
        }
    }

    init {
        require(config.videoSources.isNotEmpty())
        pager.orientation = ViewPager2.ORIENTATION_VERTICAL
        pager.offscreenPageLimit = 1
        pager.isUserInputEnabled = config.playbackMode == PlaybackMode.INTERACTIVE_PLAYER
        pager.adapter = adapter
        adapter.setPlayer(player)
        adapter.setActivePosition(0)
        pager.registerOnPageChangeCallback(pageCallback)
        player.addListener(playerListener)
        seekBar.isEnabled = true
        seekBar.setOnSeekBarChangeListener(seekListener)
        prepareVideo(0, 0L)
        mainHandler.post(ticker)
        log(
            "tcp_fallback_started",
            "mode" to config.playbackMode.name,
            "sourceCount" to config.videoSources.size,
            "reason" to fallbackReason,
        )
    }

    fun setForeground(isForeground: Boolean) {
        if (released || completed) return
        foreground = isForeground
        player.playWhenReady = isForeground
    }

    override fun close() {
        if (released) return
        released = true
        mainHandler.removeCallbacks(ticker)
        pager.unregisterOnPageChangeCallback(pageCallback)
        seekBar.setOnSeekBarChangeListener(null)
        player.removeListener(playerListener)
        adapter.release()
        pager.adapter = null
        player.release()
        pager.isUserInputEnabled = true
        seekBar.isEnabled = true
        log("tcp_fallback_closed")
    }

    private fun prepareVideo(videoIndex: Int, positionMs: Long) {
        val source = config.videoSources[videoIndex]
        val requestHeaders = LinkedHashMap(source.headers)
        requestHeaders["X-XPlayer-Transport"] = "tcp-fallback"
        requestHeaders["X-XPlayer-Quic-Attempted"] = "1"
        val httpFactory = DefaultHttpDataSource.Factory()
            .setUserAgent("XPlayer-TCP-Fallback/1")
            .setConnectTimeoutMs(CONNECT_TIMEOUT_MS)
            .setReadTimeoutMs(READ_TIMEOUT_MS)
            .setAllowCrossProtocolRedirects(false)
            .setDefaultRequestProperties(requestHeaders)
        val mediaSource = DashMediaSource.Factory(
            DefaultDashChunkSource.Factory(httpFactory, 1),
            httpFactory,
        ).createMediaSource(
            MediaItem.Builder()
                .setMediaId("tcp-fallback:$videoIndex")
                .setUri(source.mpdUrl)
                .build()
        )
        player.setMediaSource(mediaSource, positionMs.coerceAtLeast(0L))
        player.prepare()
        player.playWhenReady = foreground
        renderPosition()
        log(
            "tcp_fallback_media_prepare",
            "source" to XPlayerDiagnosticLog.safeSource(source.mpdUrl),
            "positionMs" to positionMs,
        )
    }

    private fun advanceOrComplete() {
        if (released || completed) return
        if (activeVideoIndex + 1 < config.videoSources.size) {
            activeVideoIndex += 1
            adapter.setActivePosition(activeVideoIndex)
            pager.setCurrentItem(activeVideoIndex, false)
            prepareVideo(activeVideoIndex, 0L)
            return
        }
        completed = true
        mainHandler.removeCallbacks(ticker)
        player.pause()
        rendererState.text = statusText("TCP fallback completed")
        log("tcp_fallback_completed")
        onCompleted()
    }

    private fun renderPosition() {
        val position = player.currentPosition.coerceAtLeast(0L)
        val duration = player.duration.takeIf { it != C.TIME_UNSET && it > 0L } ?: 0L
        seekBar.progress = if (duration > 0L) {
            (position.coerceAtMost(duration) * seekBar.max / duration).toInt()
        } else 0
        positionLabel.text = formatTime(position)
        durationLabel.text = if (duration > 0L) formatTime(duration) else "--:--"
    }

    private fun statusText(state: String): String {
        val title = config.videoSources[activeVideoIndex].title
        val identity = if (title.isBlank()) {
            "Video ${activeVideoIndex + 1}/${config.videoSources.size}"
        } else {
            "${activeVideoIndex + 1}/${config.videoSources.size} · $title"
        }
        return "$identity · $state"
    }

    private fun formatTime(timeMs: Long): String {
        val seconds = timeMs.coerceAtLeast(0L) / 1_000L
        return String.format(Locale.US, "%02d:%02d", seconds / 60L, seconds % 60L)
    }

    private fun log(event: String, vararg fields: Pair<String, Any?>) {
        Log.i(XPlayerLogTags.MEDIA3, message(event, *fields))
    }

    private fun message(event: String, vararg fields: Pair<String, Any?>): String =
        XPlayerDiagnosticLog.event(
            event,
            "session" to diagnosticSessionId,
            "transport" to "TCP_FALLBACK",
            "video" to activeVideoIndex,
            *fields,
        )

    private companion object {
        const val POSITION_TICK_MS = 250L
        const val CONNECT_TIMEOUT_MS = 8_000
        const val READ_TIMEOUT_MS = 15_000
    }
}
