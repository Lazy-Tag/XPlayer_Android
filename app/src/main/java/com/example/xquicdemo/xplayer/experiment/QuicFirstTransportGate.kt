package com.example.xquicdemo.xplayer.experiment

/** Transport actually used by one randomized group. */
enum class RunTransportMode {
    QUIC,
    TCP_FALLBACK,
}

data class TcpFallbackTransition(
    val reason: String,
    val quicAttemptDurationMs: Long,
)

/**
 * One-way QUIC-first gate. TCP cannot be entered before a QUIC attempt exists,
 * and a late timeout cannot downgrade a session after metadata has confirmed
 * that QUIC is operational.
 */
class QuicFirstTransportGate(private val startupTimeoutMs: Long) {
    init {
        require(startupTimeoutMs > 0L)
    }

    private enum class Phase { IDLE, QUIC_STARTING, QUIC_READY, TCP_FALLBACK, TERMINAL }

    private var phase = Phase.IDLE
    private var quicStartedAtMs = 0L
    private var currentStageStartedAtMs = 0L

    val transportMode: RunTransportMode
        get() = if (phase == Phase.TCP_FALLBACK) {
            RunTransportMode.TCP_FALLBACK
        } else {
            RunTransportMode.QUIC
        }

    fun beginQuic(nowMs: Long) {
        require(nowMs >= 0L)
        check(phase == Phase.IDLE) { "transport gate is single-use" }
        quicStartedAtMs = nowMs
        currentStageStartedAtMs = nowMs
        phase = Phase.QUIC_STARTING
    }

    /** The feed succeeded over HTTP/3; start a fresh timeout window for media metadata. */
    fun onQuicFeedReady(nowMs: Long): Boolean {
        require(nowMs >= 0L)
        if (phase != Phase.QUIC_STARTING) return false
        currentStageStartedAtMs = nowMs
        return true
    }

    fun onQuicMetadataReady(): Boolean {
        if (phase != Phase.QUIC_STARTING) return false
        phase = Phase.QUIC_READY
        return true
    }

    fun onStartupTimeout(nowMs: Long): TcpFallbackTransition? {
        if (phase != Phase.QUIC_STARTING) return null
        if (stageElapsed(nowMs) < startupTimeoutMs) return null
        return enterFallback(nowMs, "quic_startup_timeout")
    }

    fun remainingStartupMs(nowMs: Long): Long {
        if (phase != Phase.QUIC_STARTING) return 0L
        return (startupTimeoutMs - stageElapsed(nowMs)).coerceAtLeast(0L)
    }

    fun onQuicFailure(nowMs: Long, reason: String): TcpFallbackTransition? {
        if (phase != Phase.QUIC_STARTING && phase != Phase.QUIC_READY) return null
        return enterFallback(nowMs, reason)
    }

    fun markTerminal() {
        phase = Phase.TERMINAL
    }

    private fun enterFallback(nowMs: Long, reason: String): TcpFallbackTransition {
        require(reason.isNotBlank())
        val transition = TcpFallbackTransition(
            reason = reason,
            quicAttemptDurationMs = elapsed(nowMs),
        )
        phase = Phase.TCP_FALLBACK
        return transition
    }

    private fun elapsed(nowMs: Long): Long = (nowMs - quicStartedAtMs).coerceAtLeast(0L)

    private fun stageElapsed(nowMs: Long): Long =
        (nowMs - currentStageStartedAtMs).coerceAtLeast(0L)
}
