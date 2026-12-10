package com.example.xquicdemo.xplayer.ui

import com.example.xquicdemo.xplayer.PlaybackMode

/**
 * One-shot gate preventing either real renderer from reading before native
 * metadata and at least one ABR decision exist. Lifecycle, metadata and the
 * decision may arrive in any order.
 */
internal class InteractiveRendererStartGate(
    private val playbackMode: PlaybackMode,
    initiallyForeground: Boolean,
) {
    private var metadataReady = false
    private var initialDecisionReady = false
    private var foreground = initiallyForeground
    private var startClaimed = false

    fun onMetadataReady(): Boolean {
        metadataReady = true
        return claimStartIfReady()
    }

    fun onInitialDecisionReady(): Boolean {
        initialDecisionReady = true
        return claimStartIfReady()
    }

    fun onForegroundChanged(isForeground: Boolean): Boolean {
        foreground = isForeground
        return claimStartIfReady()
    }

    private fun claimStartIfReady(): Boolean {
        if ((playbackMode != PlaybackMode.INTERACTIVE_PLAYER &&
                playbackMode != PlaybackMode.SEEDED_SIMULATION) ||
            !metadataReady || !initialDecisionReady ||
            !foreground || startClaimed
        ) return false
        startClaimed = true
        return true
    }
}
