package com.lizhi.component.net.xquic.xplayer

/** Selects who advances playback and triggers navigation. */
enum class PlaybackMode(internal val nativeValue: Int) {
    SEEDED_SIMULATION(0),
    INTERACTIVE_PLAYER(1),
}

enum class AlgorithmMode(internal val nativeValue: Int) {
    DASHLET(0),
    DELOAD(1),
    GAMORA(2),
    AMPHI(3),
}

enum class NetworkKind(internal val nativeValue: Int) {
    WIFI(0),
    CELLULAR(1),
    OTHER(2),
}

data class VideoSource(
    val mpdUrl: String,
    val baseUrl: String = "",
    val headers: Map<String, String> = emptyMap(),
) {
    init {
        require(mpdUrl.isNotBlank()) { "mpdUrl must not be blank" }
        require(headers.keys.none { it.isBlank() }) { "header names must not be blank" }
    }
}

data class XPlayerConfig(
    val playbackMode: PlaybackMode,
    val algorithmMode: AlgorithmMode,
    val videoSources: List<VideoSource>,
    val seed: Long,
    val reinjection: Int = 2,
    val enableSyntheticUserOps: Boolean = false,
    val simulationVideoCount: Int = 15,
    val simulationPlayCount: Int = 10,
    val switchModelDir: String? = null,
    val cacheDir: String? = null,
    val tracePath: String? = null,
    val gamoraSocketPath: String? = null,
    val gamoraModelPath: String? = null,
) {
    init {
        require(videoSources.isNotEmpty()) { "at least one video source is required" }
        require(videoSources.size <= 15) { "at most 15 video sources are supported" }
        require(seed >= 0) { "seed must be non-negative" }
        require(reinjection == 2) { "the client baseline requires reinjection (-R) to be 2" }
        require(simulationVideoCount == 15) {
            "reference parity requires simulationVideoCount to be 15"
        }
        require(simulationPlayCount == 10) {
            "reference parity requires simulationPlayCount to be 10"
        }
        require(!switchModelDir.isNullOrBlank()) {
            "switchModelDir is required for the empirical swipe distribution"
        }
        require(algorithmMode != AlgorithmMode.GAMORA || !gamoraModelPath.isNullOrBlank()) {
            "Gamora requires a native actor model"
        }
    }

    internal fun toNativeParcel(): NativeConfigParcel {
        val mpdUrls = Array(videoSources.size) { videoSources[it].mpdUrl }
        val baseUrls = Array(videoSources.size) { videoSources[it].baseUrl }
        val offsets = IntArray(videoSources.size + 1)
        val headerNames = ArrayList<String>()
        val headerValues = ArrayList<String>()
        videoSources.forEachIndexed { sourceIndex, source ->
            offsets[sourceIndex] = headerNames.size
            source.headers.forEach { (name, value) ->
                headerNames += name
                headerValues += value
            }
        }
        offsets[videoSources.size] = headerNames.size
        return NativeConfigParcel(
            playbackMode = playbackMode.nativeValue,
            algorithmMode = algorithmMode.nativeValue,
            seed = seed,
            reinjection = reinjection,
            enableSyntheticUserOps = enableSyntheticUserOps,
            simulationVideoCount = simulationVideoCount,
            simulationPlayCount = simulationPlayCount,
            mpdUrls = mpdUrls,
            baseUrls = baseUrls,
            headerOffsets = offsets,
            headerNames = headerNames.toTypedArray(),
            headerValues = headerValues.toTypedArray(),
            switchModelDir = switchModelDir,
            cacheDir = cacheDir,
            tracePath = tracePath,
            gamoraSocketPath = gamoraSocketPath,
            gamoraModelPath = gamoraModelPath,
        )
    }
}

internal data class NativeConfigParcel(
    val playbackMode: Int,
    val algorithmMode: Int,
    val seed: Long,
    val reinjection: Int,
    val enableSyntheticUserOps: Boolean,
    val simulationVideoCount: Int,
    val simulationPlayCount: Int,
    val mpdUrls: Array<String>,
    val baseUrls: Array<String>,
    val headerOffsets: IntArray,
    val headerNames: Array<String>,
    val headerValues: Array<String>,
    val switchModelDir: String?,
    val cacheDir: String?,
    val tracePath: String?,
    val gamoraSocketPath: String?,
    val gamoraModelPath: String?,
)

enum class XPlayerEventType(val nativeValue: Int) {
    METADATA_READY(1),
    PLAYBACK_SNAPSHOT(2),
    DOWNLOAD_SNAPSHOT(3),
    DECISION(4),
    FINAL_METRICS(5),
    COMPLETED(6),
    ERROR(7),
    LOG(8),
    SEGMENT_AVAILABLE(9),
    UNKNOWN(Int.MIN_VALUE);

    companion object {
        internal fun fromNative(value: Int): XPlayerEventType =
            values().firstOrNull { it.nativeValue == value } ?: UNKNOWN
    }
}

data class XPlayerEvent(
    val type: XPlayerEventType,
    val rawType: Int,
    val arg0: Long,
    val arg1: Long,
    val value: Double,
    val payload: ByteArray?,
) {
    fun payloadUtf8(): String? = payload?.toString(Charsets.UTF_8)

    fun decisionOrNull(): XPlayerDecision? {
        if (type != XPlayerEventType.DECISION) return null
        return XPlayerDecision(
            visitEpoch = arg0,
            videoIndex = (arg1 ushr 32).toInt(),
            chunkIndex = arg1.toInt(),
            representationIndex = value.toInt(),
            representationId = payloadUtf8().orEmpty(),
        )
    }
}

data class XPlayerDecision(
    val visitEpoch: Long,
    val videoIndex: Int,
    val chunkIndex: Int,
    val representationIndex: Int,
    val representationId: String,
)

interface XPlayerListener {
    /** Called on Android's main looper. */
    fun onEvent(event: XPlayerEvent)
}

enum class PlaybackEventType(internal val nativeValue: Int) {
    FIRST_FRAME(1),
    POSITION(2),
    BUFFERING_START(3),
    BUFFERING_END(4),
    PAUSE(5),
    RESUME(6),
    SEEK_TO(7),
    SET_SPEED(8),
    NAVIGATE(9),
    ENDED(10),
    BACKGROUND(11),
    FOREGROUND(12),
}

data class PlaybackEvent(
    val type: PlaybackEventType,
    val visitEpoch: Long,
    val videoIndex: Int,
    val monotonicTimeUs: Long,
    val mediaPositionUs: Long,
    val playbackSpeed: Double = 1.0,
) {
    init {
        require(visitEpoch > 0) { "visitEpoch must be positive" }
        require(videoIndex >= 0) { "videoIndex must be non-negative" }
        require(monotonicTimeUs >= 0) { "monotonicTimeUs must be non-negative" }
        require(mediaPositionUs >= 0) { "mediaPositionUs must be non-negative" }
        require(playbackSpeed > 0.0 && playbackSpeed.isFinite()) {
            "playbackSpeed must be finite and positive"
        }
    }
}

internal object NativeResult {
    const val OK = 0
    const val EOF = -1
    const val INVALID_ARGUMENT = -2
    const val NOT_FOUND = -3
    const val CLOSED = -4
    const val IO_ERROR = -5
    const val INVALID_STATE = -6
    const val NO_MEMORY = -7
    const val CORE_UNAVAILABLE = -8
    const val CANCELLED = -9
    const val ABI_MISMATCH = -10
}

class NativeXPlayerException(
    val resultCode: Int,
    operation: String,
) : IllegalStateException("$operation failed with native result $resultCode")
