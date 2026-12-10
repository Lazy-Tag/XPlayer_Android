package com.example.xquicdemo.xplayer.experiment

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class QuicFirstTransportGateTest {
    @Test
    fun timeoutCanFallbackOnlyAfterARealQuicAttempt() {
        val gate = QuicFirstTransportGate(startupTimeoutMs = 15_000)
        gate.beginQuic(1_000)

        assertNull(gate.onStartupTimeout(15_999))
        val fallback = requireNotNull(gate.onStartupTimeout(16_000))
        assertEquals("quic_startup_timeout", fallback.reason)
        assertEquals(15_000, fallback.quicAttemptDurationMs)
        assertEquals(RunTransportMode.TCP_FALLBACK, gate.transportMode)
        assertNull(gate.onQuicFailure(17_000, "late_error"))
    }

    @Test
    fun metadataCancelsStartupTimeoutButLaterTransportFailureMayFallback() {
        val gate = QuicFirstTransportGate(startupTimeoutMs = 10_000)
        gate.beginQuic(100)
        assertTrue(gate.onQuicMetadataReady())
        assertNull(gate.onStartupTimeout(20_000))

        val fallback = requireNotNull(gate.onQuicFailure(2_100, "quic_runtime_error"))
        assertEquals(2_000, fallback.quicAttemptDurationMs)
        assertEquals(RunTransportMode.TCP_FALLBACK, gate.transportMode)
    }

    @Test
    fun successfulQuicFeedStartsAFreshMediaWindowButKeepsTotalAttemptDuration() {
        val gate = QuicFirstTransportGate(startupTimeoutMs = 5_000)
        gate.beginQuic(1_000)
        assertTrue(gate.onQuicFeedReady(4_000))
        assertEquals(5_000, gate.remainingStartupMs(4_000))
        assertNull(gate.onStartupTimeout(8_999))

        val fallback = requireNotNull(gate.onStartupTimeout(9_000))
        assertEquals(8_000, fallback.quicAttemptDurationMs)
        assertEquals(RunTransportMode.TCP_FALLBACK, gate.transportMode)
    }

    @Test
    fun terminalRunCannotBeDowngradedByLateCallbacks() {
        val gate = QuicFirstTransportGate(startupTimeoutMs = 1)
        gate.beginQuic(5)
        gate.markTerminal()

        assertNull(gate.onStartupTimeout(100))
        assertNull(gate.onQuicFailure(100, "late"))
        assertEquals(RunTransportMode.QUIC, gate.transportMode)
    }
}
