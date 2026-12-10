package com.example.xquicdemo.xplayer.nativebridge

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference

class NativeDecisionGateTest {
    @Test
    fun decodesFixedDecisionSchemaWithoutTreatingPackedIndexAsRepresentation() {
        val packed = (3L shl 32) or 7L
        val decision = decodeNativeDecision(
            arg0 = 11L,
            arg1 = packed,
            value = 2.0,
            payloadUtf8 = "1080p-representation",
        )

        requireNotNull(decision)
        assertEquals(11L, decision.visitEpoch)
        assertEquals(3, decision.videoIndex)
        assertEquals(7, decision.chunkIndex)
        assertEquals(2, decision.representationIndex)
        assertEquals("1080p-representation", decision.representationId)
    }

    @Test
    fun blankRepresentationPayloadIsRejectedInsteadOfGuessingFromIndex() {
        val packed = (2L shl 32) or 5L

        assertNull(
            decodeNativeDecision(
                arg0 = 9L,
                arg1 = packed,
                value = 3.0,
                payloadUtf8 = "",
            )
        )
    }

    @Test
    fun decisionsAreIsolatedByVisitEpochVideoAndChunk() {
        val gate = NativeDecisionGate()
        gate.publishMetadata(durationSec = 2.0, count = 16)
        gate.publish(NativeDecision(1L, 0, 0, "old-0"))
        gate.publish(NativeDecision(2L, 0, 0, "new-0"))
        gate.publish(NativeDecision(2L, 0, 2, "new-2"))

        assertEquals(
            NativeRepresentationDecision.Available("old-0"),
            gate.query(0, 1L, 0L),
        )
        assertEquals(
            NativeRepresentationDecision.Available("new-0"),
            gate.query(0, 2L, 0L),
        )
        assertEquals(
            NativeRepresentationDecision.Available("new-2"),
            gate.query(0, 2L, 4_100_000L),
        )
        assertSame(NativeRepresentationDecision.Pending, gate.query(0, 1L, 4_100_000L))
        assertSame(NativeRepresentationDecision.Pending, gate.query(1, 2L, 0L))
    }

    @Test
    fun firstLoadRemainsPendingUntilBothMetadataAndDecisionExist() {
        val gate = NativeDecisionGate()
        gate.publish(NativeDecision(1L, 0, 0, "rep-0"))
        assertSame(NativeRepresentationDecision.Pending, gate.query(0, 1L, 0L))

        gate.publishMetadata(durationSec = 2.0, count = 16)
        assertEquals(
            NativeRepresentationDecision.Available("rep-0"),
            gate.query(0, 1L, 0L),
        )
    }

    @Test
    fun aFutureDecisionReturnsPendingImmediatelyWithoutBlockingPlaybackThread() {
        val gate = NativeDecisionGate()
        gate.publishMetadata(durationSec = 2.0, count = 16)

        assertSame(
            NativeRepresentationDecision.Pending,
            gate.query(0, 1L, 26_000_000L),
        )
    }

    @Test
    fun metadataChunkCountTerminatesMalformedLongMpdTimeline() {
        val gate = NativeDecisionGate()
        gate.publishMetadata(durationSec = 2.0, count = 16)

        assertSame(
            NativeRepresentationDecision.EndOfStream,
            gate.query(0, 1L, 32_000_000L),
        )
        assertSame(
            NativeRepresentationDecision.EndOfStream,
            gate.query(0, 1L, 193_680_000L),
        )
        assertEquals(32_000_000L, gate.playableDurationUs())
    }

    @Test
    fun closeMakesQueriesTerminalAndDropsPublishedDecisions() {
        val gate = NativeDecisionGate()
        gate.publishMetadata(durationSec = 2.0, count = 16)
        gate.publish(NativeDecision(1L, 0, 0, "rep-0"))

        gate.close()

        assertSame(NativeRepresentationDecision.Closed, gate.query(0, 1L, 0L))
        assertNull(gate.playableDurationUs())
    }

    @Test
    fun loaderWaitIsReliablyWokenByAnExactDecision() {
        val gate = NativeDecisionGate()
        gate.publishMetadata(durationSec = 2.0, count = 16)
        val entered = CountDownLatch(1)
        val result = AtomicReference<NativeRepresentationDecision>()
        val waiter = Thread {
            entered.countDown()
            result.set(gate.await(0, 1L, 2_000_000L))
        }
        waiter.start()
        assertTrueWithinOneSecond(entered)

        gate.publish(NativeDecision(1L, 0, 1, "rep-1"))
        waiter.join(1_000L)

        assertFalse("Loader decision waiter remained blocked", waiter.isAlive)
        assertEquals(NativeRepresentationDecision.Available("rep-1"), result.get())
    }

    @Test
    fun loaderWaitHasNoLostWakeWhenDecisionWasAlreadyPublished() {
        val gate = NativeDecisionGate()
        gate.publishMetadata(durationSec = 2.0, count = 16)
        gate.publish(NativeDecision(1L, 0, 1, "rep-1"))

        assertEquals(
            NativeRepresentationDecision.Available("rep-1"),
            gate.await(0, 1L, 2_000_000L),
        )
    }

    @Test
    fun closeWakesLoaderWaitWithoutPolling() {
        val gate = NativeDecisionGate()
        gate.publishMetadata(durationSec = 2.0, count = 16)
        val entered = CountDownLatch(1)
        val result = AtomicReference<NativeRepresentationDecision>()
        val waiter = Thread {
            entered.countDown()
            result.set(gate.await(0, 1L, 2_000_000L))
        }
        waiter.start()
        assertTrueWithinOneSecond(entered)

        gate.close()
        waiter.join(1_000L)

        assertFalse("Loader decision waiter remained blocked after close", waiter.isAlive)
        assertSame(NativeRepresentationDecision.Closed, result.get())
    }

    private fun assertTrueWithinOneSecond(latch: CountDownLatch) {
        check(latch.await(1, TimeUnit.SECONDS)) { "waiter did not start" }
    }
}
