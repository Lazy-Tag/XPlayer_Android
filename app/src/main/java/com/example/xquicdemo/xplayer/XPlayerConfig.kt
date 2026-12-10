package com.example.xquicdemo.xplayer

import java.net.URI
import java.util.Locale

/** Determines who drives video switches and playback progress. */
enum class PlaybackMode {
    /** Reference-compatible seeded switching with a read-only visual decoder mirror. */
    SEEDED_SIMULATION,

    /** A real Media3 renderer driven by user gestures and renderer callbacks. */
    INTERACTIVE_PLAYER,
}

/** Client-side XPlayer algorithm. Chorus is deliberately not a client mode. */
enum class AlgorithmMode(val nativeName: String) {
    DASHLET("dashlet"),
    DELOAD("deload"),
    GAMORA("gamora"),
    AMPHI("amphi"),
}

/**
 * A DASH item visible in the interactive vertical feed.
 *
 * All requests, including the MPD itself, are fulfilled by the native xquic
 * media store. [mpdUrl] is an identity/resolve URI; Media3 is never given an
 * HTTP data source fallback.
 */
data class VideoSource(
    val mpdUrl: String,
    val baseUrl: String,
    val headers: Map<String, String> = emptyMap(),
    /** Stable playlist identity; never sent as a request header. */
    val id: String = "",
    /** Human-readable title used only by the renderer UI and reports. */
    val title: String = "",
) {
    init {
        require(mpdUrl.isNotBlank()) { "mpdUrl must not be blank" }
        require(baseUrl.isNotBlank()) { "baseUrl must not be blank" }
        require(headers.keys.none { it.isBlank() }) { "header names must not be blank" }
        require(id.length <= 64) { "video source id is too long" }
        require(title.length <= 160) { "video source title is too long" }
    }
}

enum class StreamScheduler {
    SINGLE_STREAM,
    ROUND_ROBIN,
    VIDEO_FIRST,
    AMPHI
}

data class XPlayerConfig(
    // -------- URL / headers --------
    val mpdUrl: String,
    val baseUrl: String,
    val tenantId: String = "",
    val clientId: String = "",

    // -------- runtime mode --------
    val playbackMode: PlaybackMode = PlaybackMode.SEEDED_SIMULATION,
    val algorithmMode: AlgorithmMode = AlgorithmMode.DASHLET,
    val videoSources: List<VideoSource> = listOf(
        VideoSource(
            mpdUrl = mpdUrl,
            baseUrl = baseUrl,
            headers = buildMap {
                if (tenantId.isNotBlank()) put("tenantId", tenantId)
                if (clientId.isNotBlank()) put("clientId", clientId)
            },
        )
    ),

    /** All four client algorithms use the reference `-R 2` configuration. */
    val reinjection: Int = XPlayerTypes.REINJECTION_DEFAULT,

    /** Synthetic pause/seek/back/speed events are simulation-only and opt-in. */
    val enableSyntheticUserOps: Boolean = false,

    // -------- playback / concurrency --------
    val videoSize: Int = 3,
    val randSeed: Int = 1,
    val streamScheduler: StreamScheduler = StreamScheduler.SINGLE_STREAM,
    /** Diagnostic/legacy mirror of the native SMDP `K` (`qoe_test.py -J 3`). */
    val maxInflight: Int = XPlayerTypes.SMDP_K_DEFAULT,

    // ✅ 对齐 C: player->duration（每个 chunk 播放时长，秒）
    val chunkDurationSec: Double = 2.0,

    /**
     * ✅ SwitchModel 文件只从 assets 读取：
     *   assets/<switchModelsDirName>/video_*.txt
     */
    val switchModelsDirName: String = "switch_models",

    /** App-private, extracted asset directory consumed by the native core. */
    val switchModelsPath: String = "",

    /** Versioned native Gamora actor; required only for the Gamora mode. */
    val gamoraModelPath: String = "",
) {
    init {
        require(videoSize > 0) { "videoSize must be > 0" }
        require(videoSize <= XPlayerTypes.VIDEO_SIZE_DEFAULT) {
            "videoSize must be <= ${XPlayerTypes.VIDEO_SIZE_DEFAULT}"
        }
        require(randSeed >= 0) { "randSeed must be non-negative" }
        require(mpdUrl.isNotBlank()) { "mpdUrl must not be blank" }
        require(baseUrl.isNotBlank()) { "baseUrl must not be blank" }
        require(switchModelsDirName.isNotBlank()) { "switchModelsDirName must not be blank" }
        require(switchModelsPath.isBlank() || switchModelsPath.startsWith("/")) {
            "switchModelsPath must be empty or absolute"
        }
        require(gamoraModelPath.isBlank() || gamoraModelPath.startsWith("/")) {
            "gamoraModelPath must be empty or absolute"
        }
        require(algorithmMode != AlgorithmMode.GAMORA || gamoraModelPath.isNotBlank()) {
            "Gamora requires the packaged native policy model"
        }
        require(chunkDurationSec > 1e-6) { "chunkDurationSec must be > 0" }
        require(videoSources.isNotEmpty()) { "videoSources must not be empty" }
        require(videoSources.size <= XPlayerTypes.VIDEO_SIZE_DEFAULT) {
            "videoSources must contain at most ${XPlayerTypes.VIDEO_SIZE_DEFAULT} items"
        }
        if (playbackMode == PlaybackMode.SEEDED_SIMULATION) {
            require(videoSources.size == 1 ||
                videoSources.size == XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT
            ) {
                "Seeded simulation requires either one legacy source or " +
                    "${XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT} physical VideoSources"
            }
            if (videoSources.size == XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT) {
                require(videoSources.map(VideoSource::mpdUrl).distinct().size ==
                    XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT
                ) {
                    "Seeded playlist sources must have ten distinct MPD URLs"
                }
            }
        }
        val endpoints = videoSources.flatMap { source ->
            listOf(source.mpdUrl, source.baseUrl)
        }.map { url ->
            requireNotNull(nativeNetworkAuthorityOrNull(url)) {
                "VideoSource URLs must be absolute HTTP(S) URLs: $url"
            }
        }
        require(endpoints.distinct().size == 1) {
            "The current native provider uses one HTTP/3 connection; all MPD and base URLs " +
                "must share one scheme, host, and effective port"
        }
        require(reinjection == XPlayerTypes.REINJECTION_DEFAULT) {
            "XPlayer client modes require reinjection=${XPlayerTypes.REINJECTION_DEFAULT} (-R 2)"
        }
        require(playbackMode == PlaybackMode.SEEDED_SIMULATION || !enableSyntheticUserOps) {
            "synthetic user operations are available only in seeded simulation mode"
        }
    }
}

/** Canonical endpoint identity used by the native single-connection provider. */
internal fun nativeNetworkAuthorityOrNull(url: String): String? {
    return try {
        val uri = URI(url)
        val scheme = uri.scheme?.lowercase(Locale.US) ?: return null
        if (scheme != "http" && scheme != "https") return null
        val host = uri.host?.lowercase(Locale.US) ?: return null
        val effectivePort = when {
            uri.port >= 0 -> uri.port
            scheme == "https" -> 443
            else -> 80
        }
        "$scheme://$host:$effectivePort"
    } catch (_: Throwable) {
        null
    }
}
