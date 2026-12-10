package com.example.xquicdemo.xplayer.nativebridge

/** Immutable renderer/store identity published to app-side consumers. */
internal data class InteractiveVisitIdentity(
    val videoIndex: Int,
    val renderVisitEpoch: Long,
)

/** Candidate navigation passed to native before it becomes app-visible. */
internal data class InteractiveNavigationTransition(
    val fromVideoIndex: Int,
    val targetVideoIndex: Int,
    val nextVisitEpoch: Long,
)

/** Candidate seek passed to native before it becomes app-visible. */
internal data class InteractiveSeekTransition(
    val videoIndex: Int,
    val nextVisitEpoch: Long,
)

/**
 * Android-free, success-after-commit visit state.
 *
 * [commitNative] must return only after native accepted the transition. If it
 * throws, the immutable app snapshot is left untouched. Publishing video and
 * epoch together also prevents readers from observing a torn identity.
 */
internal class InteractiveVisitState(
    initialVideoIndex: Int = 0,
    initialVisitEpoch: Long = 1L,
) {
    init {
        require(initialVideoIndex >= 0) { "initialVideoIndex must not be negative" }
        require(initialVisitEpoch > 0L) { "initialVisitEpoch must be positive" }
    }

    @Volatile
    private var current = InteractiveVisitIdentity(initialVideoIndex, initialVisitEpoch)

    fun snapshot(): InteractiveVisitIdentity = current

    fun navigate(
        targetVideoIndex: Int,
        commitNative: (InteractiveNavigationTransition) -> Unit,
    ): Long = synchronized(this) {
        require(targetVideoIndex >= 0) { "targetVideoIndex must not be negative" }
        val previous = current
        val nextEpoch = nextEpoch(previous.renderVisitEpoch)
        val transition = InteractiveNavigationTransition(
            fromVideoIndex = previous.videoIndex,
            targetVideoIndex = targetVideoIndex,
            nextVisitEpoch = nextEpoch,
        )
        val committed = InteractiveVisitIdentity(targetVideoIndex, nextEpoch)

        commitNative(transition)
        current = committed
        nextEpoch
    }

    fun seek(commitNative: (InteractiveSeekTransition) -> Unit): Long = synchronized(this) {
        val previous = current
        val nextEpoch = nextEpoch(previous.renderVisitEpoch)
        val transition = InteractiveSeekTransition(
            videoIndex = previous.videoIndex,
            nextVisitEpoch = nextEpoch,
        )
        val committed = previous.copy(renderVisitEpoch = nextEpoch)

        commitNative(transition)
        current = committed
        nextEpoch
    }

    private fun nextEpoch(epoch: Long): Long {
        check(epoch < Long.MAX_VALUE) { "visit epoch exhausted" }
        return epoch + 1L
    }
}
