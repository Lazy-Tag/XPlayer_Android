package com.example.xquicdemo.xplayer.nativebridge

internal data class NativeDecision(
    val visitEpoch: Long,
    val videoIndex: Int,
    val chunkIndex: Int,
    val representationId: String,
    val representationIndex: Int = -1,
)

/** Result of an exact, non-blocking native ABR lookup for one DASH load. */
sealed class NativeRepresentationDecision {
    data class Available(val representationId: String) : NativeRepresentationDecision()
    object Pending : NativeRepresentationDecision()
    object EndOfStream : NativeRepresentationDecision()
    object Closed : NativeRepresentationDecision()
}

/** Decodes the fixed JNI DECISION event schema without guessing JSON fields. */
internal fun decodeNativeDecision(
    arg0: Long,
    arg1: Long,
    value: Double,
    payloadUtf8: String,
): NativeDecision? {
    val videoIndex = (arg1 ushr 32).toInt()
    val chunkIndex = (arg1 and 0xffff_ffffL).toInt()
    val representationIndex = value.takeIf { it.isFinite() }?.toInt() ?: return null
    return validateNativeDecision(
        visitEpoch = arg0,
        videoIndex = videoIndex,
        chunkIndex = chunkIndex,
        representationIndex = representationIndex,
        representationId = payloadUtf8,
    )
}

internal fun validateNativeDecision(
    visitEpoch: Long,
    videoIndex: Int,
    chunkIndex: Int,
    representationIndex: Int,
    representationId: String,
): NativeDecision? {
    if (visitEpoch <= 0L || videoIndex < 0 || chunkIndex < 0 || representationIndex < 0) return null
    if (representationId.isBlank()) return null
    return NativeDecision(
        visitEpoch = visitEpoch,
        videoIndex = videoIndex,
        chunkIndex = chunkIndex,
        representationId = representationId,
        representationIndex = representationIndex,
    )
}

/** Thread-safe gate between native callback threads and Media3's playback thread. */
internal class NativeDecisionGate {
    private data class Key(
        val visitEpoch: Long,
        val videoIndex: Int,
        val chunkIndex: Int,
    )

    private val lock = Object()
    private val decisions = mutableMapOf<Key, String>()
    private var chunkDurationUs = 0L
    private var chunkCount = 0
    private var closed = false

    fun publish(decision: NativeDecision) {
        synchronized(lock) {
            if (closed) return
            decisions[Key(decision.visitEpoch, decision.videoIndex, decision.chunkIndex)] =
                decision.representationId
            lock.notifyAll()
        }
    }

    fun publishMetadata(durationSec: Double, count: Int) {
        if (!durationSec.isFinite() || durationSec <= 0.0 || count <= 0) return
        synchronized(lock) {
            if (closed) return
            chunkDurationUs = (durationSec * 1_000_000.0).toLong().coerceAtLeast(1L)
            chunkCount = count
            lock.notifyAll()
        }
    }

    /**
     * Never waits. Media3 calls this from its internal playback thread, where
     * waiting for a future native decision would freeze rendering and prevent
     * position feedback from advancing the native scheduler.
     */
    fun query(
        videoIndex: Int,
        visitEpoch: Long,
        nextLoadPositionUs: Long,
    ): NativeRepresentationDecision {
        require(videoIndex >= 0) { "videoIndex must not be negative" }
        require(visitEpoch > 0L) { "visitEpoch must be positive" }
        synchronized(lock) {
            return queryLocked(videoIndex, visitEpoch, nextLoadPositionUs)
        }
    }

    /**
     * Waits only on Media3's Loader thread. Publishing metadata/decisions and
     * closing the session all wake the waiter, so no polling or lost wakeup is
     * needed to request another chunk from Media3.
     */
    @Throws(InterruptedException::class)
    fun await(
        videoIndex: Int,
        visitEpoch: Long,
        nextLoadPositionUs: Long,
    ): NativeRepresentationDecision {
        require(videoIndex >= 0) { "videoIndex must not be negative" }
        require(visitEpoch > 0L) { "visitEpoch must be positive" }
        synchronized(lock) {
            while (true) {
                val result = queryLocked(videoIndex, visitEpoch, nextLoadPositionUs)
                if (result !== NativeRepresentationDecision.Pending) return result
                lock.wait()
            }
        }
    }

    fun playableDurationUs(): Long? = synchronized(lock) {
        if (closed || chunkDurationUs <= 0L || chunkCount <= 0 ||
            chunkDurationUs > Long.MAX_VALUE / chunkCount.toLong()
        ) {
            null
        } else {
            chunkDurationUs * chunkCount.toLong()
        }
    }

    fun close() {
        synchronized(lock) {
            closed = true
            decisions.clear()
            lock.notifyAll()
        }
    }

    /** Caller holds [lock]. */
    private fun queryLocked(
        videoIndex: Int,
        visitEpoch: Long,
        nextLoadPositionUs: Long,
    ): NativeRepresentationDecision {
        if (closed) return NativeRepresentationDecision.Closed
        if (chunkDurationUs <= 0L || chunkCount <= 0) {
            return NativeRepresentationDecision.Pending
        }
        val expectedChunkLong = nextLoadPositionUs.coerceAtLeast(0L) / chunkDurationUs
        if (expectedChunkLong >= chunkCount.toLong()) {
            return NativeRepresentationDecision.EndOfStream
        }
        val representationId = decisions[
            Key(visitEpoch, videoIndex, expectedChunkLong.toInt())
        ] ?: return NativeRepresentationDecision.Pending
        return NativeRepresentationDecision.Available(representationId)
    }
}
