package com.example.xquicdemo

import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * JVM-side contract coverage for the Android UI error path.
 *
 * VideoActivity itself cannot be instantiated by a local unit test without
 * Robolectric. Keep this test deliberately dependency-free and verify the
 * production wiring that must remain intact from a native ERROR callback to
 * the bounded QUIC-only retry path. This is the same source-contract style
 * used by the launcher manifest test in this module.
 */
class VideoActivityNativeErrorContractTest {

    @Test
    fun startupErrorsRetryQuicFiveTimesWithoutTcpFallback() {
        val bridgeSource = source(
            "src/main/java/com/example/xquicdemo/xplayer/nativebridge/" +
                "XquicNativeXPlayerBridge.kt",
        )
        val activitySource = source("src/main/java/com/example/xquicdemo/VideoActivity.kt")

        assertMatches(
            bridgeSource,
            Regex(
                """XPlayerEventType\.ERROR\s*->\s*listener\.onEvent\s*\(\s*""" +
                    """NativePlayerEvent\.Error\s*\(""",
            ),
            "the JNI bridge must forward native ERROR as NativePlayerEvent.Error",
        )

        val groupStart = section(
            activitySource,
            "private fun startCurrentTestGroup(",
            "private fun startNativeSession(",
        )
        assertInOrder(
            groupStart,
            "quicStartupAttempt += 1",
            "activeTestPlan?.currentGroupOrNull()",
            "group.algorithm",
            "group.seed",
            "XPlayerPlaylistLoader(",
            ".load()",
            "startNativeSession(",
        )
        assertTrue(
            "playlist connection failures must enter the same QUIC startup retry path",
            groupStart.contains("handleQuicStartupFailure("),
        )

        val nativeStart = section(
            activitySource,
            "private fun startNativeSession(",
            "private fun scheduleQuicStartupTimeout(",
        )
        assertInOrder(
            nativeStart,
            "activeConfig = config",
            "facade = session",
            "renderRunning(true)",
            "modeBadge.text = badge(\"Starting\")",
            "session.start(config, NativePlayerListener { event ->",
            "onNativeEvent(diagnosticSessionId, event)",
            "activeDiagnosticSessionId != diagnosticSessionId || facade !== session",
        )

        val retry = section(
            activitySource,
            "private fun handleQuicStartupFailure(",
            "private fun handleQuicTransportFailure(",
        )
        assertInOrder(
            retry,
            "quicStartupAttempt >= QUIC_STARTUP_MAX_ATTEMPTS",
            "stopPlayer(message)",
            "val nextAttempt = quicStartupAttempt + 1",
            "startCurrentTestGroup(resetQuicAttempts = false)",
        )
        assertTrue(activitySource.contains("private const val QUIC_STARTUP_MAX_ATTEMPTS = 5"))
        assertTrue(retry.contains("closeQuicAttemptTransport(diagnosticSessionId)"))
        assertTrue(retry.contains("activeTestPlan == null"))
        assertTrue(retry.contains("\"failedAttempt\" to quicStartupAttempt"))
        assertTrue(retry.contains("\"attemptLimit\" to QUIC_STARTUP_MAX_ATTEMPTS"))
        assertTrue(retry.contains("QUIC 第 \$quicStartupAttempt/"))
        assertTrue(retry.contains("准备第 \$nextAttempt/"))
        assertTrue(
            "a retry must not advance the randomized group or replace its seed",
            !retry.contains("completeCurrent") && !retry.contains("nextRandomTestSeed"),
        )

        val transportFailure = section(
            activitySource,
            "private fun handleQuicTransportFailure(",
            "private fun closeQuicAttemptTransport(",
        )
        assertInOrder(
            transportFailure,
            "if (!quicStartupConfirmed)",
            "handleQuicStartupFailure(diagnosticSessionId, reason, cause)",
            "showFatalError(\"QUIC 运行失败，本次测试已退出\", cause)",
        )

        val eventHandler = section(
            activitySource,
            "private fun onNativeEvent",
            "private fun captureCompletedRun",
        )
        assertInOrder(
            eventHandler,
            "is NativePlayerEvent.MetadataReady",
            "quicStartupConfirmed = true",
            "cancelQuicStartupTimeout()",
        )
        assertMatches(
            eventHandler,
            Regex(
                """is\s+NativePlayerEvent\.Error\s*->\s*""" +
                    """handleQuicTransportFailure\s*\(""",
            ),
            "VideoActivity must route native ERROR to the QUIC-only failure handler",
        )
        assertTrue(
            "completion before metadata must remain a failed startup attempt",
            eventHandler.contains("quic_completed_before_metadata"),
        )

        assertTrue(
            "the test page must not instantiate or request a TCP fallback",
            !activitySource.contains("TcpFallbackPlayerController(") &&
                !activitySource.contains("requestTcpFallback(") &&
                !activitySource.contains("enterTcpFallback(") &&
                !activitySource.contains("RunTransportMode.TCP_FALLBACK"),
        )

        val rendererStart = section(
            activitySource,
            "private fun startVideoRenderer",
            "private fun renderIdleMode",
        )
        assertTrue(
            "renderer failures must be classified separately from QUIC transport failures",
            rendererStart.contains("handleRendererFailure("),
        )
        assertTrue(
            "a decoder/Surface failure must never be relabeled as a QUIC failure",
            !rendererStart.contains("quic_renderer_error"),
        )
        assertInOrder(
            rendererStart,
            "private fun handleRendererFailure",
            "renderer_failure_no_quic_retry",
            "showFatalError(message, error)",
        )

        listOf(
            "src/main/java/com/example/xquicdemo/xplayer/ui/" +
                "InteractivePlayerController.kt",
            "src/main/java/com/example/xquicdemo/xplayer/ui/" +
                "SeededSimulationRendererController.kt",
        ).forEach { rendererPath ->
            val rendererSource = source(rendererPath)
            assertTrue(
                "$rendererPath must not filter native ABR tracks by physical display size",
                rendererSource.contains("clearViewportSizeConstraints()"),
            )
        }

        val fatalHandler = section(
            activitySource,
            "private fun showFatalError",
            "private fun logNativeEvent",
        )
        assertInOrder(
            fatalHandler,
            "runOnUiThread",
            "Toast.makeText",
            "stopPlayer(\"Error: \$message\")",
        )

        val stop = section(
            activitySource,
            "private fun stopPlayer",
            "private fun showFatalError",
        )
        listOf(
            "networkMonitor?.close()",
            "interactiveController?.close()",
            "facade?.close()",
            "cancelQuicRetry()",
            "networkMonitor = null",
            "interactiveController = null",
            "facade = null",
            "activeConfig = null",
            "progress.visibility = View.GONE",
            "stateText.text = status",
            "downloadText.text = \"\"",
            "renderRunning(false)",
            "modeBadge.text = \"XPlayer · \$status\"",
            "activeDiagnosticSessionId = null",
        ).forEach { required ->
            assertTrue("stopPlayer must retain `$required`", stop.contains(required))
        }

        val render = section(
            activitySource,
            "private fun renderRunning",
            "private fun stopPlayer",
        )
        listOf(
            "startButton.isEnabled = !running",
            "stopButton.isEnabled = true",
            "setEnabledRecursively(setupPanel, !running)",
            "progress.visibility = if (running) View.VISIBLE else View.GONE",
        ).forEach { required ->
            assertTrue(
                "renderRunning(false) must restore the retry controls via `$required`",
                render.contains(required),
            )
        }
    }

    private fun source(relativePath: String): String {
        val file = File(relativePath)
        assertTrue(
            "contract source must exist from the app module test working directory: $relativePath",
            file.isFile,
        )
        return file.readText()
    }

    private fun section(source: String, startMarker: String, endMarker: String): String {
        val start = source.indexOf(startMarker)
        assertTrue("missing start marker `$startMarker`", start >= 0)
        val end = source.indexOf(endMarker, start + startMarker.length)
        assertTrue("missing end marker `$endMarker` after `$startMarker`", end > start)
        return source.substring(start, end)
    }

    private fun assertMatches(source: String, pattern: Regex, message: String) {
        assertTrue(message, pattern.containsMatchIn(source))
    }

    private fun assertInOrder(source: String, vararg required: String) {
        var cursor = 0
        required.forEach { needle ->
            val index = source.indexOf(needle, cursor)
            assertTrue("expected `$needle` after offset $cursor", index >= cursor)
            cursor = index + needle.length
        }
    }
}
