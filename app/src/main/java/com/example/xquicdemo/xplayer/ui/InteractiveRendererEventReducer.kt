package com.example.xquicdemo.xplayer.ui

/**
 * Android-free renderer callback state.
 *
 * Media3 does not promise a playback-state callback when replacing one
 * buffering source with another buffering source. A committed navigation is
 * therefore an explicit semantic boundary: native has already settled the
 * previous visit, so the app forgets the old renderer state and lets the new
 * visit report its own BUFFERING_START. A seek changes the transport epoch but
 * remains the same playback visit, so it deliberately does not reset either
 * buffering or first-frame state.
 */
class InteractiveRendererEventReducer {
    sealed class Input {
        data class BufferingChanged(val buffering: Boolean) : Input()
        object FirstFrameRendered : Input()
        object NavigationCommitted : Input()
        object SeekCommitted : Input()
    }

    enum class Command {
        BUFFERING_START,
        BUFFERING_END,
        FIRST_FRAME,
    }

    private var buffering = false
    private var firstFrameReported = false

    fun reduce(input: Input): List<Command> = when (input) {
        is Input.BufferingChanged -> bufferingChanged(input.buffering)
        Input.FirstFrameRendered -> firstFrameRendered()
        Input.NavigationCommitted -> {
            // Native navigation has already finalized the previous visit.
            // Do not send a late BUFFERING_END under the new visit epoch.
            buffering = false
            firstFrameReported = false
            emptyList()
        }
        Input.SeekCommitted -> {
            // A seek gets a fresh media-store epoch for stale-read isolation,
            // but is not a new viewing visit and must not create a second TTFF.
            emptyList()
        }
    }

    private fun bufferingChanged(newValue: Boolean): List<Command> {
        if (newValue == buffering) return emptyList()
        buffering = newValue
        return listOf(if (newValue) Command.BUFFERING_START else Command.BUFFERING_END)
    }

    private fun firstFrameRendered(): List<Command> {
        if (firstFrameReported) return emptyList()
        firstFrameReported = true
        return listOf(Command.FIRST_FRAME)
    }
}
