package com.example.xquicdemo.xplayer.diagnostics

import com.example.xquicdemo.xplayer.XPlayerConfig
import com.example.xquicdemo.xplayer.nativeNetworkAuthorityOrNull
import java.net.URI
import java.security.MessageDigest
import java.util.Locale

/** Stable Logcat tags used by the app-side XPlayer diagnostics. */
object XPlayerLogTags {
    const val UI = "XPlayerUI"
    const val NETWORK = "XPlayerNetwork"
    const val MEDIA3 = "XPlayerMedia3"
    const val BRIDGE = "XPlayerBridge"
}

/**
 * Produces single-line key/value diagnostics while keeping credentials out of Logcat.
 *
 * Source URLs are represented by their network authority plus a short, irreversible
 * fingerprint. Configuration summaries never emit header names/values, URI user-info,
 * path or query.
 */
object XPlayerDiagnosticLog {
    private const val MAX_FIELD_LENGTH = 1_024
    private const val SOURCE_FINGERPRINT_BYTES = 6
    private val fullHeaderPattern = Regex(
        "(?i)\\b(?:authorization|proxy-authorization|cookie|set-cookie)" +
            "\\b\\s*[:=]\\s*[^\\r\\n]*"
    )
    private val bearerPattern = Regex("(?i)\\bBearer\\s+[^\\s,;]+")
    private val sensitiveAssignmentPattern = Regex(
        "(?i)([\\\"']?(?:authorization|proxy-authorization|cookie|set-cookie|token|access_token|" +
            "api[_-]?key|password|secret|tenant[_-]?id|client[_-]?id)" +
            "[\\\"']?)(\\s*[:=]\\s*)(?:\\\"[^\\\"]*\\\"|'[^']*'|[^\\s,;]+)"
    )
    private val httpUrlPattern = Regex("(?i)https?://[^\\s\\\"'<>]+")

    fun event(name: String, vararg fields: Pair<String, Any?>): String = buildString {
        append("event=")
        append(normalizeToken(name))
        fields.forEach { (key, value) ->
            append(' ')
            append(normalizeToken(key))
            append('=')
            append(encode(value))
        }
    }

    fun config(sessionId: Long, config: XPlayerConfig): String {
        val sources = config.videoSources.map { safeSource(it.mpdUrl) }.distinct()
        return event(
            "config",
            "session" to sessionId,
            "mode" to config.playbackMode.name,
            "algorithm" to config.algorithmMode.nativeName,
            "reinjection" to config.reinjection,
            "seed" to config.randSeed,
            "scheduler" to config.streamScheduler.name,
            "logicalVideos" to config.videoSize,
            "sourceCount" to config.videoSources.size,
            "uniqueSources" to sources.size,
            "sources" to sources.joinToString(","),
            "headerSets" to config.videoSources.count { it.headers.isNotEmpty() },
            "headerEntryCount" to config.videoSources.sumOf { it.headers.size },
            "maxInflight" to config.maxInflight,
            "chunkDurationSec" to config.chunkDurationSec,
            "syntheticUserOps" to config.enableSyntheticUserOps,
            "switchModelsConfigured" to config.switchModelsPath.isNotBlank(),
        )
    }

    /** Authority is retained for routing diagnosis; all credential-bearing URI parts are omitted. */
    fun safeSource(rawUri: String): String =
        "${safeAuthority(rawUri)}#${fingerprint(rawUri, SOURCE_FINGERPRINT_BYTES)}"

    fun safeAuthority(rawUri: String): String =
        nativeNetworkAuthorityOrNull(rawUri) ?: runCatching {
            val scheme = URI(rawUri).scheme?.lowercase(Locale.US)
            if (scheme.isNullOrBlank()) "invalid-uri" else "$scheme://redacted-authority"
        }.getOrDefault("invalid-uri")

