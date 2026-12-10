package com.example.xquicdemo.xplayer.ui

/** Pure state reducer for user-driven playback; intentionally Android-free. */
class InteractiveGestureReducer(
    videoCount: Int,
    initialVisitEpoch: Long = 1L,
) {
    init {
        require(videoCount > 0) { "videoCount must be positive" }
        require(initialVisitEpoch > 0L) { "initialVisitEpoch must be positive" }
    }

    sealed class Input {
        data class Position(val positionMs: Long) : Input()
        data class PageSelected(val videoIndex: Int, val leavingPositionMs: Long) : Input()
        data class Seek(val positionMs: Long) : Input()
        object Tap : Input()
        object HoldStarted : Input()
        object HoldEnded : Input()
        object Background : Input()
        object Foreground : Input()
    }

    sealed class Command {
        data class Pause(val positionMs: Long) : Command()
        data class Resume(val positionMs: Long) : Command()
        data class SetSpeed(val speed: Float, val positionMs: Long) : Command()
        data class Navigate(
            val fromVideoIndex: Int,
            val toVideoIndex: Int,
            val restoredPositionMs: Long,
            val visitEpoch: Long,
        ) : Command()
        data class Seek(val positionMs: Long, val visitEpoch: Long) : Command()
        data class ForegroundChanged(
            val foreground: Boolean,
            val resumeRenderer: Boolean,
            val positionMs: Long,
        ) : Command()
    }

    private val positionsMs = LongArray(videoCount)

    var activeVideoIndex: Int = 0
        private set

    var visitEpoch: Long = initialVisitEpoch
        private set

    var playing: Boolean = true
        private set

    var playbackSpeed: Float = 1f
        private set

    private var speedHeld = false
    private var backgrounded = false
    private var resumeAfterForeground = false

    fun reduce(input: Input): List<Command> = when (input) {
        is Input.Position -> {
            positionsMs[activeVideoIndex] = requirePosition(input.positionMs)
            emptyList()
        }
        is Input.PageSelected -> navigate(input)
        is Input.Seek -> seek(input.positionMs)
        Input.Tap -> tap()
        Input.HoldStarted -> holdStarted()
        Input.HoldEnded -> holdEnded()
        Input.Background -> background()
        Input.Foreground -> foreground()
    }

    fun savedPositionMs(videoIndex: Int): Long {
        require(videoIndex in positionsMs.indices) { "video index out of range" }
        return positionsMs[videoIndex]
    }

    private fun navigate(input: Input.PageSelected): List<Command> {
        require(input.videoIndex in positionsMs.indices) { "video index out of range" }
        positionsMs[activeVideoIndex] = requirePosition(input.leavingPositionMs)
        if (input.videoIndex == activeVideoIndex) return emptyList()
        val from = activeVideoIndex
        activeVideoIndex = input.videoIndex
        visitEpoch += 1L
        return listOf(
            Command.Navigate(
                fromVideoIndex = from,
                toVideoIndex = activeVideoIndex,
                restoredPositionMs = positionsMs[activeVideoIndex],
                visitEpoch = visitEpoch,
            )
        )
    }

    private fun seek(positionMs: Long): List<Command> {
        val target = requirePosition(positionMs)
        positionsMs[activeVideoIndex] = target
        visitEpoch += 1L
        return listOf(Command.Seek(target, visitEpoch))
    }

    private fun tap(): List<Command> {
        if (backgrounded) return emptyList()
        val position = positionsMs[activeVideoIndex]
        playing = !playing
        return listOf(if (playing) Command.Resume(position) else Command.Pause(position))
    }

    private fun holdStarted(): List<Command> {
        if (speedHeld || backgrounded) return emptyList()
        speedHeld = true
        playbackSpeed = 2f
        return listOf(Command.SetSpeed(playbackSpeed, positionsMs[activeVideoIndex]))
    }

    private fun holdEnded(): List<Command> {
        if (!speedHeld) return emptyList()
        speedHeld = false
        playbackSpeed = 1f
        return listOf(Command.SetSpeed(playbackSpeed, positionsMs[activeVideoIndex]))
    }

    private fun background(): List<Command> {
        if (backgrounded) return emptyList()
        backgrounded = true
        resumeAfterForeground = playing
        playing = false
        return listOf(
            Command.ForegroundChanged(
                foreground = false,
                resumeRenderer = false,
                positionMs = positionsMs[activeVideoIndex],
            )
        )
    }

    private fun foreground(): List<Command> {
        if (!backgrounded) return emptyList()
        backgrounded = false
        val resume = resumeAfterForeground
        resumeAfterForeground = false
        playing = resume
        return listOf(
            Command.ForegroundChanged(
                foreground = true,
                resumeRenderer = resume,
                positionMs = positionsMs[activeVideoIndex],
            )
        )
    }

    private fun requirePosition(positionMs: Long): Long {
        require(positionMs >= 0L) { "position must not be negative" }
        return positionMs
    }
}