    fun fingerprint(value: String, bytes: Int = SOURCE_FINGERPRINT_BYTES): String {
        require(bytes > 0) { "fingerprint byte count must be positive" }
        val digest = MessageDigest.getInstance("SHA-256").digest(value.toByteArray(Charsets.UTF_8))
        val count = bytes.coerceAtMost(digest.size)
        val hex = CharArray(count * 2)
        val alphabet = "0123456789abcdef"
        for (index in 0 until count) {
            val unsigned = digest[index].toInt() and 0xff
            hex[index * 2] = alphabet[unsigned ushr 4]
            hex[index * 2 + 1] = alphabet[unsigned and 0x0f]
        }
        return String(hex)
    }

    /** Redacts common credential forms and turns embedded URLs into safe source identifiers. */
    fun redactText(value: String?): String {
        if (value == null) return ""
        var redacted = httpUrlPattern.replace(value) { match ->
            safeSource(match.value.trimEnd('.', ')', ']', '}'))
        }
        redacted = fullHeaderPattern.replace(redacted, "<sensitive-header:redacted>")
        redacted = bearerPattern.replace(redacted, "Bearer <redacted>")
        redacted = sensitiveAssignmentPattern.replace(redacted) { match ->
            "${match.groupValues[1]}${match.groupValues[2]}<redacted>"
        }
        return redacted.replace('\n', ' ').replace('\r', ' ').replace('\t', ' ')
    }

    /** Throwable summary with useful call sites but without dumping possibly credential-bearing text. */
    fun throwable(error: Throwable?): String {
        if (error == null) return "none"
        val chain = generateSequence(error) { it.cause }.take(4).joinToString(" <- ") { item ->
            val type = item.javaClass.name
            val message = redactText(item.message).takeIf { it.isNotBlank() }
            if (message == null) type else "$type:$message"
        }
        val frames = error.stackTrace.take(10).joinToString("|") { frame ->
            "${frame.className}.${frame.methodName}(${frame.fileName ?: "?"}:${frame.lineNumber})"
        }
        return if (frames.isBlank()) chain else "$chain at $frames"
    }

    fun networkHandle(handle: Long): String =
        "0x${java.lang.Long.toUnsignedString(handle, 16).padStart(16, '0')}"

    private fun normalizeToken(value: String): String = value.map { character ->
        if (character.isLetterOrDigit() || character == '_' || character == '-' || character == '.') {
            character
        } else {
            '_'
        }
    }.joinToString("").ifBlank { "unknown" }

    private fun encode(value: Any?): String = when (value) {
        null -> "null"
        is Boolean, is Number -> value.toString()
        else -> quote(value.toString())
    }

    private fun quote(rawValue: String): String {
        val value = rawValue.take(MAX_FIELD_LENGTH)
        return buildString(value.length + 2) {
            append('"')
            value.forEach { character ->
                when (character) {
                    '\\' -> append("\\\\")
                    '"' -> append("\\\"")
                    '\n' -> append("\\n")
                    '\r' -> append("\\r")
                    '\t' -> append("\\t")
                    else -> if (character.code < 0x20) append('?') else append(character)
                }
            }
            if (rawValue.length > MAX_FIELD_LENGTH) append("…")
            append('"')
        }
    }
}

/** Emits only when a named diagnostic value changes. */
class DiagnosticChangeGate {
    private val lastValues = mutableMapOf<String, String>()

    @Synchronized
    fun shouldLog(key: String, value: String): Boolean {
        if (lastValues[key] == value) return false
        lastValues[key] = value
        return true
    }

    @Synchronized
    fun remove(key: String) {
        lastValues.remove(key)
    }

    @Synchronized
    fun clear() {
        lastValues.clear()
    }
}

/** Monotonic-time rate gate for high-frequency aggregate events. */
class DiagnosticIntervalGate(private val minimumIntervalMs: Long) {
    init {
        require(minimumIntervalMs >= 0L) { "minimum interval must be non-negative" }
    }

    private val lastLogTimes = mutableMapOf<String, Long>()

    @Synchronized
    fun shouldLog(key: String, nowMs: Long): Boolean {
        val previous = lastLogTimes[key]
        if (previous != null && nowMs >= previous && nowMs - previous < minimumIntervalMs) {
            return false
        }
        lastLogTimes[key] = nowMs
        return true
    }

    @Synchronized
    fun clear() {
        lastLogTimes.clear()
    }
}
